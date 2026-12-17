#include <xtext_layout.h>
#include "app.h"
#include <errno.h>
#include <string.h>

namespace gallery {

using namespace xphoton;

static const UINT32 INK   = 0x243149ff;
static const UINT32 MUTED = 0x68778dff;
static const UINT32 BLUE  = 0x2865dcff;
static const UINT32 LINE  = 0xe2e8f1ff;

static void rectangle(App &app, Rect area, UINT32 color, bool filled = true)
{
    area = intersect(area, {0, 0, app.width, app.height});
    if (!area.empty())
        xapi_DrawRect(app.window, area.x, area.y, area.x + area.w - 1, area.y + area.h - 1, color, filled);
}

static void label(App &app, int x, int y, int available, const char *text, UINT32 color = INK, int size = 10)
{
    if (x < 0 || y < 0 || y + 16 > app.height || available < 12 || x >= app.width) return;
    available = minimum(available, app.width - x);
    char fitted[PATH_BYTES + 128];
    copy_text(fitted, sizeof(fitted), text);
    if ((int)xapi_CalcTextWidth(fitted, size) > available)
    {
        int low = 0, high = (int)strlen(fitted), length = high;
        while (low < high)
        {
            int middle = (low + high + 1) / 2, cut = middle;
            while (cut > 0 && ((unsigned char)fitted[cut] & 0xc0) == 0x80)
                --cut;
            char previous = fitted[cut];
            fitted[cut]   = '\0';
            int width     = (int)xapi_CalcTextWidth(fitted, size);
            fitted[cut]   = previous;
            if (width <= maximum(0, available - 22))
                low = middle;
            else
                high = middle - 1;
        }
        int cut = low;
        while (cut > 0 && ((unsigned char)fitted[cut] & 0xc0) == 0x80)
            --cut;
        if (cut < length && cut + 4 < (int)sizeof(fitted)) strcpy(fitted + cut, "...");
    }
    xapi_DrawTextTop(app.window, x, y, fitted, size, color);
}

void App::add_control(int action, Rect area, const char *text, bool enabled, bool active)
{
    if (control_count >= (int)(sizeof(controls) / sizeof(controls[0])) || area.empty()) return;
    controls[control_count++] = {action, area, text, enabled, active};
}

int App::hit_control(int x, int y) const
{
    for (int i = control_count - 1; i >= 0; --i)
        if (controls[i].enabled && controls[i].rect.contains(x, y)) return controls[i].command;
    if (!ready || viewing || modal != NO_MODAL || !body.contains(x, y)) return NONE;
    int local_x = x - body.x, local_y = y - body.y + scroll;
    for (unsigned i = 0; i < tile_count; ++i)
        if (tiles[i].rect.contains(local_x, local_y)) return TILE_BASE + (int)i;
    return NONE;
}

static void toolbar_button(App &app, int &x, int &y, int action, const char *text, bool enabled = true,
                           bool active = false)
{
    int width = (int)xapi_CalcTextWidth((char *)text, 10) + 24;
    width     = maximum(38, minimum(width, maximum(38, app.width - app.sidebar - 24)));
    if (x + width > app.width - 12 && x > app.sidebar + 12)
    {
        x  = app.sidebar + 12;
        y += 38;
    }
    app.add_control(action, {x, y, width, 30}, text, enabled, active);
    x += width + 6;
}

void App::layout()
{
    control_count = 0;
    sidebar       = width >= 760 ? 150 : 0;
    nav_height    = sidebar ? 0 : 42;
    search_box    = {maximum(105, width / 5), 16, maximum(24, width - maximum(105, width / 5) - 20), 34};
    if (viewing) search_box = {0, 0, 0, 0};
    int x = sidebar + 12, y = 70;
    if (ready)
    {
        if (viewing)
        {
            toolbar_button(*this, x, y, BACK, tr("gallery.text.back", "返回"));
            toolbar_button(*this, x, y, PREVIOUS, "<");
            toolbar_button(*this, x, y, NEXT, ">");
            toolbar_button(*this, x, y, FIT, tr("gallery.text.fit", "适应"), display_pixels(), view.fit);
            toolbar_button(*this, x, y, ACTUAL, "100%", display_pixels());
            toolbar_button(*this, x, y, ZOOM_OUT, "-", display_pixels());
            toolbar_button(*this, x, y, ZOOM_IN, "+", display_pixels());
            if (page != DELETED)
            {
                toolbar_button(*this, x, y, ROTATE, tr("gallery.text.rotate", "旋转"), display_pixels());
                toolbar_button(*this, x, y, FLIP, tr("gallery.text.flip", "翻转"), display_pixels());
                toolbar_button(*this, x, y, CROP, tr("gallery.text.crop", "裁剪"), display_pixels(), cropping);
                if (cropping) toolbar_button(*this, x, y, APPLY_CROP, tr("gallery.text.apply_crop", "应用裁剪"), !crop_rect.empty());
                toolbar_button(*this, x, y, UNDO, tr("gallery.text.undo", "撤销"), history.can_undo());
                toolbar_button(*this, x, y, REDO, tr("gallery.text.redo", "重做"), history.can_redo());
                toolbar_button(*this, x, y, SAVE_COPY, tr("gallery.text.save_copy", "另存副本"), history.dirty(), history.dirty());
            }
        }
        else
        {
            add_control(SEARCH, search_box, "");
            if (page != DELETED)
            {
                toolbar_button(*this, x, y, IMPORT, tr("gallery.text.import", "导入"), true, true);
                toolbar_button(*this, x, y, NEW_ALBUM, tr("gallery.text.new_album", "新建相册"));
            }
            toolbar_button(*this, x, y, SELECT, multi ? tr("gallery.text.done", "完成选择") : tr("gallery.text.select", "选择"), true, multi);
            toolbar_button(*this, x, y, SORT, sort_names ? tr("gallery.text.by_name", "名称排序") : tr("gallery.text.by_date", "时间排序"));
            toolbar_button(*this, x, y, REFRESH, tr("gallery.text.refresh", "刷新"));
            if (page == ALBUMS && album[0]) toolbar_button(*this, x, y, UP, tr("gallery.text.up", "上一级"));
            if (page == ALBUMS) toolbar_button(*this, x, y, SEARCH_ALL, tr("gallery.text.search_all", "搜索全部"), true, search_all);
            if (selected_count())
            {
                int single = selected_item();
                if (single >= 0 && !library.item(single).directory)
                    toolbar_button(*this, x, y, OPEN_SELECTED, tr("gallery.text.view", "查看"));
                if (page != DELETED)
                {
                    toolbar_button(*this, x, y, RENAME, tr("gallery.text.rename", "重命名"), selected_item() >= 0);
                    bool photos_only = true;
                    for (unsigned i = 0; i < library.count(); ++i)
                        if (library.item(i).selected && library.item(i).directory) photos_only = false;
                    toolbar_button(*this, x, y, MOVE, tr("gallery.text.move_to", "移动到"), photos_only);
                }
                else
                    toolbar_button(*this, x, y, RESTORE, tr("gallery.text.restore", "恢复"));
                toolbar_button(*this, x, y, DELETE_ITEMS,
                               page == DELETED ? tr("gallery.text.delete_forever", "永久删除") : tr("gallery.text.delete", "删除"));
            }
            if (page == DELETED)
                toolbar_button(*this, x, y, EMPTY_TRASH, tr("gallery.text.empty_trash", "清空"), library.count() > 0);
        }
        const char *names[]   = {tr("gallery.text.photos", "所有照片"), tr("gallery.text.albums", "相册"), tr("gallery.text.deleted", "最近删除")};
        int         actions[] = {ALL_PHOTOS, SHOW_ALBUMS, SHOW_DELETED};
        for (int i = 0; i < 3; ++i)
        {
            Rect area = sidebar ? Rect{10, 82 + i * 46, sidebar - 20, 36}
                                : Rect{i * width / 3 + 3, height - nav_height + 4, maximum(1, width / 3 - 6), 34};
            add_control(actions[i], area, names[i], true, page == i);
        }
    }
    top  = ready ? y + 44 : 68;
    body = {sidebar, top, maximum(0, width - sidebar), maximum(0, height - top - 30 - nav_height)};
    picturer_resize(view, body.w, body.h);
    int     columns    = clamp((body.w - 16) / 154, 1, 8);
    int     card_width = maximum(20, (body.w - 16) / columns - 10);
    // Even on a very tall screen the viewport has at most 64 visible cards,
    // matching the fixed-size thumbnail cache and avoiding decode thrashing.
    int     card_height = maximum(180, body.h / 7 + 1);
    int     cursor_y = 12, column = 0;
    int64_t previous_day = -9223372036854775807LL;
    for (unsigned i = 0; i < tile_count; ++i)
    {
        const Item &entry   = library.item(tiles[i].index);
        int64_t     day     = entry.modified / 86400;
        bool        heading = !sort_names && page == PHOTOS && day != previous_day;
        if (heading)
        {
            if (column) cursor_y += card_height + 12;
            column    = 0;
            cursor_y += 32;
        }
        tiles[i].heading = heading;
        tiles[i].rect    = {12 + column * (card_width + 10), cursor_y, card_width, card_height};
        previous_day     = day;
        if (++column == columns)
        {
            column    = 0;
            cursor_y += card_height + 12;
        }
    }
    content_height = cursor_y + (column ? card_height + 12 : 0);
    scroll         = clamp(scroll, 0, maximum(0, content_height - body.h));
    if (!ready && permission_error && permission_error != -EACCES)
        add_control(RETRY_ACCESS, {maximum(12, width / 2 - 65), height / 2 + 75, 130, 34},
                    tr("gallery.text.retry_access", "重试授权"), true, true);
    if (modal != NO_MODAL)
    {
        control_count    = 0; // Modal input cannot fall through to the photo grid.
        int modal_width  = minimum(500, maximum(100, width - 24));
        int modal_height = modal == MOVE_ITEMS ? minimum(380, height - 30) : minimum(240, height - 30);
        int left = (width - modal_width) / 2, upper = (height - modal_height) / 2;
        int button_y = upper + modal_height - 48;
        if (modal == CREATE_ALBUM || modal == RENAME_ITEM || modal == MOVE_ITEMS)
            add_control(FIELD, {left + 20, upper + 82, modal_width - 40, 34}, "");
        if (modal == MOVE_ITEMS)
        {
            add_control(TARGET_ROOT, {left + 20, upper + 123, modal_width - 40, 28},
                        tr("gallery.text.unfiled_library_root", "未分类（照片库根目录）"), true, !input[0]);
            int row = 0, skipped = 0;
            for (unsigned i = 0; i < library.count(); ++i)
            {
                const Item &entry = library.item(i);
                if (!entry.directory) continue;
                if (skipped++ < move_scroll) continue;
                if (upper + 156 + row * 29 + 28 > button_y - 6) break;
                add_control(TARGET_BASE + (int)i, {left + 20, upper + 156 + row++ * 29, modal_width - 40, 27},
                            entry.path, true, !strcmp(input, entry.path));
            }
        }
        int button_width = minimum(120, maximum(30, (modal_width - 50) / 3));
        if (modal == UNSAVED)
        {
            add_control(SAVE_AND_LEAVE, {left + 14, button_y, button_width, 32}, tr("gallery.text.save_copy_2", "保存副本"), true,
                        true);
            add_control(DISCARD, {left + 24 + button_width, button_y, button_width, 32}, tr("gallery.text.discard", "放弃编辑"));
        }
        else
            add_control(ACCEPT, {left + 20, button_y, button_width, 32}, tr("gallery.text.confirm", "确定"), true, true);
        add_control(CANCEL, {left + modal_width - button_width - 20, button_y, button_width, 32}, tr("gallery.text.cancel", "取消"));
    }
}

static void draw_controls(App &app)
{
    for (int i = 0; i < app.control_count; ++i)
    {
        const Control &control = app.controls[i];
        if (control.command == SEARCH || control.command == FIELD) continue;
        rectangle(app, control.rect, control.active ? BLUE : 0xeaf0f8ff);
        if (!control.enabled) rectangle(app, control.rect, 0xf0f2f6ff);
        int text_width = (int)xapi_CalcTextWidth((char *)control.label, 10);
        int inset      = maximum(6, (control.rect.w - text_width) / 2);
        label(app, control.rect.x + inset, xtext_reference_y(control.rect.y, control.rect.h, XTEXT_FONT_UI, 10), control.rect.w - inset - 4, control.label,
              !control.enabled ? 0x9ba6b6ff : (control.active ? 0xffffffff : INK));
    }
}

static void draw_grid(App &app)
{
    if (app.body.empty()) return;
    // Reserve complete font lines so filenames and metadata keep their own rows.
    const int title_height   = xtext_metrics(XTEXT_FONT_UI, 10).line_height;
    const int detail_height  = xtext_metrics(XTEXT_FONT_UI, 8).line_height;
    const int caption_height = title_height + detail_height + 8;
    for (unsigned i = 0; i < app.tile_count; ++i)
    {
        const Tile &tile  = app.tiles[i];
        Rect        card  = tile.rect;
        card.x           += app.body.x;
        card.y           += app.body.y - app.scroll;
        if (card.y + card.h < app.body.y || card.y - 34 >= app.body.y + app.body.h) continue;
        const Item &entry = app.library.item(tile.index);
        if (tile.heading && card.y - 30 >= app.body.y)
        {
            char date[64];
            if (!format_date(entry.modified, date, sizeof(date),
                             app.tr("gallery.date.year_month_day", "%04d-%02u-%02u")))
                copy_text(date, sizeof(date), app.tr("gallery.text.unknown_date", "日期未知"));
            label(app, app.body.x + 16, xtext_reference_y(card.y - 32, 26, XTEXT_FONT_UI, 10),
                  app.body.w - 32, date, MUTED);
        }
        Rect clipped = intersect(card, app.body);
        rectangle(app, clipped, entry.selected ? 0xdce9ffff : 0xffffffff);
        if (entry.selected) rectangle(app, clipped, BLUE, false);
        Rect preview = {card.x + 6, card.y + 6, card.w - 12, card.h - caption_height - 6};
        rectangle(app, intersect(preview, app.body), entry.directory ? 0xe7efffff : 0xf0f3f8ff);
        if (entry.directory)
        {
            Rect folder = {preview.x + preview.w / 2 - 28, preview.y + preview.h / 2 - 18, 56, 36};
            rectangle(app, intersect(folder, app.body), 0x76a4f5ff);
            rectangle(app, intersect({folder.x, folder.y - 7, 24, 10}, app.body), 0x76a4f5ff);
        }
        else
        {
            Thumbnail *thumb = app.thumbnail(tile.index);
            if (thumb && thumb->pixels)
            {
                int x = preview.x + (preview.w - thumb->width) / 2;
                int y = preview.y + (preview.h - thumb->height) / 2;
                // Upload only the rows visible in the scrolling viewport.
                int skip = maximum(0, app.body.y - y);
                int rows = minimum(thumb->height - skip, app.body.y + app.body.h - maximum(y, app.body.y));
                if (x >= app.body.x && x + thumb->width <= app.width && rows > 0)
                    xapi_WriteBufferA(app.window, x, y + skip, thumb->width, rows,
                                      (XCOLORA *)(thumb->pixels + skip * thumb->width));
            }
            else if (preview.y + preview.h / 2 >= app.body.y &&
                     preview.y + preview.h / 2 + 20 < app.body.y + app.body.h)
                label(app, preview.x + 12, preview.y + preview.h / 2, preview.w - 24,
                      thumb && thumb->failed ? app.tr("gallery.text.no_preview", "无法预览") : "...", MUTED);
        }
        int title_top = card.y + card.h - caption_height + 4;
        if (title_top >= app.body.y && card.y + card.h <= app.body.y + app.body.h)
        {
            label(app, card.x + 9, xtext_reference_y(title_top, title_height, XTEXT_FONT_UI, 10),
                  card.w - 18, entry.name());
            char detail[80];
            if (entry.directory)
                copy_text(detail, sizeof(detail), app.tr("gallery.text.album", "相册"));
            else
                snprintf(detail, sizeof(detail), "%llu KB", (unsigned long long)((entry.bytes + 1023) / 1024));
            label(app, card.x + 9,
                  xtext_reference_y(title_top + title_height, detail_height, XTEXT_FONT_UI, 8),
                  card.w - 18, detail, MUTED, 8);
        }
        if ((app.multi || entry.selected) && card.y >= app.body.y)
        {
            rectangle(app, {card.x + card.w - 25, card.y + 10, 16, 16}, entry.selected ? BLUE : 0xffffffff);
            if (entry.selected) label(app, card.x + card.w - 22, card.y + 10, 16, "+", 0xffffffff, 8);
        }
    }
    if (app.content_height > app.body.h && app.body.h > 20)
    {
        int thumb = maximum(20, (int)((int64_t)app.body.h * app.body.h / app.content_height));
        int y     = app.body.y + (int)((int64_t)app.scroll * (app.body.h - thumb) / (app.content_height - app.body.h));
        rectangle(app, {app.width - 5, y, 3, thumb}, 0xb1bfd4ff);
    }
    if (!app.tile_count)
    {
        const char *text = app.library.scanning() ? app.tr("gallery.text.looking_for_photos", "正在寻找照片…")
                           : app.query[0]         ? app.tr("gallery.text.no_matching_filenames", "没有匹配文件名的照片")
                           : app.page == DELETED  ? app.tr("gallery.text.recently_deleted_is_empty", "最近删除为空")
                                                  : app.tr("gallery.text.no_photos_yet_choose_import_to_add_photos", "这里还没有照片，点击“导入”添加");
        label(app, app.body.x + 24, app.body.y + 60, app.body.w - 48, text, MUTED);
    }
}

static void draw_viewer(App &app)
{
    if (app.body.empty()) return;
    rectangle(app, app.body, 0x161d2aff);
    const PicturerPixel *image = app.display_pixels();
    if (!image)
    {
        label(app, app.body.x + 24, app.body.y + 50, app.body.w - 48,
              app.tr("gallery.text.cannot_display_this_image_you_can_continue_browsing", "无法显示此图片，可继续切换照片"),
              0xc3cedeFF);
        return;
    }
    size_t needed = (size_t)app.body.w * minimum(24, app.body.h);
    if (needed > app.stripe_capacity)
    {
        PicturerPixel *replacement = (PicturerPixel *)realloc(app.stripe, needed * sizeof(PicturerPixel));
        if (!replacement)
        {
            app.report(-ENOMEM, "");
            return;
        }
        app.stripe          = replacement;
        app.stripe_capacity = needed;
    }
    for (int row = 0; row < app.body.h; row += 24)
    {
        int rows = minimum(24, app.body.h - row);
        for (int y = 0; y < rows; ++y)
            for (int x = 0; x < app.body.w; ++x)
            {
                double        sx    = (x + 0.5 - app.view.x) / app.view.scale - 0.5;
                double        sy    = (row + y + 0.5 - app.view.y) / app.view.scale - 0.5;
                PicturerPixel pixel = {22, 29, 42, 255};
                if (sx >= -0.5 && sy >= -0.5 && sx < app.view.image_width - 0.5 && sy < app.view.image_height - 0.5)
                {
                    // The shared sampler takes a grayscale channel, not a packed UI color.
                    unsigned background = ((x / 12 + (row + y) / 12) & 1) ? 199 : 233;
                    pixel = picturer_sample(image, app.view.image_width, app.view.image_height, sx, sy, background);
                }
                app.stripe[y * app.body.w + x] = pixel;
            }
        xapi_WriteBufferA(app.window, app.body.x, app.body.y + row, app.body.w, rows, (XCOLORA *)app.stripe);
    }
    if (app.cropping && !app.crop_rect.empty())
    {
        Rect crop = {app.body.x + (int)(app.view.x + app.crop_rect.x * app.view.scale),
                     app.body.y + (int)(app.view.y + app.crop_rect.y * app.view.scale),
                     maximum(1, (int)(app.crop_rect.w * app.view.scale)),
                     maximum(1, (int)(app.crop_rect.h * app.view.scale))};
        rectangle(app, intersect(crop, app.body), 0xffffffff, false);
    }
}

static void draw_modal(App &app)
{
    int modal_width  = minimum(500, maximum(100, app.width - 24));
    int modal_height = app.modal == MOVE_ITEMS ? minimum(380, app.height - 30) : minimum(240, app.height - 30);
    int left = (app.width - modal_width) / 2, upper = (app.height - modal_height) / 2;
    rectangle(app, {left - 3, upper - 3, modal_width + 6, modal_height + 6}, 0x9aabc1ff);
    rectangle(app, {left, upper, modal_width, modal_height}, 0xffffffff);
    const char *title = app.modal == CREATE_ALBUM    ? app.tr("gallery.text.new_album", "新建相册")
                        : app.modal == RENAME_ITEM   ? app.tr("gallery.text.rename", "重命名")
                        : app.modal == MOVE_ITEMS    ? app.tr("gallery.text.move_to_album", "移动到相册")
                        : app.modal == UNSAVED       ? app.tr("gallery.text.keep_your_edits", "保留编辑结果？")
                        : app.modal == CONFIRM_EMPTY ? app.tr("gallery.text.empty_recently_deleted", "清空最近删除？")
                        : app.page == DELETED ? app.tr("gallery.text.permanently_delete_selected_photos", "永久删除所选照片？")
                                              : app.tr("gallery.text.delete_selected_items", "删除所选项目？");
    label(app, left + 20, upper + 20, modal_width - 40, title, INK, 12);
    const char *description =
        app.modal == CREATE_ALBUM ? app.tr("gallery.text.enter_an_album_name", "输入相册名称")
        : app.modal == RENAME_ITEM
            ? app.tr("gallery.text.enter_a_new_name_keep_a_supported_photo_extension", "输入新名称，照片请保留有效扩展名")
        : app.modal == MOVE_ITEMS ? app.tr("gallery.text.choose_an_album_scroll_to_see_more", "选择目标相册；滚轮查看更多相册")
        : app.modal == UNSAVED ? app.tr("gallery.text.saving_a_copy_preserves_the_original_photograph", "另存副本会保留原始照片")
        : app.modal == CONFIRM_EMPTY || app.page == DELETED
            ? app.tr("gallery.text.this_action_cannot_be_undone", "此操作无法恢复")
            : app.tr("gallery.text.photos_go_to_recently_deleted_albums_must_be_empty", "照片移入最近删除；仅可删除空相册");
    label(app, left + 20, upper + 52, modal_width - 40, description, MUTED);
    for (int i = 0; i < app.control_count; ++i)
        if (app.controls[i].command == FIELD)
        {
            Rect field = app.controls[i].rect;
            rectangle(app, field, 0xf3f6fbff);
            rectangle(app, field, BLUE, false);
            label(app, field.x + 10, xtext_reference_y(field.y, field.h, XTEXT_FONT_UI, 10), field.w - 20,
                  app.modal == MOVE_ITEMS && !app.input[0] ? app.tr("gallery.text.unfiled", "未分类") : app.input,
                  app.replace_text ? BLUE : INK);
        }
}

void App::render()
{
    repaint = false;
    layout();
    rectangle(*this, {0, 0, width, height}, 0xf7f9fdff);
    rectangle(*this, {0, 0, width, 62}, 0xffffffff);
    label(*this, 18, xtext_reference_y(0, 62, XTEXT_FONT_UI, 13),
          viewing ? width - 36 : maximum(70, search_box.x - 30),
          viewing ? basename(current_path) : tr("gallery.text.gallery", "相册"), INK, 13);
    if (ready && !viewing)
    {
        rectangle(*this, search_box, 0xf0f4faff);
        if (search_focus) rectangle(*this, search_box, BLUE, false);
        label(*this, search_box.x + 12,
              xtext_reference_y(search_box.y, search_box.h, XTEXT_FONT_UI, 10), search_box.w - 24,
              query[0] ? query : tr("gallery.text.search_photo_filenames", "按照片文件名搜索…"), query[0] ? INK : MUTED);
    }
    if (sidebar && ready) rectangle(*this, {0, 63, sidebar, height - 63}, 0xeff4fbff);
    if (ready)
    {
        if (viewing)
            draw_viewer(*this);
        else
            draw_grid(*this);
        if (!nav_height) rectangle(*this, {sidebar - 1, 62, 1, height - 62}, LINE);
        if (nav_height) rectangle(*this, {0, height - nav_height, width, nav_height}, 0xffffffff);
        int status_y = height - nav_height - 28;
        rectangle(*this, {sidebar, status_y, width - sidebar, 28}, 0xffffffff);
        char count[120];
        if (viewing)
            snprintf(count, sizeof(count), "%d x %d  %d%% %s", view.image_width, view.image_height,
                     (int)(view.scale * 100 + 0.5), history.dirty() ? "*" : "");
        else
            snprintf(count, sizeof(count), tr("gallery.text.u_items_u_selected", "%u 项 · 已选 %u"), tile_count,
                     selected_count());
        int count_width = (int)xapi_CalcTextWidth(count, 8) + 12;
        int status_text_y = xtext_reference_y(status_y, 28, XTEXT_FONT_UI, 8);
        label(*this, sidebar + 10, status_text_y, maximum(0, width - sidebar - count_width - 26), status, MUTED, 8);
        label(*this, maximum(sidebar + 10, width - count_width), status_text_y, count_width, count, MUTED, 8);
    }
    else
    {
        int x = maximum(20, width / 2 - 220), y = maximum(70, height / 2 - 50);
        label(*this, x, y, width - x - 20, tr("gallery.text.your_photos_all_together", "你的照片，集中珍藏"), INK, 14);
        label(*this, x, y + 40, width - x - 20,
              tr("gallery.text.allow_photo_access_to_browse_and_search_your_library", "浏览和搜索前，需要允许相册访问照片"), MUTED);
        if (permission_error == -EACCES)
            label(*this, x, y + 76, width - x - 20,
                  tr("gallery.text.access_was_not_granted_the_system_remembers_this_decision", "未获得访问权限，系统会记住本次授权决定"),
                  MUTED);
        else if (permission_error)
            label(*this, x, y + 76, width - x - 20, status, MUTED);
    }
    if (modal != NO_MODAL) draw_modal(*this);
    draw_controls(*this);
    xapi_RefreshWindow(window);
}

} // namespace gallery
