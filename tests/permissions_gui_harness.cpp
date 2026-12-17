#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <map>
#include <string>
#include <vector>
#include "../include/user/permission_types.h"
#include "../include/user/settings.h"
#include "../include/ime_utf8.h"
#include "../include/xtext.h"
#include "../include/xapi_json.h"
#include "../include/xpointer_capture.h"
#include "../OpenXJ380/lib/xapi_json_impl.inc"
struct UserInfo;
using pcb_t = void *;
using tcb_t = void *;
struct Node;
using vfs_node_t = Node *;
#include "permissions_api.inc"
struct SHEET_BUFFER { uint8_t r, g, b, a; };
struct SHEET { void *buffer; int bx = 0, by = 0, width = 24, height = 32; };
struct SHEET_INFO { unsigned scrx = 1280, scry = 768; };
static SHEET_INFO manager;
static SHEET_INFO *sht_img = &manager;
static SHEET mouse_sheet;
SHEET *mouse_ct_sheet_img = &mouse_sheet;
struct mouse_dec
{
    uint8_t btn = 0, pending_btn_down = 0, pending_btn_up = 0, last_btn = 0;
    bool left, right, center, left_release_pending, win_move_lock, win_resize_lock;
    bool win_move_pending, win_resize_pending;
    void *left_press_window, *left_release_window;
    int scroll, last_mouse_x, last_mouse_y;
};
mouse_dec ms_dec = {};
static int mouse_x, mouse_y;
static int get_mouse_x() { return mouse_x; }
static int get_mouse_y() { return mouse_y; }
static constexpr int FixedSheetType = 0;
static bool backend;
static size_t prompt_index;
static std::vector<PermissionPrompt> prompts;
static std::vector<uint64_t> answers;
bool permissions_prompt(PermissionPrompt *out)
{
    if (prompt_index == prompts.size()) return false;
    *out = prompts[prompt_index];
    return true;
}
void permissions_answer(uint64_t token, bool approved)
{
    assert(prompt_index < prompts.size() && token == prompts[prompt_index].token && approved);
    answers.push_back(token);
    ++prompt_index;
}
void permissions_set_backend(bool available) { backend = available; }
bool graphics_permissions_active();
static bool capture_cancelled;
static void graphics_pointer_cancel_all(uint32_t reason)
{
    assert(!capture_cancelled && reason == XPOINTER_CANCEL_SECURITY && graphics_permissions_active());
    capture_cancelled = true;
}
static void graphics_input_reset()
{
    assert(capture_cancelled && graphics_permissions_active());
    capture_cancelled = false;
}
static void create_sheet(SHEET_INFO *s, unsigned, unsigned, unsigned, unsigned, int, int, SHEET **out)
{
    *out = new SHEET{calloc(s->scrx * s->scry, sizeof(SHEET_BUFFER))};
}
static void draw_rect(SHEET_INFO *, SHEET *, int, int, int, int, const SHEET_BUFFER &) {}
static void lift_sheet(SHEET_INFO *, SHEET *) {}
static unsigned full_refreshes;
struct Damage { int x1, y1, x2, y2; };
static std::vector<Damage> damage;
static void refresh_sheet(SHEET_INFO *) { ++full_refreshes; }
static void refresh_part_sheet(SHEET_INFO *, int x1, int y1, int x2, int y2)
{
    damage.push_back({x1, y1, x2, y2});
}
static bool separate_cursor;
static bool sheet_cursor_is_separate() { return separate_cursor; }
static void move_mouse(SHEET_INFO *, SHEET *sheet, int x, int y) { sheet->bx = x; sheet->by = y; }
#include "../include/graphics/text_layout.h"

struct Drawn { std::string text; XTextRequest request; };
static std::vector<Drawn> drawn;
bool text_measure(const char *value, int size, bool mono, XTextMetrics *out)
{
    assert(!mono && size >= 10 && size <= 18 && ime_utf8_valid(value, strlen(value) + 1));
    *out = {};
    out->reference_top = -size * 14 / 9;
    out->reference_bottom = 2;
    for (size_t i = 0; value[i];)
    {
        size_t bytes = ime_utf8_scalar_bytes(value + i, strlen(value + i));
        int advance = bytes > 1 ? 18 : value[i] == 'i' ? 3 : value[i] == 'W' ? 12 : 7;
        out->advance_x += advance * size / 9;
        i += bytes;
    }
    return true;
}
bool ttf_text_draw(SHEET *sheet, const XTextRequest *request, const char *value, XTextMetrics *)
{
    assert(sheet && sheet->buffer && request->style.font == XTEXT_FONT_UI);
    assert(request->style.anchor == XTEXT_ANCHOR_BASELINE && request->flags & XTEXT_CLIP);
    XTextMetrics metrics;
    text_measure(value, request->style.size, false, &metrics);
    assert(metrics.advance_x <= request->clip_width);
    assert(metrics.reference_bottom - metrics.reference_top <= request->clip_height);
    assert(request->clip_x >= 0 && request->clip_x + request->clip_width <= (int)sht_img->scrx);
    assert(request->clip_y >= 0 && request->clip_y + request->clip_height <= (int)sht_img->scry);
    drawn.push_back({value, *request});
    return true;
}
struct Node { std::string data; size_t size = 0; int type = 0; };
enum { file_dir = 2, file_block = 4, file_stream = 8, file_pipe = 256, file_socket = 512 };
static std::map<std::string, Node> files;
static std::vector<std::string> opened;
static std::string session_name = "approval-user";
static size_t closed;
static bool short_read;
bool permissions_session_name(char *out, size_t capacity)
{
    snprintf(out, capacity, "%s", session_name.c_str());
    return !session_name.empty();
}
static Node *vfs_open(const char *path)
{
    opened.push_back(path);
    auto found = files.find(path);
    if (found == files.end()) return nullptr;
    found->second.size = found->second.data.size();
    return &found->second;
}
static size_t vfs_read(Node *node, void *buffer, size_t, size_t size)
{
    size_t count = short_read ? size - 1 : size;
    memcpy(buffer, node->data.data(), count);
    return count;
}
static void vfs_close(Node *) { ++closed; }
#include "permissions_gui_production.inc"

static void event(uint8_t buttons, uint8_t down, uint8_t up)
{
    ms_dec.btn = buttons;
    ms_dec.pending_btn_down = down;
    ms_dec.pending_btn_up = up;
    assert(graphics_permissions_mouse());
}

static void click()
{
    event(1, 1, 0);
    event(0, 0, 1);
}

static bool shows(const char *value)
{
    for (const Drawn &item : drawn)
        if (item.text.find(value) != std::string::npos) return true;
    return false;
}

static void locale_and_layout()
{
    PermissionPrompt p = {};
    p.pid = 42; p.ppid = 7; p.tid = 99;
    strcpy(p.name, "测试程序\n\x7f");
    strcpy(p.user, "application-owner");
    strcpy(p.path, "/apps/probe/probe.elf");
    std::string resource = "/users/approval-user/";
    for (int i = 0; i < 14; ++i) resource += "很长的目录";
    resource += "/最终文件.txt";
    strcpy(p.resource, resource.c_str());
    p.current_type = XUT_Visitor; p.target_type = XUT_Custom;
    p.current = XPERM_R | XPERM_W; p.asking = XPERM_CS;
    const std::string path = "/users/approval-user/settings.json";
    const char *descriptions[] = {"列出和读取", "创建和写入", "删除你的相册内容"};
    uint64_t token = 10;
    for (unsigned width : {1280U, 800U, 480U})
    {
        manager.scrx = width;
        manager.scry = width == 480 ? 440 : width == 800 ? 600 : 768;
        for (int language : {XJ380_LANGUAGE_ZH_CN, XJ380_LANGUAGE_EN_US})
        {
            files[path].data = "{\"language\":" + std::to_string(language) + ",\"nested\":{\"language\":0}}";
            for (uint64_t special : {0ULL, 1ULL, 2ULL, 3ULL})
            {
                p.token = ++token; p.special_id = special;
                prompts = {p}; prompt_index = 0; drawn.clear(); opened.clear();
                graphics_permissions_poll();
                assert(opened == std::vector<std::string>{path}); // Session, not requester's owner.
                assert(shows("PID: 42") && shows("PPID: 7") && shows("TID: 99"));
                assert(shows("application-owner") && shows("测试程序??"));
                assert(shows("最终文件.txt") && shows("..."));
                if (language == XJ380_LANGUAGE_EN_US)
                {
                    assert(shows("Permission approval") && shows("Approve") && shows("Deny"));
                    assert(shows(special ? "Special permission" : "CS Modify own settings"));
                    if (special) assert(shows("future launches") && shows("cannot override"));
                    else assert(shows("[N -> Y] REQUESTING") && shows("[Y -> Y]"));
                }
                else
                {
                    assert(shows("权限申请") && shows("批准") && shows("拒绝"));
                    assert(shows("访客") && shows("自定义"));
                    if (special) assert(shows(descriptions[special - 1]) && shows("不能覆盖此决定"));
                    else assert(shows("CS 修改自己的设置") && shows("[N -> Y] 正在申请"));
                }
                size_t reads = opened.size(), paints = drawn.size();
                graphics_permissions_poll();
                assert(opened.size() == reads && drawn.size() == paints); // No per-frame VFS/painting.
            }
        }
    }
    // Missing, malformed, excessive, wrong-type and short-read settings safely
    // use Chinese; an escaped top-level key still uses the real JSON parser.
    for (const std::string &json : {std::string(), std::string("{"), std::string("[]"),
         std::string("{\"language\":\"1\"}"), std::string("{\"language\":1e99}"),
         std::string("{\"language\":99}"), std::string(65536, ' '),
         std::string(30, '[') + std::string(30, ']'), std::string("{}\0bad", 6)})
    {
        files[path].data = json;
        assert(read_language() == XJ380_LANGUAGE_ZH_CN);
    }
    files[path].data = "{\"lang\\u0075age\":1}";
    assert(read_language() == XJ380_LANGUAGE_EN_US);
    short_read = true;
    assert(read_language() == XJ380_LANGUAGE_ZH_CN);
    short_read = false;
    files.clear();
    assert(read_language() == XJ380_LANGUAGE_ZH_CN);
    opened.clear(); session_name = "../unsafe";
    assert(read_language() == XJ380_LANGUAGE_ZH_CN && opened.empty());
    session_name.clear();
    assert(read_language() == XJ380_LANGUAGE_ZH_CN && opened.empty());
    session_name = "approval-user";
    manager.scrx = 1280; manager.scry = 768;
    prompts.clear(); prompt_index = 0;
    graphics_permissions_poll();
    assert(closed);
}

int main()
{
    graphics_permissions_initialize();
    assert(backend);
    locale_and_layout();
    for (uint64_t token = 1; token <= 5; ++token)
    {
        PermissionPrompt p = {};
        p.token = token;
        p.asking = XPERM_CS;
        p.target_type = XUT_Custom;
        prompts.push_back(p);
    }
    graphics_permissions_poll();
    mouse_x = panel_x + 100;
    mouse_y = button_y + 10;
    const unsigned modal_refreshes = full_refreshes;
    for (unsigned i = 0; i < 200; ++i)
    {
        const int old_x = mouse_sheet.bx, old_y = mouse_sheet.by;
        ++mouse_x;
        event(0, 0, 0);
        assert(damage.size() == 2 && answers.empty() && full_refreshes == modal_refreshes);
        assert(damage[0].x1 == old_x && damage[0].y1 == old_y &&
               damage[1].x1 == mouse_x && damage[1].y1 == mouse_y);
        for (const auto &rect : damage)
            assert(rect.x2 - rect.x1 == mouse_sheet.width && rect.y2 - rect.y1 == mouse_sheet.height);
        damage.clear();
    }
    separate_cursor = true;
    for (unsigned i = 0; i < 200; ++i)
    {
        ++mouse_x; event(0, 0, 0);
        assert(mouse_sheet.bx == mouse_x && damage.empty() && answers.empty());
    }
    mouse_x -= 200; event(0, 0, 0);
    assert(damage.empty());
    separate_cursor = false;
    event(0, 0, 0); // Stationary/button-only reports do not invalidate modal pixels.
    assert(damage.empty() && full_refreshes == modal_refreshes);
    click();
    assert(damage.empty() && full_refreshes == modal_refreshes);
    graphics_permissions_poll();
    assert(full_refreshes == modal_refreshes + 1); // A new prompt still redraws its overlay.
    click(); // A fresh click without moving must approve the next permission.
    assert((answers == std::vector<uint64_t>{1, 2}));

    ms_dec.btn = 1; // A press held across a new dialog may not approve it.
    graphics_permissions_poll();
    event(0, 0, 1);
    assert(answers.size() == 2);
    click();
    assert(answers.back() == 3);

    ms_dec.btn = 0;
    ms_dec.pending_btn_down = ms_dec.pending_btn_up = 1;
    graphics_permissions_poll();
    event(0, 1, 1); // A complete queued click from the preceding view is discarded.
    assert(answers.size() == 3);
    click();
    assert(answers.back() == 4);

    graphics_permissions_poll();
    event(1, 1, 0);
    mouse_x = panel_x + panel_w - 40; // Press and release in different buttons.
    event(0, 0, 1);
    assert(answers.size() == 4);
    mouse_x = panel_x + 100;
    mouse_y = button_y + button_height - 2; // The enlarged button's lower area must remain clickable.
    click();
    graphics_permissions_poll();
    assert(answers.size() == 5 && !graphics_permissions_active());
    assert(!graphics_permissions_mouse());
    free(permission_ct_sheet_img->buffer);
    delete permission_ct_sheet_img;
    puts("fresh clicks, held presses, stale input and modal isolation passed");
}
