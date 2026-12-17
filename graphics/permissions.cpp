#include <graphics/permissions.h>
#include <graphics/pointer_capture.h>
#include <graphics/ime.h>
#include <graphics/text_layout.h>
#include <user/permissions.h>
#include <user/settings.h>
#include <user/i18n.h>
#include <fs/vfs/vfs.h>
#include <ime_utf8.h>
#include <proto.hpp>
#include <ps2/mouse.h>
#include <stdio.h>
#include <xapi_json.h>

SHEET *permission_ct_sheet_img;
static uint64_t displayed_token;
static int panel_x, panel_y, panel_w, button_y, button_height;
static bool armed;
static int pressed_button;
extern mouse_dec ms_dec;
extern SHEET *mouse_ct_sheet_img;
static int dialog_language;
static int text_size = 14, row_height = 30;

static int read_language()
{
    // The approving user's preference belongs to the session, not to an old
    // application's owner. Copy its name under the permission lock; all VFS,
    // allocation and parsing happen after that short snapshot has completed.
    char username[64], path[128];
    if (!permissions_session_name(username, sizeof(username)) || strchr(username, '/') ||
        strchr(username, '\\') || !strcmp(username, ".") || !strcmp(username, ".."))
        return XJ380_LANGUAGE_ZH_CN;
    snprintf(path, sizeof(path), "/users/%s/settings.json", username);
    vfs_node_t node = vfs_open(path);
    if (!node) return XJ380_LANGUAGE_ZH_CN;
    size_t size = node->size;
    if (!size || size > 65535 || (node->type & (file_dir | file_block | file_stream | file_pipe | file_socket)))
    {
        vfs_close(node);
        return XJ380_LANGUAGE_ZH_CN;
    }
    char *json = (char *)malloc(size + 1);
    size_t got = json ? vfs_read(node, json, 0, size) : 0;
    vfs_close(node);
    if (!json) return XJ380_LANGUAGE_ZH_CN;
    json[size] = 0;
    bool valid = got == size && strlen(json) == size;
    // The shared JSON parser is recursive. Bound nesting before parsing a
    // user-writable preference file on the graphics worker's kernel stack.
    int depth = 0;
    bool quoted = false, escaped = false;
    for (size_t i = 0; valid && i < size; ++i)
    {
        char c = json[i];
        if (quoted)
        {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') quoted = false;
        }
        else if (c == '"') quoted = true;
        else if (c == '{' || c == '[') valid = ++depth <= 24;
        else if (c == '}' || c == ']') valid = --depth >= 0;
    }
    int language = XJ380_LANGUAGE_ZH_CN;
    XJsonDocument document = {};
    if (valid && !depth && !quoted && xapi_parseJson(json, &document) == XAPI_JSON_PARSE_OK &&
        document.root && document.root->type == XAPI_JSON_VALUE_OBJECT)
    {
        XJsonValue *value = xapi_jsonObjectGet(document.root, "language");
        if (value && value->type == XAPI_JSON_VALUE_NUMBER)
            language = xj380_language_from_number(&value->as.numberValue);
    }
    xapi_freeJsonDocument(&document);
    free(json);
    return language;
}

bool graphics_permissions_active()
{
    return __atomic_load_n(&displayed_token, __ATOMIC_ACQUIRE) != 0;
}

static const char *type_name(UserType type)
{
    static const char *keys[] = {"permissions.root", "permissions.system", "permissions.admin", "permissions.visitor", "permissions.custom"};
    if (type < XUT_Root || type > XUT_Custom) return xj380_translate(dialog_language, "permissions.invalid", NULL);
    return xj380_translate(dialog_language, keys[type], NULL);
}

static void sanitize(char *out, size_t capacity, const char *value)
{
    // Keep metadata from inserting control characters into the trusted prompt.
    size_t length = strlen(value), used = 0;
    for (size_t i = 0; i < length;)
    {
        size_t n = ime_utf8_scalar_bytes(value + i, length - i);
        if (!n || (unsigned char)value[i] < 32 || value[i] == 0x7f)
        {
            if (used + 1 >= capacity) break;
            out[used++] = '?';
            ++i;
        }
        else
        {
            if (used + n >= capacity) break;
            memcpy(out + used, value + i, n);
            used += n;
            i += n;
        }
    }
    out[used] = 0;
}

static size_t fitting_prefix(const char *value, int width, int size)
{
    uint16_t boundaries[512];
    size_t count = 1, bytes = 0;
    boundaries[0] = 0;
    while (value[bytes] && count < 512)
    {
        bytes += ime_utf8_scalar_bytes(value + bytes, strlen(value + bytes));
        boundaries[count++] = (uint16_t)bytes;
    }
    char candidate[512];
    size_t low = 0, high = count;
    while (low + 1 < high)
    {
        size_t middle = (low + high) / 2;
        memcpy(candidate, value, boundaries[middle]);
        candidate[boundaries[middle]] = 0;
        if (text_advance(candidate, size) <= width) low = middle;
        else high = middle;
    }
    return boundaries[low];
}

static void text(int x, int y, const char *value, int width = 0, bool center = false, bool tail = false,
                 int size = 0, int height = 0)
{
    char safe[512], fitted[512];
    sanitize(safe, sizeof(safe), value);
    if (!size) size = text_size;
    if (!height) height = row_height;
    if (!width) width = panel_x + panel_w - 20 - x;
    if (text_advance(safe, size) > width)
    {
        if (tail)
        {
            const char *suffix = safe;
            do
            {
                suffix += ime_utf8_scalar_bytes(suffix, strlen(suffix));
                snprintf(fitted, sizeof(fitted), "...%s", suffix);
            } while (*suffix && text_advance(fitted, size) > width);
        }
        else
        {
            size_t bytes = fitting_prefix(safe, width - text_advance("...", size), size);
            memcpy(fitted, safe, bytes);
            memcpy(fitted + bytes, "...", 4);
        }
    }
    else strcpy(fitted, safe);
    text_draw_in_rect(permission_ct_sheet_img, fitted, {235, 240, 248, 255},
                      x, y, width, height, size, false, center);
}

static void path_text(int y, const char *label, const char *path)
{
    char value[512], safe[512], first[512];
    snprintf(value, sizeof(value), "%s %s", label, path);
    sanitize(safe, sizeof(safe), value);
    int width = panel_w - 40;
    size_t bytes = fitting_prefix(safe, width, text_size);
    memcpy(first, safe, bytes);
    first[bytes] = 0;
    text(panel_x + 20, y, first);
    if (safe[bytes]) text(panel_x + 20, y + row_height, safe + bytes, width, false, true);
}

void graphics_permissions_initialize()
{
    if (!sht_img || sht_img->scrx < 480 || sht_img->scry < 440) return;
    create_sheet(sht_img, 0, 0, sht_img->scrx, sht_img->scry, FixedSheetType, 32765,
                 &permission_ct_sheet_img);
    permissions_set_backend(permission_ct_sheet_img != NULL);
}

void graphics_permissions_poll()
{
    if (!permission_ct_sheet_img) return;
    PermissionPrompt prompt = {};
    bool pending = permissions_prompt(&prompt);
    uint64_t previous = __atomic_load_n(&displayed_token, __ATOMIC_ACQUIRE);
    if ((!pending && !previous) || (pending && previous == prompt.token)) return;
    // Close application input before revoking the pointer and discarding
    // pending input. A dismissed prompt keeps the gate until the reset is done.
    if (pending) __atomic_store_n(&displayed_token, prompt.token, __ATOMIC_RELEASE);
    graphics_pointer_cancel_all(XPOINTER_CANCEL_SECURITY);
    graphics_input_reset();
    size_t bytes = (size_t)sht_img->scrx * sht_img->scry * sizeof(SHEET_BUFFER);
    memset(permission_ct_sheet_img->buffer, 0, bytes);
    if (pending)
    {
        dialog_language = read_language();
        // Grow content bands and hit regions with the larger UI font. Retain
        // a readable compact layout for the minimum 480x440 display.
        bool regular = sht_img->scrx >= 640 && sht_img->scry >= 650;
        bool medium = !regular && sht_img->scrx >= 640 && sht_img->scry >= 570;
        text_size = regular ? 14 : medium ? 12 : 10;
        row_height = regular ? 30 : medium ? 26 : 20;
        button_height = regular ? 46 : medium ? 42 : 34;
        int metadata_top = regular ? 64 : medium ? 54 : 44;
        int permission_top = metadata_top + 8 * row_height + 10;
        int button_top = permission_top + 7 * row_height + (regular ? 20 : medium ? 16 : 12);
        int panel_height = button_top + button_height + 20;
        panel_w = sht_img->scrx > 992 ? 960 : sht_img->scrx - 32;
        panel_x = (sht_img->scrx - panel_w) / 2;
        panel_y = (sht_img->scry - panel_height) / 2;
        button_y = panel_y + button_top;
        draw_rect(sht_img, permission_ct_sheet_img, 0, 0, sht_img->scrx - 1, sht_img->scry - 1,
                  {8, 12, 24, 180});
        draw_rect(sht_img, permission_ct_sheet_img, panel_x, panel_y, panel_x + panel_w, panel_y + panel_height,
                  {28, 36, 54, 255});
        text(panel_x + 20, panel_y + 12, xj380_translate(dialog_language, "permissions.xj380_permission_approval", NULL),
             0, false, false, text_size + 4, row_height + 8);
        char line[512];
        snprintf(line, sizeof(line), xj380_translate(dialog_language, "permissions.program_s", NULL), prompt.name);
        text(panel_x + 20, panel_y + metadata_top, line);
        snprintf(line, sizeof(line), "PID: %llu   PPID: %llu   TID: %llu",
                 (unsigned long long)prompt.pid, (unsigned long long)prompt.ppid, (unsigned long long)prompt.tid);
        text(panel_x + 20, panel_y + metadata_top + row_height, line);
        snprintf(line, sizeof(line), xj380_translate(dialog_language, "permissions.owner_s", NULL), prompt.user);
        text(panel_x + 20, panel_y + metadata_top + 2 * row_height, line);
        snprintf(line, sizeof(line), xj380_translate(dialog_language, "permissions.current_s_target_s", NULL),
                 type_name(prompt.current_type), type_name(prompt.target_type));
        text(panel_x + 20, panel_y + metadata_top + 3 * row_height, line);
        path_text(panel_y + metadata_top + 4 * row_height, xj380_translate(dialog_language, "permissions.executable", NULL), prompt.path);
        if (prompt.resource[0])
            path_text(panel_y + metadata_top + 6 * row_height,
                      xj380_translate(dialog_language, "permissions.requested_file_directory", NULL), prompt.resource);
        if (prompt.special_id)
        {
            const char *description = prompt.special_id == XSPT_ReadPicture ?
                xj380_translate(dialog_language, "permissions.list_and_read_your_pictures", NULL) :
                prompt.special_id == XSPT_WritePicture ? xj380_translate(dialog_language, "permissions.create_and_write_your_pictures", NULL) :
                xj380_translate(dialog_language, "permissions.delete_your_pictures", NULL);
            snprintf(line, sizeof(line), xj380_translate(dialog_language, "permissions.special_permission_llu_s", NULL),
                     (unsigned long long)prompt.special_id, description);
            text(panel_x + 20, panel_y + permission_top, line);
            int explanation_y = panel_y + permission_top + row_height + 20;
            text(panel_x + 20, explanation_y,
                 xj380_translate(dialog_language, "permissions.your_choice_is_remembered_for_this_user_and_executable", NULL));
            text(panel_x + 20, explanation_y + row_height + 4,
                 xj380_translate(dialog_language, "permissions.approval_and_denial_both_apply_to_future_launches", NULL));
            text(panel_x + 20, explanation_y + 2 * (row_height + 4),
                 xj380_translate(dialog_language, "permissions.other_users_albums_are_never_included", NULL));
            text(panel_x + 20, explanation_y + 3 * (row_height + 4),
                 xj380_translate(dialog_language, "permissions.ordinary_file_grants_cannot_override_this_decision", NULL));
        }
        else
        {
            static const char *keys[] = {"permissions.r_read_program_directory", "permissions.w_write_program_directory", "permissions.cs_modify_own_settings", "permissions.nv_access_other_directories", "permissions.sv_list_system_directories", "permissions.sr_read_system_files", "permissions.sw_write_system_files"};
            for (unsigned i = 0; i < 7; ++i)
            {
                uint8_t bit = XPERM_R >> i;
                snprintf(line, sizeof(line), "%s  [%c -> %c] %s", xj380_translate(dialog_language, keys[i], NULL),
                         prompt.current & bit ? 'Y' : 'N', (prompt.current | prompt.asking) & bit ? 'Y' : 'N',
                         prompt.asking & bit ? xj380_translate(dialog_language, "permissions.requesting", NULL) : "");
                text(panel_x + 20, panel_y + permission_top + i * row_height, line);
            }
        }
        draw_rect(sht_img, permission_ct_sheet_img, panel_x + 20, button_y, panel_x + panel_w / 2 - 10,
                  button_y + button_height, {45, 112, 76, 255});
        draw_rect(sht_img, permission_ct_sheet_img, panel_x + panel_w / 2 + 10, button_y,
                  panel_x + panel_w - 20, button_y + button_height, {132, 57, 64, 255});
        text(panel_x + 20, button_y, xj380_translate(dialog_language, "permissions.approve", NULL), panel_w / 2 - 30,
             true, false, text_size, button_height);
        text(panel_x + panel_w / 2 + 10, button_y, xj380_translate(dialog_language, "permissions.deny", NULL), panel_w / 2 - 30,
             true, false, text_size, button_height);
        // A released pointer can begin a fresh click immediately, even when it
        // stays over the same button for the next permission. Pending/held
        // presses belong to the previous view and must be released first.
        armed = ms_dec.btn == 0 && !(__atomic_load_n(&ms_dec.pending_btn_down, __ATOMIC_ACQUIRE) & 1);
        pressed_button = 0;
    }
    __atomic_store_n(&displayed_token, pending ? prompt.token : 0, __ATOMIC_RELEASE);
    lift_sheet(sht_img, permission_ct_sheet_img);
    refresh_sheet(sht_img);
}

bool graphics_permissions_mouse()
{
    uint64_t token = __atomic_load_n(&displayed_token, __ATOMIC_ACQUIRE);
    if (!token) return false;
    int x = get_mouse_x(), y = get_mouse_y();
    uint8_t down = __atomic_exchange_n(&ms_dec.pending_btn_down, 0, __ATOMIC_ACQ_REL);
    uint8_t up = __atomic_exchange_n(&ms_dec.pending_btn_up, 0, __ATOMIC_ACQ_REL);
    int button = y >= button_y && y <= button_y + button_height ?
        (x >= panel_x + 20 && x <= panel_x + panel_w / 2 - 10 ? 1 :
         x >= panel_x + panel_w / 2 + 10 && x <= panel_x + panel_w - 20 ? 2 : 0) : 0;
    // A prompt never accepts a click already held when it appeared.
    if (armed && (down & 1)) pressed_button = button;
    if (armed && (up & 1))
    {
        if (pressed_button && pressed_button == button) permissions_answer(token, button == 1);
        pressed_button = 0;
    }
    if (!ms_dec.btn) armed = true;
    ms_dec.left = ms_dec.right = ms_dec.center = false;
    ms_dec.left_release_pending = false;
    ms_dec.left_press_window = ms_dec.left_release_window = NULL;
    ms_dec.win_move_lock = ms_dec.win_resize_lock = false;
    ms_dec.win_move_pending = ms_dec.win_resize_pending = false;
    ms_dec.scroll = 0;
    if (mouse_ct_sheet_img && (mouse_ct_sheet_img->bx != x || mouse_ct_sheet_img->by != y))
    {
        // The modal pixels only change when poll() replaces the prompt. Motion
        // must restore the old cursor and paint the new one, not recompose the
        // fullscreen translucent approval layer on every pointer report.
        int old_x = mouse_ct_sheet_img->bx, old_y = mouse_ct_sheet_img->by;
        int width = mouse_ct_sheet_img->width, height = mouse_ct_sheet_img->height;
        move_mouse(sht_img, mouse_ct_sheet_img, x, y);
        if (!sheet_cursor_is_separate())
        {
            refresh_part_sheet(sht_img, old_x, old_y, old_x + width, old_y + height);
            refresh_part_sheet(sht_img, x, y, x + width, y + height);
        }
    }
    ms_dec.last_mouse_x = x;
    ms_dec.last_mouse_y = y;
    ms_dec.last_btn = ms_dec.btn;
    return true;
}
