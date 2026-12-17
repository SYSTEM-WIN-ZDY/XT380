#include "app.h"
#include "../xphoton/image_io.h"
#include "../xphoton/tools.h"
#include <errno.h>
#include <fcntl.h>
#include <ime_utf8.h>
#include <string.h>
#include <sys/stat.h>
#include <xj380_i18n.h>

namespace gallery {

using namespace xphoton;

static int album_access(void *context, unsigned access)
{
    return ((App *)context)->authorize(access);
}

static int source_access(void *context, const char *path)
{
    App &app    = *(App *)context;
    int  result = xj380_ensure_file_access(path, XFA_READ | XFA_STAT);
    app.reset_input();
    discard_input();
    return result == 0 ? 0 : -(errno ? errno : EACCES);
}

App::App()
    : window(0), width(1040), height(700), language(0), page(PHOTOS), modal(NO_MODAL), ready(false), repaint(true),
      multi(false), sort_names(false), search_all(false), search_focus(false), replace_text(false), ctrl(false),
      shift(false), viewing(false), cropping(false), dragging(false), drag_moved(false), current(-1), pressed(NONE),
      scroll(0), content_height(0), top(0), sidebar(0), nav_height(0), permission_error(0), deferred(NONE),
      move_scroll(0), granted(0), thumbnail_stamp(0), control_count(0), tiles(NULL), tile_count(0), tile_capacity(0),
      pointer({-1, -1}), press_point({0, 0}), crop_start({0, 0}), drag_x(0), drag_y(0), pixels(NULL), stripe(NULL),
      stripe_capacity(0), scan_was_active(false), scanning_status(false), search_due(0)
{
    album[0] = query[0] = input[0] = status[0] = current_path[0] = pending_path[0] = pressed_path[0] = '\0';
    view = {0, 0, 1, 1, 1, 0, 0, true};
    body = search_box = crop_rect = {0, 0, 0, 0};
    memset(thumbnails, 0, sizeof(thumbnails));
    for (unsigned i = 0; i < 64; ++i)
        thumbnails[i].index = -1;
}

App::~App()
{
    clear_thumbnails();
    release_image();
    free(stripe);
    free(tiles);
}

const char *App::tr(const char *key, const char *fallback) const
{
    return xj380_tr_key_lang(language, key, fallback);
}

void App::set_status(const char *text)
{
    copy_text(status, sizeof(status), text);
    scanning_status = false;
    repaint         = true;
}

void App::report(int result, const char *text)
{
    scanning_status = false;
    if (!result)
        set_status(text);
    else
    {
        const char *reason = tr("gallery.text.file_operation_failed", "文件操作失败");
        switch (-result)
        {
        case EACCES: reason = tr("gallery.text.required_permission_was_not_granted", "未获得操作所需的权限"); break;
        case EEXIST: reason = tr("gallery.text.a_file_or_album_with_this_name_already_exists", "已有同名文件或相册"); break;
        case ENOENT:
            reason = tr("gallery.text.file_or_album_no_longer_exists_refresh_the_library", "文件或相册已不存在，请刷新");
            break;
        case ENOSPC: reason = tr("gallery.text.the_disk_is_full", "磁盘空间不足"); break;
        case ENOMEM: reason = tr("gallery.text.not_enough_memory", "可用内存不足"); break;
        case ENOTEMPTY: reason = tr("gallery.text.move_photos_out_before_deleting_this_album", "相册不为空，请先移出照片"); break;
        case EROFS: reason = tr("gallery.text.the_filesystem_is_read_only", "此文件系统为只读"); break;
        case EBUSY:
            reason =
                tr("gallery.text.another_album_operation_is_in_progress_try_again_later", "另一个相册操作正在进行，请稍后重试");
            break;
        case ELOOP: reason = tr("gallery.text.album_management_does_not_follow_symbolic_links", "无法通过符号链接管理相册"); break;
        case ENAMETOOLONG: reason = tr("gallery.text.the_filename_or_path_is_too_long", "文件名或路径过长"); break;
        case EOVERFLOW:
            reason = tr("gallery.text.some_folders_are_too_deep_or_the_item_limit_was_reached", "部分目录过深或照片数量超过上限");
            break;
        case ESTALE: reason = tr("gallery.text.the_login_session_changed_reopen_gallery", "登录状态已变化，请重新打开相册"); break;
        case EINVAL:
            reason = tr("gallery.text.invalid_name_format_image_size_or_recovery_record", "名称、格式、图片大小或恢复记录无效");
            break;
        case EFBIG: reason = tr("gallery.text.the_image_file_exceeds_64_mib", "图片文件超过 64 MiB"); break;
        }
        snprintf(status, sizeof(status), "%s (%d)", reason, -result);
        repaint = true;
    }
    if (library.recovery[0])
    {
        size_t used = strlen(status);
        snprintf(status + used, sizeof(status) - used, tr("gallery.text.recovery_file_retained_s", "；保留的恢复文件：%s"),
                 library.recovery);
    }
}

bool App::initialize()
{
    // Optional locale reads must not request broad file/settings privileges.
    xj380_set_automatic_permissions(false);
    language      = xj380_read_language();
    UserInfo user = {};
    xapi_GetCurrentUser(&user);
    user.name[sizeof(user.name) - 1] = '\0';
    if (!valid_name(user.name)) return false;
    char root[PATH_BYTES];
    snprintf(root, sizeof(root), "/users/%s/picture", user.name);
    if (!library.initialize(root, {this, album_access, source_access})) return false;
    UINT32 screen_width = 0, screen_height = 0;
    if (xapi_CaptureScreen(NULL, 0, &screen_width, &screen_height) == 0 && screen_width >= 320 && screen_height >= 240)
    {
        width  = minimum(width, (int)screen_width - 80);
        height = minimum(height, (int)screen_height - 150);
    }
    XWINDOW definition = {(UINT32)width, (UINT32)height, (char *)tr("gallery.text.gallery", "相册"),
                          XWIN_NORMAL | XWIN_SUPPORT_RESIZEABLE};
    xapi_CreateWindow(&window, &definition);
    if (!window) return false;
    // The icon lives in this executable's own R-readable directory.
    xapi_SetIcon(window, (char *)"/apps/builtin/gallery/icon.png");
    UINT64 actual_width = 0, actual_height = 0;
    xapi_GetWindowSize(window, &actual_width, &actual_height);
    if (actual_width && actual_height)
    {
        width  = (int)actual_width;
        height = (int)actual_height;
    }
    layout();
    update_ime();
    return true;
}

int App::authorize(unsigned access)
{
    const unsigned bits[] = {ACCESS_READ, ACCESS_WRITE, ACCESS_REMOVE};
    const uint64_t ids[]  = {XSPT_ReadPicture, XSPT_WritePicture, XSPT_DeletePicture};
    for (unsigned i = 0; i < 3; ++i)
    {
        if (!(access & bits[i]) || (granted & bits[i])) continue;
        INT64 result = xapi_RequestSpecialPermission(ids[i]);
        reset_input();
        discard_input();
        if (result != 0)
        {
            if (bits[i] == ACCESS_READ) permission_error = (int)result;
            return result < 0 ? (int)result : -EIO;
        }
        granted |= bits[i];
    }
    return 0;
}

void App::request_access()
{
    int result = authorize(ACCESS_READ);
    ready      = result == 0;
    if (ready)
        rescan();
    else
    {
        tile_count = 0;
        clear_thumbnails();
        release_image();
        report(result, "");
        layout();
    }
}

void App::reset_input()
{
    ctrl = shift = dragging = drag_moved = false;
    pressed                              = NONE;
    pressed_path[0]                      = '\0';
}

void App::update_ime()
{
    XImeContext context = {};
    context.size        = sizeof(context);
    context.version     = XIME_ABI_VERSION;
    context.window      = window;
    context.control     = modal != NO_MODAL ? 2 : 1;
    bool text           = modal == CREATE_ALBUM || modal == RENAME_ITEM || modal == MOVE_ITEMS;
    context.flags       = (text || (search_focus && !viewing && modal == NO_MODAL)) ? XIME_CONTEXT_ENABLED : 0;
    context.caret_x     = text ? maximum(16, width / 2 - 200) : search_box.x + 14;
    context.caret_y     = text ? height / 2 + 8 : search_box.y + 30;
    xapi_ImeSetContext(&context);
}

unsigned App::selected_count() const
{
    unsigned count = 0;
    for (unsigned i = 0; i < library.count(); ++i)
        if (library.item(i).selected) ++count;
    return count;
}

int App::selected_item() const
{
    int selected = -1;
    for (unsigned i = 0; i < library.count(); ++i)
        if (library.item(i).selected)
        {
            if (selected >= 0) return -1;
            selected = (int)i;
        }
    return selected;
}

static const Library *sorting_library;
static bool           sorting_names;

static int compare_tiles(const void *left, const void *right)
{
    const Item &a = sorting_library->item(((const Tile *)left)->index);
    const Item &b = sorting_library->item(((const Tile *)right)->index);
    if (a.directory != b.directory) return a.directory ? -1 : 1;
    if (!sorting_names && a.modified != b.modified) return a.modified > b.modified ? -1 : 1;
    int result = picturer_natural_compare(a.name(), b.name());
    return result ? result : picturer_natural_compare(a.path, b.path);
}

void App::rebuild_tiles()
{
    unsigned count = library.count();
    if (count > tile_capacity)
    {
        Tile *replacement = (Tile *)realloc(tiles, count * sizeof(Tile));
        if (!replacement)
        {
            report(-ENOMEM, "");
            return;
        }
        tiles         = replacement;
        tile_capacity = count;
    }
    tile_count = 0;
    for (unsigned i = 0; i < count; ++i)
    {
        Item &entry   = library.item(i);
        bool  visible = page == DELETED || (page == PHOTOS ? !entry.directory : direct_child(entry.path, album));
        if (query[0] && search_all && page != DELETED) visible = !entry.directory;
        if (visible && matches_name(entry.name(), query))
            tiles[tile_count++] = {
                i, {0, 0, 0, 0},
                 false
            };
        else
            entry.selected = false;
    }
    sorting_library = &library;
    sorting_names   = sort_names || page == ALBUMS;
    if (tile_count > 1) qsort(tiles, tile_count, sizeof(Tile), compare_tiles);
    layout();
    repaint = true;
}

void App::clear_thumbnails()
{
    for (unsigned i = 0; i < 64; ++i)
    {
        free(thumbnails[i].pixels);
        thumbnails[i] = {-1, 0, 0, 0, NULL, false};
    }
}

void App::rescan()
{
    tile_count = 0;
    clear_thumbnails();
    multi           = false;
    scroll          = 0;
    int result      = library.begin_scan(page == DELETED);
    scan_was_active = library.scanning();
    if (result)
        report(result, "");
    else if (scan_was_active)
    {
        set_status(tr("gallery.text.scanning_photos", "正在扫描照片…"));
        scanning_status = true;
    }
    else
        set_status(tr("gallery.text.ready", "就绪"));
    rebuild_tiles();
}

void App::tick()
{
    if (!ready) return;
    if (library.scanning())
    {
        bool changed = library.scan_step();
        if (changed) rebuild_tiles();
    }
    if (scan_was_active && !library.scanning())
    {
        scan_was_active = false;
        rebuild_tiles();
        if (library.error)
            report(library.error, "");
        else if (scanning_status)
            set_status(tr("gallery.text.ready", "就绪"));
        if (pending_path[0])
        {
            for (unsigned i = 0; i < library.count(); ++i)
                if (!strcmp(library.item(i).path, pending_path))
                {
                    open_image(i);
                    break;
                }
            pending_path[0] = '\0';
        }
    }
    if (search_due && xapi_GetTimeNano() >= search_due)
    {
        search_due = 0;
        scroll     = 0;
        rebuild_tiles();
    }
    if (!viewing && modal == NO_MODAL) load_thumbnail();
}

Thumbnail *App::thumbnail(unsigned index)
{
    for (unsigned i = 0; i < 64; ++i)
        if (thumbnails[i].index == (int)index)
        {
            thumbnails[i].stamp = ++thumbnail_stamp;
            return &thumbnails[i];
        }
    return NULL;
}

static bool image_admitted(const char *path, UINT32 &w, UINT32 &h, bool native)
{
    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || (uint64_t)st.st_size > MAX_FILE_BYTES)
        return false;
    w = h = 0;
    xapi_GetPicSize(&w, &h, (char *)path);
    uint64_t bytes = (uint64_t)w * h * 4;
    if (!w || !h || w > 32768 || h > 32768 || bytes > 128ULL * 1024 * 1024) return false;
    XapiSystemStats stats    = {};
    uint64_t        required = bytes * (native ? 3 : 2) + (uint64_t)st.st_size + 16ULL * 1024 * 1024;
    return xapi_GetSystemStats(&stats) != 0 || required <= stats.memory_free_bytes;
}

void App::load_thumbnail()
{
    if (body.empty()) return;
    for (unsigned i = 0; i < tile_count; ++i)
    {
        Tile &tile = tiles[i];
        if (tile.rect.y + tile.rect.h <= scroll || tile.rect.y >= scroll + body.h) continue;
        Item &entry = library.item(tile.index);
        if (entry.directory || thumbnail(tile.index)) continue;
        unsigned slot = 0;
        for (unsigned j = 0; j < 64; ++j)
        {
            if (thumbnails[j].index < 0)
            {
                slot = j;
                break;
            }
            if (thumbnails[j].stamp < thumbnails[slot].stamp) slot = j;
        }
        Thumbnail &thumb = thumbnails[slot];
        free(thumb.pixels);
        thumb = {(int)tile.index, 0, 0, ++thumbnail_stamp, NULL, true};
        char   path[PATH_BYTES];
        UINT32 w = 0, h = 0;
        if (library.absolute(entry.path, path) && image_admitted(path, w, h, false))
        {
            int    limit_x = maximum(1, minimum(128, tile.rect.w - 12));
            int    limit_y = maximum(1, minimum(128, tile.rect.h - 46));
            double scale   = minimum(limit_x, (int)w) / (double)w;
            if (h * scale > limit_y) scale = (double)limit_y / h;
            thumb.width  = maximum(1, (int)(w * scale));
            thumb.height = maximum(1, (int)(h * scale));
            thumb.pixels = (PicturerPixel *)malloc((size_t)thumb.width * thumb.height * sizeof(PicturerPixel));
            if (thumb.pixels && xapi_LoadPicture((XCOLORA *)thumb.pixels, thumb.width, thumb.height, path))
            {
                thumb.failed = false;
                for (int y = 0; y < thumb.height; ++y)
                    for (int x = 0; x < thumb.width; ++x)
                    {
                        PicturerPixel &p  = thumb.pixels[y * thumb.width + x];
                        unsigned       bg = ((x / 8 + y / 8) & 1) ? 224 : 245;
                        p.r               = (p.r * p.a + bg * (255 - p.a) + 127) / 255;
                        p.g               = (p.g * p.a + bg * (255 - p.a) + 127) / 255;
                        p.b               = (p.b * p.a + bg * (255 - p.a) + 127) / 255;
                        p.a               = 255;
                    }
            }
            else
            {
                free(thumb.pixels);
                thumb.pixels = NULL;
            }
        }
        repaint = true;
        return; // Decode one visible thumbnail between event batches.
    }
}

void App::release_image()
{
    history.reset();
    edited.reset();
    free(pixels);
    pixels           = NULL;
    view.image_width = view.image_height = 0;
    cropping = dragging = false;
    crop_rect           = {0, 0, 0, 0};
}

const PicturerPixel *App::display_pixels() const
{
    return edited.pixels ? (const PicturerPixel *)edited.pixels : pixels;
}

void App::open_image(unsigned index)
{
    if (index >= library.count() || library.item(index).directory) return;
    release_image();
    current      = (int)index;
    viewing      = true;
    search_focus = false;
    copy_text(current_path, sizeof(current_path), library.item(index).path);
    layout();
    update_ime();
    set_status(tr("gallery.text.loading_image", "正在加载图片…"));
    render();
    char   path[PATH_BYTES];
    UINT32 w = 0, h = 0;
    if (!library.absolute(current_path, path) || !image_admitted(path, w, h, true))
        set_status(tr("gallery.text.image_is_corrupt_too_large_missing_or_memory_is_insufficient", "图片损坏、尺寸过大、已不存在或内存不足"));
    else
    {
        pixels = (PicturerPixel *)malloc((size_t)w * h * sizeof(PicturerPixel));
        if (!pixels || !xapi_LoadPicture((XCOLORA *)pixels, w, h, path))
        {
            free(pixels);
            pixels = NULL;
            set_status(tr("gallery.text.cannot_read_or_decode_this_image", "无法读取或解码图片"));
        }
        else
        {
            view.image_width  = (int)w;
            view.image_height = (int)h;
            picturer_fit(view);
            set_status(tr("gallery.text.wheel_to_zoom_drag_to_pan_save_edits_as_a_copy", "滚轮缩放，拖动平移；编辑后另存副本"));
        }
    }
    repaint = true;
}

void App::zoom(double scale, int x, int y)
{
    picturer_zoom(view, scale, x - body.x, y - body.y);
    repaint = true;
}

bool App::begin_edit()
{
    if (!display_pixels()) return false;
    if (!edited.pixels)
    {
        if (!Canvas::valid_size(view.image_width, view.image_height))
        {
            set_status(tr("gallery.text.viewing_is_available_edits_are_limited_to_8192_per_side_and_8388", "此图可浏览；编辑上限为 8192 像素边长、8388608 像素总量"));
            return false;
        }
        if (!edited.create(view.image_width, view.image_height))
        {
            report(-ENOMEM, "");
            return false;
        }
        memcpy(edited.pixels, pixels, (size_t)edited.width * edited.height * sizeof(Pixel));
        free(pixels);
        pixels = NULL;
    }
    if (!history.begin(edited))
    {
        report(-ENOMEM, "");
        return false;
    }
    return true;
}

void App::transform(int kind)
{
    if (!begin_edit()) return;
    bool ok;
    if (kind == APPLY_CROP)
    {
        Canvas clipped;
        ok = !crop_rect.empty() && copy_region(edited, crop_rect, clipped);
        if (ok) edited.swap(clipped);
    }
    else
        ok = transform_image(edited, kind == ROTATE ? ROTATE_RIGHT : FLIP_HORIZONTAL);
    if (!ok || !history.commit(edited))
    {
        if (history.active()) history.cancel(edited);
        report(-ENOMEM, "");
    }
    else
    {
        cropping          = false;
        crop_rect         = {0, 0, 0, 0};
        view.image_width  = edited.width;
        view.image_height = edited.height;
        picturer_fit(view);
        set_status(tr("gallery.text.unsaved_edits_save_a_copy_to_keep_them", "尚未保存，请另存副本"));
    }
    layout();
    repaint = true;
}

bool App::save()
{
    if (!edited.pixels || !history.dirty()) return true;
    int result = authorize(ACCESS_READ | ACCESS_WRITE | ACCESS_REMOVE);
    if (result)
    {
        report(result, "");
        return false;
    }
    unsigned char *bytes  = NULL;
    size_t         length = 0;
    if (encode_image(edited, false, &bytes, &length) != IO_OK)
    {
        report(-ENOMEM, "");
        return false;
    }
    char parent[PATH_BYTES], name[256], created[PATH_BYTES];
    copy_text(parent, sizeof(parent), current_path);
    parent_path(parent);
    const char *base = basename(current_path), *extension = strrchr(base, '.');
    int         stem = extension ? (int)(extension - base) : (int)strlen(base);
    if (stem > 220) stem = (int)ime_utf8_previous(base, 221);
    snprintf(name, sizeof(name), "%.*s_edited.png", stem, base);
    result = library.save_copy(bytes, length, parent, name, created);
    free(bytes);
    if (result)
    {
        report(result, "");
        return false;
    }
    copy_text(current_path, sizeof(current_path), created);
    history.mark_saved();
    report(0, tr("gallery.text.copy_saved_the_original_photograph_was_preserved", "已保存副本，原始照片已保留"));
    layout();
    return true;
}

void App::leave(int action)
{
    int adjacent = -1;
    if (action == PREVIOUS || action == NEXT)
    {
        int position = -1;
        for (unsigned i = 0; i < tile_count; ++i)
            if ((int)tiles[i].index == current) position = (int)i;
        int next = position + (action == NEXT ? 1 : -1);
        while (position >= 0 && next >= 0 && next < (int)tile_count)
        {
            if (!library.item(tiles[next].index).directory)
            {
                adjacent = (int)tiles[next].index;
                break;
            }
            next += action == NEXT ? 1 : -1;
        }
        if (adjacent < 0) return;
    }
    if (history.dirty())
    {
        deferred = action;
        show_modal(UNSAVED);
        return;
    }
    if (action == PREVIOUS || action == NEXT)
    {
        open_image((unsigned)adjacent);
        return;
    }
    viewing = false;
    current = -1;
    release_image();
    if (action == ALL_PHOTOS)
    {
        page     = PHOTOS;
        album[0] = '\0';
    }
    if (action == SHOW_ALBUMS)
    {
        page     = ALBUMS;
        album[0] = '\0';
    }
    if (action == SHOW_DELETED)
    {
        page     = DELETED;
        album[0] = '\0';
    }
    query[0]   = '\0';
    search_due = 0;
    rescan();
    update_ime();
}

void App::show_modal(Modal kind)
{
    modal        = kind;
    move_scroll  = 0;
    input[0]     = '\0';
    replace_text = true;
    int selected = selected_item();
    if (kind == RENAME_ITEM && selected >= 0) copy_text(input, sizeof(input), library.item(selected).name());
    if (kind == MOVE_ITEMS) copy_text(input, sizeof(input), album);
    dragging = false;
    pressed  = NONE;
    layout();
    update_ime();
    repaint = true;
}

void App::accept_modal()
{
    Modal previous = modal;
    int   result   = 0;
    if (previous == CREATE_ALBUM)
        result = library.create_album(page == ALBUMS ? album : "", input);
    else if (previous == RENAME_ITEM)
    {
        int index = selected_item();
        result    = index < 0 ? -EINVAL : library.rename_item(library.item(index), input);
    }
    else if (previous == MOVE_ITEMS)
    {
        if (!strcmp(input, "/")) input[0] = '\0';
        if (!valid_relative(input, true))
        {
            report(-EINVAL, "");
            return;
        }
        perform_batch(MOVE);
        return;
    }
    else if (previous == CONFIRM_DELETE || previous == CONFIRM_EMPTY)
    {
        perform_batch(previous == CONFIRM_EMPTY ? EMPTY_TRASH : DELETE_ITEMS);
        return;
    }
    if (result)
    {
        report(result, "");
        return;
    }
    modal = NO_MODAL;
    rescan();
    report(0, tr("gallery.text.operation_completed", "操作完成"));
    update_ime();
}

void App::perform_batch(int action)
{
    // No rescan/reallocation occurs until all selected Item references have
    // finished. Partial success is reported instead of pretending a batch is atomic.
    unsigned completed = 0, failed = 0;
    int      failure              = 0;
    char     retained[PATH_BYTES] = {};
    for (unsigned i = 0; i < library.count(); ++i)
    {
        Item &entry = library.item(i);
        if (!entry.selected && action != EMPTY_TRASH) continue;
        char created[PATH_BYTES];
        int  result;
        if (action == MOVE)
            result = library.move_item(entry, input);
        else if (action == RESTORE)
            result = library.restore_item(entry, created);
        else if (entry.directory)
            result = library.remove_empty_album(entry);
        else if (page == DELETED)
            result = library.remove_item(entry);
        else
            result = library.trash_item(entry);
        if (result)
        {
            ++failed;
            failure = result;
        }
        else
            ++completed;
        if (library.recovery[0]) copy_text(retained, sizeof(retained), library.recovery);
        if (result == -EACCES || result == -ESTALE) break;
    }
    modal = NO_MODAL;
    rescan();
    if (failed)
        report(failure, "");
    else
        set_status(tr("gallery.text.operation_completed", "操作完成"));
    char detail[PATH_BYTES + 128];
    snprintf(detail, sizeof(detail), tr("gallery.text.u_completed_u_failed_s", "%u 项完成，%u 项失败。%s"), completed, failed,
             status);
    copy_text(status, sizeof(status), detail);
    if (retained[0])
    {
        size_t used = strlen(status);
        snprintf(status + used, sizeof(status) - used, " [%s]", retained);
    }
    update_ime();
}

void App::command(int action)
{
    if (action == RETRY_ACCESS)
    {
        request_access();
        return;
    }
    if (!ready) return;
    if (modal != NO_MODAL)
    {
        if (action == FIELD)
        {
            replace_text = false;
            return;
        }
        if (modal == MOVE_ITEMS && action == TARGET_ROOT)
        {
            input[0] = '\0';
            layout();
            repaint = true;
            return;
        }
        if (modal == MOVE_ITEMS && action >= TARGET_BASE)
        {
            unsigned index = (unsigned)(action - TARGET_BASE);
            if (index < library.count() && library.item(index).directory)
                copy_text(input, sizeof(input), library.item(index).path);
            layout();
            repaint = true;
            return;
        }
        if (action == CANCEL)
        {
            modal    = NO_MODAL;
            deferred = NONE;
            layout();
            update_ime();
            repaint = true;
        }
        else if (action == ACCEPT)
            accept_modal();
        else if (modal == UNSAVED && (action == DISCARD || action == SAVE_AND_LEAVE))
        {
            if (action == SAVE_AND_LEAVE && !save()) return;
            if (action == DISCARD) history.mark_saved();
            int pending = deferred;
            deferred    = NONE;
            modal       = NO_MODAL;
            leave(pending);
            update_ime();
        }
        return;
    }
    if (action == ALL_PHOTOS || action == SHOW_ALBUMS || action == SHOW_DELETED || action == BACK ||
        action == REFRESH || action == PREVIOUS || action == NEXT)
    {
        leave(action);
        return;
    }
    if (action >= TILE_BASE)
    {
        unsigned position = (unsigned)(action - TILE_BASE);
        if (position >= tile_count) return;
        unsigned index = tiles[position].index;
        Item    &entry = library.item(index);
        search_focus   = false;
        if (multi || ctrl)
        {
            multi          = true;
            entry.selected = !entry.selected;
        }
        else if (entry.directory)
        {
            page = ALBUMS;
            copy_text(album, sizeof(album), entry.path);
            query[0] = '\0';
            scroll   = 0;
            rebuild_tiles();
        }
        else if (page == DELETED)
        {
            for (unsigned i = 0; i < library.count(); ++i)
                library.item(i).selected = i == index;
        }
        else
        {
            open_image(index);
            return;
        }
        layout();
        update_ime();
    }
    else if (action == SEARCH)
    {
        search_focus = true;
        replace_text = true;
        update_ime();
    }
    else if (action == IMPORT)
    {
        char source[PATH_BYTES] = {}, initial[PATH_BYTES];
        library.absolute(page == ALBUMS ? album : "", initial);
        xapi_FileDialog(XAPI_FILE_DIALOG_OPEN, (char *)tr("gallery.text.import_photo", "导入照片"), initial, source, sizeof(source));
        reset_input();
        discard_input();
        if (source[0])
        {
            char created[PATH_BYTES];
            int  result = library.import_file(source, page == ALBUMS ? album : "", created);
            report(result, tr("gallery.text.photo_imported_the_source_file_was_preserved", "已导入照片，来源文件已保留"));
            char summary[sizeof(status)];
            copy_text(summary, sizeof(summary), status);
            rescan();
            set_status(summary);
        }
    }
    else if (action == NEW_ALBUM)
        show_modal(CREATE_ALBUM);
    else if (action == OPEN_SELECTED)
    {
        int selected = selected_item();
        if (selected >= 0 && !library.item(selected).directory) open_image((unsigned)selected);
    }
    else if (action == RENAME && selected_item() >= 0)
        show_modal(RENAME_ITEM);
    else if (action == MOVE && selected_count())
        show_modal(MOVE_ITEMS);
    else if (action == DELETE_ITEMS && selected_count())
        show_modal(CONFIRM_DELETE);
    else if (action == EMPTY_TRASH && page == DELETED && library.count())
        show_modal(CONFIRM_EMPTY);
    else if (action == RESTORE && selected_count())
        perform_batch(RESTORE);
    else if (action == SELECT)
    {
        multi = !multi;
        if (!multi)
            for (unsigned i = 0; i < library.count(); ++i)
                library.item(i).selected = false;
    }
    else if (action == SORT)
    {
        sort_names = !sort_names;
        rebuild_tiles();
    }
    else if (action == SEARCH_ALL)
    {
        search_all = !search_all;
        scroll     = 0;
        rebuild_tiles();
    }
    else if (action == UP)
    {
        parent_path(album);
        query[0] = '\0';
        scroll   = 0;
        rebuild_tiles();
    }
    else if (viewing)
    {
        if (action == FIT)
            picturer_fit(view);
        else if (action == ACTUAL)
            zoom(1, body.x + body.w / 2, body.y + body.h / 2);
        else if (action == ZOOM_OUT)
            zoom(view.scale / 1.25, body.x + body.w / 2, body.y + body.h / 2);
        else if (action == ZOOM_IN)
            zoom(view.scale * 1.25, body.x + body.w / 2, body.y + body.h / 2);
        else if (action == ROTATE || action == FLIP || action == APPLY_CROP)
            transform(action);
        else if (action == CROP)
        {
            cropping  = !cropping;
            crop_rect = {0, 0, 0, 0};
        }
        else if (action == SAVE_COPY)
            save();
        else if (action == UNDO || action == REDO)
        {
            bool changed = action == UNDO ? history.undo(edited) : history.redo(edited);
            if (changed)
            {
                cropping          = false;
                view.image_width  = edited.width;
                view.image_height = edited.height;
                picturer_fit(view);
                set_status(tr("gallery.text.edits_updated", "编辑已更新"));
            }
        }
    }
    layout();
    repaint = true;
}

Point App::image_point(int x, int y) const
{
    return {clamp((int)((x - body.x - view.x) / view.scale), 0, maximum(0, view.image_width - 1)),
            clamp((int)((y - body.y - view.y) / view.scale), 0, maximum(0, view.image_height - 1))};
}

void App::move_pointer(int x, int y)
{
    pointer = {x, y};
    if (!dragging) return;
    if (abs(x - press_point.x) > 3 || abs(y - press_point.y) > 3) drag_moved = true;
    if (cropping)
    {
        Point end = image_point(x, y);
        crop_rect = between(crop_start, end);
    }
    else
    {
        view.x = drag_x + x - press_point.x;
        view.y = drag_y + y - press_point.y;
        picturer_clamp_position(view);
    }
    repaint = true;
}

void App::character(UINT64 packed)
{
    if (ctrl) return;
    bool editing = modal == CREATE_ALBUM || modal == RENAME_ITEM || modal == MOVE_ITEMS;
    if (!editing && (!search_focus || viewing || modal != NO_MODAL)) return;
    char bytes[8];
    memcpy(bytes, &packed, sizeof(bytes));
    size_t n = ime_utf8_scalar_bytes(bytes, 4);
    if (!n || (unsigned char)bytes[0] < 32 || (unsigned char)bytes[0] == 127) return;
    char *target = editing ? input : query;
    if (replace_text)
    {
        target[0]    = '\0';
        replace_text = false;
    }
    size_t length   = strlen(target);
    size_t capacity = editing ? sizeof(input) : sizeof(query);
    if (length + n >= capacity) return;
    memcpy(target + length, bytes, n);
    target[length + n] = '\0';
    if (!editing) search_due = xapi_GetTimeNano() + 180000000ULL;
    repaint = true;
}

void App::key(UINT64 code)
{
    // Physical/USB input also uses ASCII control bytes for these keys, while
    // synthetic SDK events may use the public XKEY constants.
    if (code == '\b')
        code = XKEY_BACKSPACE;
    else if (code == '\n' || code == '\r')
        code = XKEY_ENTER;
    else if (code == 27)
        code = XKEY_ESC;
    bool editing = modal == CREATE_ALBUM || modal == RENAME_ITEM || modal == MOVE_ITEMS;
    if (modal != NO_MODAL)
    {
        if (code == XKEY_ESC)
        {
            command(CANCEL);
            return;
        }
        // Destructive confirmation needs a fresh explicit button click.
        if (code == XKEY_ENTER && editing)
        {
            command(ACCEPT);
            return;
        }
    }
    if (editing || (search_focus && modal == NO_MODAL && !viewing))
    {
        char *target = editing ? input : query;
        if (ctrl && (code == 'a' || code == 'A'))
            replace_text = true;
        else if (code == XKEY_BACKSPACE)
        {
            size_t length                                                = strlen(target);
            target[replace_text ? 0 : ime_utf8_previous(target, length)] = '\0';
            replace_text                                                 = false;
            if (!editing)
            {
                scroll = 0;
                rebuild_tiles();
            }
        }
        else if (code == XKEY_ESC && !editing)
        {
            query[0]     = '\0';
            search_focus = false;
            rebuild_tiles();
            update_ime();
        }
        else if (code == XKEY_ENTER && !editing)
        {
            search_due = 0;
            rebuild_tiles();
        }
        repaint = true;
        return;
    }
    if (modal != NO_MODAL) return;
    if (ctrl && (code == 'f' || code == 'F') && !viewing)
        command(SEARCH);
    else if (ctrl && (code == 'a' || code == 'A') && !viewing)
    {
        multi = true;
        for (unsigned i = 0; i < tile_count; ++i)
            library.item(tiles[i].index).selected = true;
        layout();
    }
    else if (ctrl && (code == 's' || code == 'S') && viewing)
        command(SAVE_COPY);
    else if (ctrl && (code == 'z' || code == 'Z') && viewing)
        command(UNDO);
    else if (ctrl && (code == 'y' || code == 'Y') && viewing)
        command(REDO);
    else if (code == XKEY_ESC)
    {
        if (cropping)
        {
            cropping  = false;
            crop_rect = {0, 0, 0, 0};
        }
        else if (viewing)
            command(BACK);
        else
        {
            multi = false;
            for (unsigned i = 0; i < library.count(); ++i)
                library.item(i).selected = false;
        }
        layout();
    }
    else if (code == XKEY_F5)
        command(REFRESH);
    else if (code == XKEY_F2 && !viewing)
        command(RENAME);
    else if (code == XKEY_DELETE && !viewing)
        command(DELETE_ITEMS);
    else if (viewing)
    {
        if (code == XKEY_LEFT) command(PREVIOUS);
        if (code == XKEY_RIGHT) command(NEXT);
        if (code == '+' || code == '=') command(ZOOM_IN);
        if (code == '-') command(ZOOM_OUT);
        if (code == '0') command(FIT);
        if (code == '1') command(ACTUAL);
    }
    else if (code == XKEY_PAGE_DOWN || code == XKEY_PAGE_UP)
    {
        scroll = clamp(scroll + (code == XKEY_PAGE_DOWN ? body.h : -body.h), 0, maximum(0, content_height - body.h));
    }
    repaint = true;
}

void App::message(UINT64 type, UINT64 high, UINT64 low)
{
    int x = (int)(INT64)high, y = (int)(INT64)low;
    switch (type)
    {
    case MSG_RESIZE:
        width  = clamp(x, 1, 16384);
        height = clamp(y, 1, 16384);
        reset_input();
        clear_thumbnails();
        layout();
        update_ime();
        repaint = true;
        break;
    case MSG_CHAR: character(low); break;
    case MSG_KEYDOWN:
        if (low == XKEY_CTRL)
            ctrl = true;
        else if (low == XKEY_SHIFT)
            shift = true;
        else
            key(low);
        break;
    case MSG_KEYUP:
        if (low == XKEY_CTRL) ctrl = false;
        if (low == XKEY_SHIFT) shift = false;
        break;
    case MSG_MOVE: move_pointer(x, y); break;
    case MSG_LBUTTON_PRESS:
        pressed         = hit_control(x, y);
        pressed_path[0] = '\0';
        if (pressed >= TILE_BASE && pressed < TARGET_BASE)
        {
            unsigned position = (unsigned)(pressed - TILE_BASE);
            if (position < tile_count)
                copy_text(pressed_path, sizeof(pressed_path), library.item(tiles[position].index).path);
        }
        press_point = {x, y};
        drag_moved  = false;
        if (viewing && modal == NO_MODAL && body.contains(x, y) && display_pixels())
        {
            dragging   = true;
            drag_x     = view.x;
            drag_y     = view.y;
            crop_start = image_point(x, y);
        }
        break;
    case MSG_LBUTTONUP:
        move_pointer(x, y);
        dragging = false;
        if (cropping) layout();
        break;
    case MSG_LBUTTON: {
        int  action    = hit_control(x, y);
        bool same_item = true;
        if (action >= TILE_BASE && action < TARGET_BASE)
        {
            unsigned position = (unsigned)(action - TILE_BASE);
            same_item = position < tile_count && !strcmp(pressed_path, library.item(tiles[position].index).path);
        }
        if (!drag_moved && same_item && action != NONE && action == pressed)
        {
            if (action != SEARCH && action != FIELD && modal == NO_MODAL)
            {
                search_focus = false;
                update_ime();
            }
            command(action);
        }
        else if (!viewing && modal == NO_MODAL && action == NONE)
        {
            search_focus = false;
            update_ime();
        }
        pressed  = NONE;
        dragging = false;
        break;
    }
    case MSG_ROLLER:
        if (modal == MOVE_ITEMS)
        {
            int albums = 0;
            for (unsigned i = 0; i < library.count(); ++i)
                if (library.item(i).directory) ++albums;
            move_scroll = clamp(move_scroll - clamp(x, -8, 8), 0, maximum(0, albums - 1));
            layout();
            repaint = true;
            break;
        }
        if (modal != NO_MODAL) break;
        if (viewing && display_pixels())
        {
            double scale = view.scale;
            int    steps = clamp(x, -8, 8);
            while (steps > 0)
            {
                scale *= 1.25;
                --steps;
            }
            while (steps < 0)
            {
                scale /= 1.25;
                ++steps;
            }
            Point anchor =
                body.contains(pointer.x, pointer.y) ? pointer : Point{body.x + body.w / 2, body.y + body.h / 2};
            zoom(scale, anchor.x, anchor.y);
        }
        else
        {
            scroll  = clamp(scroll - clamp(x, -8, 8) * 72, 0, maximum(0, content_height - body.h));
            repaint = true;
        }
        break;
    }
}

} // namespace gallery
