#include <errno.h>
#include <shortcut_field.h>
#include <stdio.h>
#include <string.h>
#include <x3api.h>
#include <xclipboard.h>
#include <xime.h>
#include <xj380_i18n.h>
#include <xpermissions.h>
#include <xshortcut.h>
#include <xtext_layout.h>

static const int     WIDTH = 780, HEIGHT = 382;
static HDLE          window;
static int           language, focused;
static bool          running = true, dirty = true, shift_down, loaded;
static char          source[XJ380_SHORTCUT_PATH_MAX], name[256], status[256];
static XShortcutInfo original;
static ShortcutField fields[2];
static XCOLORA       preview[96 * 96];
static bool          preview_valid;
static char          preview_path[XJ380_SHORTCUT_PATH_MAX];
static UINT64        preview_due;

struct PropertyEvent
{
    UINT64 type, high, low;
};
static struct
{
    PropertyEvent items[256];
    unsigned      head, count, lock;

    void acquire()
    {
        while (__atomic_exchange_n(&lock, 1U, __ATOMIC_ACQUIRE))
            xapi_Sleep(1);
    }
    void release()
    {
        __atomic_store_n(&lock, 0U, __ATOMIC_RELEASE);
    }
    bool push(PropertyEvent event)
    {
        acquire();
        bool available = count < 256;
        if (available) items[(head + count++) % 256] = event;
        release();
        return available;
    }
    bool pop(PropertyEvent *event)
    {
        acquire();
        bool available = count != 0;
        if (available)
        {
            *event = items[head];
            head   = (head + 1) % 256;
            --count;
        }
        release();
        return available;
    }
} events;

static char *tr(const char *key, const char *fallback)
{
    return (char *)xapi_Translate(language, key, fallback);
}

static void set_status(const char *value)
{
    snprintf(status, sizeof(status), "%s", value);
    dirty = true;
}

static bool inside(int x, int y, int left, int top, int width, int height)
{
    return x >= left && y >= top && x < left + width && y < top + height;
}

static void rounded(HDLE surface, int x, int y, int width, int height, int radius, UINT32 color)
{
    xapi_DrawRect(surface, x + radius, y, x + width - radius - 1, y + height - 1, color, true);
    xapi_DrawRect(surface, x, y + radius, x + width - 1, y + height - radius - 1, color, true);
    for (int row = 0; row < radius; ++row)
    {
        int inset = radius;
        while (inset > 0 &&
               (radius - inset + 1) * (radius - inset + 1) + (radius - row - 1) * (radius - row - 1) <= radius * radius)
            --inset;
        xapi_DrawLine(surface, x + inset, y + row, x + width - inset - 1, y + row, color);
        xapi_DrawLine(surface, x + inset, y + height - row - 1, x + width - inset - 1, y + height - row - 1, color);
    }
}

static void button(HDLE surface, int x, int y, int width, int height, const char *text, bool primary = false)
{
    rounded(surface, x, y + 1, width, height, 7, primary ? 0x0063d7ff : 0xd4d4d8ff);
    rounded(surface, x, y, width, height - 1, 7, primary ? 0x007affff : 0xffffffff);
    xtext_draw_ui_rect(surface, x + 8, y, width - 16, height - 1, text, 11, primary ? 0xffffffff : 0x34343aff,
                       XTEXT_ALIGN_CENTER);
}

static int field_width(int index)
{
    return index == 0 ? 490 : 386;
}
static int field_top(int index)
{
    return index == 0 ? 106 : 204;
}

static void draw_field(HDLE surface, int index)
{
    ShortcutField &field = fields[index];
    int            x = 262, y = field_top(index), width = field_width(index);
    bool           active = focused == index;
    rounded(surface, x - 2, y - 2, width + 4, 42, 8, active ? 0x9ecaffff : 0xf5f5f7ff);
    rounded(surface, x, y, width, 38, 6, 0xd1d1d6ff);
    rounded(surface, x + 1, y + 1, width - 2, 36, 5, 0xffffffff);
    int caret = xtext_reference_position(XTEXT_FONT_UI, 11, field.text, field.cursor);
    if (caret - field.scroll > width - 26) field.scroll = caret - width + 26;
    if (caret < field.scroll) field.scroll = caret;
    if (!field.text[0]) field.scroll = 0;
    int origin = x + 12 - field.scroll;
    int first  = origin + xtext_reference_position(XTEXT_FONT_UI, 11, field.text, field.start());
    int last   = origin + xtext_reference_position(XTEXT_FONT_UI, 11, field.text, field.end());
    if (first < x + 8) first = x + 8;
    if (last > x + width - 8) last = x + width - 8;
    if (active && last > first) xapi_DrawRect(surface, first, y + 8, last - 1, y + 29, 0xcce3ffff, true);
    XTextStyle style = xtext_style(XTEXT_FONT_UI, 11, XTEXT_ANCHOR_REFERENCE);
    XTextRect  clip  = {x + 8, y + 4, width - 16, 30};
    xapi_DrawTextEx(surface, origin, xtext_reference_y(y, 38, XTEXT_FONT_UI, 11), field.text, &style, 0x25252aff,
                    &clip);
    if (active)
    {
        xapi_DrawLine(surface, origin + caret, y + 9, origin + caret, y + 28, 0x007affff);
        XImeContext context = {};
        context.size        = sizeof(context);
        context.version     = XIME_ABI_VERSION;
        context.window      = window;
        context.control     = index + 1;
        context.flags       = XIME_CONTEXT_ENABLED;
        context.caret_x     = origin + caret;
        context.caret_y     = y + 34;
        xapi_ImeSetContext(&context);
    }
}

static void paint()
{
    INT64 result = xapi_BeginPaint(window, WIDTH, HEIGHT);
    if (result < 0) return;
    HDLE surface = (HDLE)result;
    xapi_DrawRect(surface, 0, 0, WIDTH - 1, HEIGHT - 1, 0xf5f5f7ff, true);
    xapi_DrawRect(surface, 0, 0, WIDTH - 1, 51, 0xececefff, true);
    xapi_DrawLine(surface, 0, 51, WIDTH - 1, 51, 0xd9d9deff);
    rounded(surface, 17, 19, 14, 14, 7, 0xff5f57ff);
    xapi_DrawLine(surface, 21, 23, 27, 29, 0x862d28ff);
    xapi_DrawLine(surface, 21, 29, 27, 23, 0x862d28ff);
    xtext_draw_ui_rect(surface, 76, 0, WIDTH - 152, 51, tr("shortcut.ui.properties", "快捷方式属性"), 12, 0x39393fff,
                       XTEXT_ALIGN_CENTER);
    xapi_DrawRect(surface, 0, 52, 235, 310, 0xfafafcff, true);
    xapi_DrawLine(surface, 235, 52, 235, 310, 0xe1e1e6ff);
    if (preview_valid)
    {
        XCOLORA pixels[96 * 96];
        for (unsigned i = 0; i < 96 * 96; ++i)
        {
            unsigned alpha  = preview[i].Alpha;
            pixels[i].Red   = (preview[i].Red * alpha + 250 * (255 - alpha) + 127) / 255;
            pixels[i].Green = (preview[i].Green * alpha + 250 * (255 - alpha) + 127) / 255;
            pixels[i].Blue  = (preview[i].Blue * alpha + 252 * (255 - alpha) + 127) / 255;
            pixels[i].Alpha = 255;
        }
        xapi_WriteBufferA(surface, 70, 95, 96, 96, pixels);
    }
    else
        xapi_DrawFA(surface, 80, 103, 76, (char *)"file", false);
    xtext_draw_ui_rect(surface, 18, 208, 200, 28, name, 13, 0x25252aff, XTEXT_ALIGN_CENTER);
    xtext_draw_ui_rect(surface, 18, 236, 200, 20, tr("shortcut.ui.type", "快捷方式"), 10, 0x85858dff,
                       XTEXT_ALIGN_CENTER);
    button(surface, 65, 268, 106, 28, tr("shortcut.ui.default_icon", "默认图标"));
    xtext_draw_ui_rect(surface, 262, 76, 490, 24, tr("shortcut.ui.target_path", "目标路径"), 11, 0x48484fff);
    draw_field(surface, 0);
    xtext_draw_ui_rect(surface, 262, 148, 490, 20,
                       tr("shortcut.ui.relative_hint", "相对路径以快捷方式所在文件夹为基准。"), 9, 0x85858dff);
    xtext_draw_ui_rect(surface, 262, 174, 490, 24, tr("shortcut.ui.icon_path", "图标"), 11, 0x48484fff);
    draw_field(surface, 1);
    button(surface, 660, 205, 92, 36, tr("shortcut.ui.browse_icon", "选择…"));
    xtext_draw_ui_wrapped_rect(surface, 262, 250, 490, 51, status, 10, 0xc33b39ff);
    xapi_DrawLine(surface, 0, 311, WIDTH - 1, 311, 0xdedee3ff);
    xtext_draw_ui_rect(surface, 24, 328, 490, 30, tr("shortcut.ui.save_hint", "更改将在保存后生效。"), 10, 0x85858dff);
    button(surface, 552, 328, 90, 30, tr("shortcut.ui.cancel", "取消"));
    button(surface, 654, 328, 98, 30, tr("shortcut.ui.save", "保存"), true);
    if (xapi_EndPaint(window, surface) == 0) dirty = false;
}

static bool field_path(const char *value, char *out)
{
    if (!value[0])
    {
        out[0] = 0;
        return true;
    }
    const char *slash = strrchr(source, '/');
    int         count = value[0] == '/'
                            ? snprintf(out, XJ380_SHORTCUT_PATH_MAX, "%s", value)
                            : snprintf(out, XJ380_SHORTCUT_PATH_MAX, "%.*s/%s", (int)(slash - source), source, value);
    return count >= 0 && count < XJ380_SHORTCUT_PATH_MAX;
}

static void update_preview()
{
    char path[XJ380_SHORTCUT_PATH_MAX];
    preview_valid = false;
    if (field_path(fields[1].text, path) && path[0] && xapi_QueryFileAccess(path, XFA_READ | XFA_STAT) == 0)
        preview_valid = xapi_LoadPicture(preview, 96, 96, path);
    snprintf(preview_path, sizeof(preview_path), "%s", fields[1].text);
    preview_due = 0;
    dirty       = true;
}

static void choose_icon()
{
    char path[XJ380_SHORTCUT_PATH_MAX] = {};
    INT64 result = (INT64)xapi_FileDialog(XAPI_FILE_DIALOG_OPEN, tr("shortcut.ui.choose_icon", "选择快捷方式图标"),
                                          (char *)"/system/resources/icon", path, sizeof(path));
    shift_down = false;
    if (result < 0)
    {
        set_status(tr("shortcut.ui.picker_failed", "无法打开图片选择器。"));
        return;
    }
    if (!path[0]) return;
    if (xj380_ensure_file_access(path, XFA_READ | XFA_STAT) < 0)
    {
        set_status(tr("shortcut.error.access_denied", "没有权限访问该文件。"));
        return;
    }
    XCOLORA pixels[16 * 16];
    if (!xapi_LoadPicture(pixels, 16, 16, path))
    {
        set_status(tr("shortcut.ui.invalid_icon", "请选择可读取的 PNG、JPEG 或 BMP 图片。"));
        return;
    }
    fields[1].set(path);
    focused = 1;
    set_status("");
    update_preview();
}

static void save()
{
    if (!fields[0].text[0])
    {
        set_status(tr("shortcut.ui.empty_target", "请输入目标路径。"));
        return;
    }
    char icon[XJ380_SHORTCUT_PATH_MAX];
    if (!field_path(fields[1].text, icon))
    {
        set_status(tr("shortcut.error.path_too_long", "路径过长。"));
        return;
    }
    if (icon[0])
    {
        if (xj380_ensure_file_access(icon, XFA_READ | XFA_STAT) < 0)
        {
            set_status(tr("shortcut.error.access_denied", "没有权限访问该文件。"));
            return;
        }
        XCOLORA pixels[16 * 16];
        if (!xapi_LoadPicture(pixels, 16, 16, icon))
        {
            set_status(tr("shortcut.ui.invalid_icon", "请选择可读取的 PNG、JPEG 或 BMP 图片。"));
            return;
        }
    }
    char directory[XJ380_SHORTCUT_PATH_MAX];
    snprintf(directory, sizeof(directory), "%s", source);
    char *slash                       = strrchr(directory, '/');
    slash[slash == directory ? 1 : 0] = 0;
    if (xj380_ensure_file_access(source, XFA_READ | XFA_WRITE | XFA_REMOVE | XFA_STAT) < 0 ||
        xj380_ensure_file_access(directory, XFA_WRITE | XFA_CREATE | XFA_REMOVE) < 0)
    {
        set_status(tr("shortcut.error.access_denied", "没有权限修改快捷方式。"));
        return;
    }
    int result = xj380_update_shortcut(source, fields[0].text, fields[1].text, loaded ? &original : NULL);
    if (!result)
    {
        running = false;
        return;
    }
    if (result == -EAGAIN)
        set_status(tr("shortcut.ui.changed_externally", "快捷方式已在其他窗口更改，请重新打开属性。"));
    else
        set_status(tr("shortcut.ui.save_failed", "无法保存更改，原快捷方式已保留。"));
}

static void field_click(int x, int index)
{
    focused                 = index;
    ShortcutField &field    = fields[index];
    unsigned       offset   = 0;
    int            position = x - 274 + field.scroll;
    while (field.text[offset])
    {
        unsigned next  = offset + (unsigned)ime_utf8_scalar_bytes(field.text + offset, strlen(field.text + offset));
        int      left  = xtext_reference_position(XTEXT_FONT_UI, 11, field.text, offset);
        int      right = xtext_reference_position(XTEXT_FONT_UI, 11, field.text, next);
        if (position < (left + right) / 2) break;
        offset = next;
    }
    field.move(offset, shift_down);
    dirty = true;
}

static void clipboard_event(const PropertyEvent &event)
{
    UINT64    request = event.type == MSG_PASTE ? event.high : event.low;
    XClipInfo info;
    if (xapi_GetPasteInfo(request, &info) < 0 || info.window != window)
    {
        xapi_FinishPaste(request, 0);
        return;
    }
    ShortcutField &field = fields[focused];
    if (event.type == MSG_EDIT)
    {
        if (event.high == XCLIP_EDIT_SELECT_ALL)
        {
            field.anchor = 0;
            field.cursor = (unsigned)strlen(field.text);
        }
        else if (field.start() != field.end() &&
                 xapi_ClipboardSetText(field.text + field.start(), field.end() - field.start()) >= 0 &&
                 event.high == XCLIP_EDIT_CUT)
            field.insert("", 0);
    }
    else
        for (unsigned i = 0; i < info.count; ++i)
        {
            if (info.entries[i].format != XCLIP_TEXT) continue;
            char   text[XJ380_SHORTCUT_PATH_MAX];
            UINT64 bytes = info.entries[i].bytes;
            if (bytes >= sizeof(text) || xapi_ReadPaste(request, XCLIP_TEXT, text, bytes) != (INT64)bytes ||
                !field.insert(text, (unsigned)bytes))
                set_status(tr("shortcut.ui.invalid_input", "路径过长或包含无效字符，未插入内容。"));
            break;
        }
    xapi_FinishPaste(request, 0);
    dirty = true;
}

static void process_event(const PropertyEvent &event)
{
    ShortcutField &field = fields[focused];
    if (event.type == MSG_KEYDOWN && event.low == XKEY_SHIFT)
        shift_down = true;
    else if (event.type == MSG_KEYUP && event.low == XKEY_SHIFT)
        shift_down = false;
    else if (event.type == MSG_PASTE || event.type == MSG_EDIT)
        clipboard_event(event);
    else if (event.type == MSG_CHAR)
    {
        char text[8] = {};
        memcpy(text, &event.low, sizeof(event.low));
        unsigned bytes = (unsigned)ime_utf8_scalar_bytes(text, 4);
        if (bytes && !field.insert(text, bytes))
            set_status(tr("shortcut.ui.invalid_input", "路径过长或包含无效字符，未插入内容。"));
        dirty = true;
    }
    else if (event.type == MSG_SPCHAR)
    {
        UINT64 key = event.low;
        if (key == '\b')
            field.erase(true);
        else if (key == XKEY_DELETE)
            field.erase(false);
        else if (key == XKEY_LEFT)
            field.left(shift_down);
        else if (key == XKEY_RIGHT)
            field.right(shift_down);
        else if (key == XKEY_HOME)
            field.move(0, shift_down);
        else if (key == XKEY_END)
            field.move((unsigned)strlen(field.text), shift_down);
        else if (key == '\t')
            focused = 1 - focused;
        else if (key == '\n')
            save();
        else if (key == 27 || key == XKEY_ESC)
            running = false;
        dirty = true;
    }
    else if (event.type == MSG_LBUTTON)
    {
        int x = (int)event.high, y = (int)event.low;
        if (inside(x, y, 10, 12, 28, 28) || inside(x, y, 552, 328, 90, 30))
            running = false;
        else if (inside(x, y, 654, 328, 98, 30))
            save();
        else if (inside(x, y, 660, 205, 92, 36))
            choose_icon();
        else if (inside(x, y, 65, 268, 106, 28))
        {
            fields[1].set("");
            update_preview();
        }
        else
            for (int i = 0; i < 2; ++i)
                if (inside(x, y, 262, field_top(i), field_width(i), 38)) field_click(x, i);
    }
}

static void message(UINT64 type, UINT64 high, UINT64 low)
{
    if (type != MSG_CHAR && type != MSG_SPCHAR && type != MSG_KEYDOWN && type != MSG_KEYUP && type != MSG_LBUTTON &&
        type != MSG_PASTE && type != MSG_EDIT)
        return;
    PropertyEvent event = {type, high, low};
    while (!events.push(event))
        xapi_Sleep(1);
}

extern "C" int main(int argc, char *argv[], char *envp[])
{
    (void)envp;
    const char *path = argc > 1 ? argv[1] : argc == 1 ? argv[0] : NULL;
    if (!path || path[0] != '/' || !xj380_is_shortcut(path) || strlen(path) >= sizeof(source)) return 1;
    strcpy(source, path);
    const char *base = strrchr(source, '/') + 1;
    if (xj380_shortcut_label(base, name, sizeof(name)) < 0) return 1;
    language     = xj380_read_language();
    XWINDOW info = {};
    info.width   = WIDTH;
    info.height  = HEIGHT;
    info.sets    = XWIN_FRAME_OFF;
    info.title   = tr("shortcut.ui.properties", "快捷方式属性");
    xapi_CreateWindow(&window, &info);
    if (!window) return 1;
    xapi_SetIcon(window, (char *)"/system/resources/icon/unknowfile.png");
    if (xj380_ensure_file_access(source, XFA_READ | XFA_STAT) == 0 && xj380_read_shortcut(source, &original) == 0)
    {
        loaded = true;
        fields[0].set(original.path);
        fields[1].set(original.icon);
    }
    else
        set_status(tr("shortcut.ui.load_failed", "无法读取快捷方式，请检查路径和读取权限。"));
    update_preview();
    xapi_ClipboardAttach(window, XCLIP_STANDARD, XCLIP_FORMAT_BIT(XCLIP_TEXT));
    SetMsgPrcor(window, message);
    while (running)
    {
        PropertyEvent event;
        while (running && events.pop(&event))
            process_event(event);
        if (strcmp(preview_path, fields[1].text) && !preview_due) preview_due = xapi_GetTimeNano() + 350000000ULL;
        if (preview_due && xapi_GetTimeNano() >= preview_due) update_preview();
        if (running && dirty) paint();
        xapi_Sleep(16);
    }
    xapi_CloseWindow(window);
    return 0;
}
