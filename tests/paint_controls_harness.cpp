#include <cstdio>
#include <unordered_set>
#include "../graphics/window/paint.cpp"
#include "../graphics/components/button.cpp"
#include "../graphics/components/dropdown.cpp"
#include "../graphics/components/scroll_bar.cpp"
#include "../graphics/components/text_input_box.cpp"
#include "../graphics/window/paint_controls.cpp"

uint64_t graphics_perf_paint_session(uint64_t) { assert(!spin_depth); return 0; }
void graphics_perf_paint_published(uint64_t session, const PaintBatchCompletion *)
{ assert(!spin_depth && !session); }
#undef malloc
#undef calloc
#undef free

unsigned spin_depth;
static Process process{};
static Task task{&process, 0};
static std::mutex lifetime, sheets;
static XWM_INFO manager{};
static SHEET_INFO screen{};
XWM_INFO *xwmii = &manager;
SHEET_INFO *sht_img = &screen;
static std::unordered_set<void *> allocations;
static bool fail_allocation;
static bool require_private_draw;
static unsigned refreshes, messages, decodes;
static uint64_t last_control, last_value;
static SHEET source{};
static WINDOWLS window{};
static constexpr uint64_t window_id = 0xffff800001234000ULL;

tcb_t get_current_task() { return &task; }
void window_lifetime_lock() { assert(!spin_depth); lifetime.lock(); }
void window_lifetime_unlock() { lifetime.unlock(); }
void lock_sheet_manager() { assert(!spin_depth); sheets.lock(); ++spin_depth; }
void unlock_sheet_manager() { --spin_depth; sheets.unlock(); }
void sheet_manager_note_mutation() { assert(spin_depth); }
void *test_allocate(size_t size)
{
    assert(!spin_depth);
    if (fail_allocation) return nullptr;
    void *p = std::malloc(size);
    if (p) assert(allocations.insert(p).second);
    return p;
}
void *test_callocate(size_t n, size_t size)
{
    void *p = test_allocate(n * size);
    if (p) std::memset(p, 0, n * size);
    return p;
}
void test_free(void *p)
{
    assert(!spin_depth);
    if (p) assert(allocations.erase(p) == 1);
    std::free(p);
}
int getBX(SHEET_INFO *, SHEET *s) { return s->bx; }
int getBY(SHEET_INFO *, SHEET *s) { return s->by; }
SHEET *found_sheet_byid(SHEET_INFO *, SHEET *s) { return s; }
WINDOWLS *sht_found_win(XWM_INFO *, SHEET_INFO *, SHEET *s) { return s == &source ? &window : nullptr; }
void refresh_part_sheet(SHEET_INFO *, int,int,int,int) { assert(!spin_depth); ++refreshes; }
void do_message(uint64_t type, uint64_t key, uint64_t value, MsgPrcor, tcb_t)
{ assert(type == MSG_CRL); ++messages; last_control = key; last_value = value; }
SHEET *allocate_sheet(uint32_t width, uint32_t height, uint32_t)
{
    auto *sheet = (SHEET *)test_callocate(1, sizeof(SHEET));
    if (!sheet) return nullptr;
    sheet->buffer = test_callocate(width * height, sizeof(SHEET_BUFFER));
    if (!sheet->buffer) { test_free(sheet); return nullptr; }
    sheet->width = width; sheet->height = height;
    return sheet;
}
void publish_sheet(SHEET_INFO *, SHEET *sheet, uint32_t x, uint32_t y, int16_t, SHEET **out)
{ assert(!spin_depth); sheet->bx = x; sheet->by = y; *out = sheet; }
void delete_sheet(SHEET_INFO *, SHEET *sheet)
{ assert(!spin_depth); test_free(sheet->buffer); test_free(sheet); }
uint64_t calc_ttf_length(char *text, int) { assert(!spin_depth); return std::strlen(text) * 6; }
void draw_rect(SHEET_INFO *, SHEET *s, int x1,int y1,int x2,int y2,const SHEET_BUFFER &color)
{
    assert(!spin_depth);
    assert(!require_private_draw || s != &source);
    for (int y = y1; y <= y2 && y < (int)s->height; ++y)
        for (int x = x1; x <= x2 && x < (int)s->width; ++x)
            if (x >= 0 && y >= 0) ((SHEET_BUFFER *)s->buffer)[y * s->width + x] = color;
}
void draw_line(SHEET_INFO *s, SHEET *target, int x1,int y1,int x2,int y2,const SHEET_BUFFER &color)
{ draw_rect(s,target,x1,y1,x2,y2,color); }
void print_box_ttfl_deferred(SHEET_INFO *, SHEET *, char *text, SHEET_BUFFER, unsigned,unsigned,int,uint32_t *w)
{ assert(!spin_depth); *w = (uint32_t)std::strlen(text) * 6; }
int text_prefix_advance(const char *, size_t bytes, int, bool)
{ assert(!spin_depth); return (int)bytes * 6; }
bool text_measure(const char *text, int, bool, XTextMetrics *metrics)
{
    assert(!spin_depth);
    *metrics = {};
    metrics->advance_x = text ? (int)std::strlen(text) * 6 : 0;
    metrics->ascent = 16;
    metrics->descent = 4;
    metrics->reference_top = -13;
    metrics->reference_bottom = 3;
    metrics->line_height = 23;
    return true;
}
bool ttf_text_draw(SHEET *target, const XTextRequest *request, const char *, XTextMetrics *)
{
    assert(!spin_depth && (!require_private_draw || target != &source));
    assert(request->style.anchor == XTEXT_ANCHOR_BASELINE);
    return true;
}
bool text_draw_centered(SHEET *target, const char *text, SHEET_BUFFER color,
                        int x, int y, int width, int height, int size, bool mono)
{ return text_draw_in_rect(target, text, color, x, y, width, height, size, mono, true); }
bool LoadPicture(SHEET_BUFFER *p, int w,int h,char *)
{ assert(!spin_depth); ++decodes; std::memset(p, 220, w * h * sizeof(*p)); return true; }
void LoadPictureOgM(SHEET_BUFFER **p, char *)
{ *p = (SHEET_BUFFER *)test_allocate(52 * 24 * sizeof(SHEET_BUFFER)); LoadPicture(*p,52,24,nullptr); }
void resize_theme_width(SHEET_BUFFER *p, SHEET_BUFFER *,uint32_t w,uint32_t,uint32_t h)
{ assert(!spin_depth); std::memset(p,220,w*h*sizeof(*p)); }
void copy_buffer_blend_by_id(SHEET_INFO *s, SHEET *target, SHEET_BUFFER *p,int x,int y,int w,int h)
{ draw_rect(s,target,x,y,x+w-1,y+h-1,p[0]); }
XClipResult clipboard_set_text(const char *, uint64_t) { return 0; }

static uint64_t begin()
{
    int64_t token = window_paint_control(XPAINT_BEGIN, window_id, 320, 240);
    assert(token > 0);
    return (uint64_t)token;
}
static int64_t attach(uint64_t token, XPaintControl *items, unsigned count)
{
    XPaintControls request{sizeof(XPaintControls), XPAINT_CONTROLS_VERSION, count, 0, (uint64_t)items};
    return window_paint_control(XPAINT_CONTROLS, window_id, token, (uint64_t)&request);
}
static int64_t finish(uint64_t token, bool commit = true)
{ return window_paint_control(commit ? XPAINT_COMMIT : XPAINT_CANCEL, window_id, token, 0); }
static unsigned buttons() { unsigned n=0; for (auto *p=first_button;p;p=p->next) ++n; return n; }
static unsigned bars() { unsigned n=0; for (auto *p=first_scroll_bar;p;p=p->next) ++n; return n; }
static unsigned inputs() { unsigned n=0; for (auto *p=first_text_input_box;p;p=p->next) ++n; return n; }
static void dirty(uint64_t token)
{
    auto *handle = window_paint_resolve(token);
    assert(handle && window_paint_refresh(handle,12,27,332,267));
}

int main()
{
    screen.scrx = 640; screen.scry = 480;
    source.width=344; source.height=287; source.buffer_generation=1;
    source.buffer=test_callocate(source.width*source.height,sizeof(SHEET_BUFFER));
    window.width=320; window.height=240; window.w_sheet=&source; window.w_task=&task;
    window.ime_user_handle=window_id; manager.start=&window; screen.start=&source;
    XPaintControl items[4] = {};
    items[0].key=10; items[0].type=XPAINT_BUTTON; items[0].x=10; items[0].y=10; std::strcpy(items[0].text,"Apply");
    items[1].key=11; items[1].type=XPAINT_SWITCH; items[1].x=200; items[1].y=10;
    items[2].key=12; items[2].type=XPAINT_TEXT_INPUT; items[2].x=10; items[2].y=60; items[2].width=220;
    items[2].flags=XPAINT_CONTROL_FOCUS; std::strcpy(items[2].text,"first");
    items[3].key=13; items[3].type=XPAINT_SCROLLBAR; items[3].x=290; items[3].y=10;
    items[3].height=180; items[3].value=60; items[3].extent=0;
    uint64_t token=begin(); dirty(token);
    assert(attach(token,items,4)==0);
    assert(buttons()==0 && bars()==0 && inputs()==0 && refreshes==0);
    for (unsigned i=0;i<source.width*source.height;++i) assert(((SHEET_BUFFER *)source.buffer)[i].r==0);
    assert(finish(token)==0 && refreshes==1);
    require_private_draw=true;
    uint64_t id=items[2].native_id;
    assert(id && active_text_input_box && active_text_input_box->id==id);
    assert(buttons()==2 && bars()==1 && inputs()==1);
    for (unsigned i=0;i<20;++i)
    {
        token=begin(); dirty(token); assert(attach(token,items,4)==0 && items[2].native_id==id);
        assert(finish(token)==0 && buttons()==2 && bars()==1 && inputs()==1);
    }
    assert(decodes==2); // No per-frame button/switch decoding.
    messages=0; process_scroll_bar_click_event(&source,310,60); assert(messages==1);
    token=begin(); dirty(token); assert(attach(token,items,4)==0);
    process_click_event(&source,230,45);
    assert(finish(token)==-EAGAIN);
    items[1].value=1;
    // Native text edits invalidate an already prepared frame, preserving the new edit.
    token=begin(); dirty(token); assert(attach(token,items,4)==0);
    assert(process_text_input_box_key_event(&source,MSG_CHAR,'X'));
    assert(finish(token)==-EAGAIN && active_text_input_box->id==id);
    assert(std::strcmp(active_text_input_box->text,"firstX")==0);
    assert(process_text_input_box_key_event(&source,MSG_KEYDOWN,KEY_LEFT));
    size_t cursor=active_text_input_box->cursor;
    items[2].y=90; items[2].flags=0;
    token=begin(); dirty(token); assert(attach(token,items,4)==0); assert(finish(token)==0);
    assert(active_text_input_box->id==id && active_text_input_box->cursor==cursor);
    assert(std::strcmp(active_text_input_box->text,"firstX")==0 && active_text_input_box->y1==117);
    // Updating a setting explicitly replaces text without changing its native ID.
    items[2].flags=XPAINT_CONTROL_RESET_TEXT; std::strcpy(items[2].text,"new");
    token=begin(); dirty(token); assert(attach(token,items,4)==0); assert(finish(token)==0);
    assert(active_text_input_box->id==id && std::strcmp(active_text_input_box->text,"new")==0);
    items[2].flags=0;
    unsigned previous_refreshes=refreshes;
    token=begin(); assert(attach(token,items,4)==0); assert(finish(token)==0);
    assert(refreshes==previous_refreshes+1); // Controls alone also produce damage.
    token=begin(); assert(attach(token,items,4)==0); assert(finish(token,false)==0);
    assert(buttons()==2 && bars()==1 && inputs()==1);
    // Drag capture follows the committed instance instead of retaining a freed node.
    process_scroll_bar_mouse_down_event(&source,310,60);
    assert(active_scroll_bar);
    token=begin(); dirty(token); assert(attach(token,items,4)==0); assert(finish(token)==0);
    assert(active_scroll_bar==first_scroll_bar); process_scroll_bar_drag_event(310,70);
    process_scroll_bar_mouse_up_event();
    token=begin();
    auto duplicate=items[1].key; items[1].key=items[0].key;
    assert(attach(token,items,4)==-EINVAL); items[1].key=duplicate;
    assert(finish(token,false)==0);
    token=begin(); fail_allocation=true; assert(attach(token,items,4)==-ENOMEM); fail_allocation=false;
    assert(finish(token,false)==0 && buttons()==2 && bars()==1);
    token=begin(); ++source.buffer_generation; assert(attach(token,items,4)==-EAGAIN);
    assert(finish(token,false)==0);
    token=begin(); dirty(token); assert(attach(token,nullptr,0)==0); assert(finish(token)==0);
    assert(!first_button && !first_scroll_bar && !first_text_input_box && !active_text_input_box);

    XPaintControl dropdown{};
    dropdown.key = 80; dropdown.type = XPAINT_DROPDOWN;
    dropdown.x = 10; dropdown.y = 50; dropdown.width = 180;
    dropdown.extent = 3; dropdown.value = 0;
    std::strcpy(dropdown.text, "Chinese\nEnglish\nJapanese");
    token = begin(); assert(attach(token, &dropdown, 1) == 0);
    assert(!first_dropdown); assert(finish(token) == 0 && first_dropdown);
    messages = 0;
    assert(!dropdown_intercepts_input());
    assert(process_dropdown_click_event(&source, 30, 80) && dropdown_popup);
    assert(dropdown_intercepts_input());
    assert(dropdown_popup->bx >= 0 && dropdown_popup->by >= 0);
    // A normal repaint preserves the open popup and transfers its live node.
    auto *popup = dropdown_popup;
    token = begin(); assert(attach(token, &dropdown, 1) == 0); assert(finish(token) == 0);
    assert(dropdown_popup == popup && active_dropdown == first_dropdown);
    assert(dropdown_pointer(630, 470, 1, 0, 1));
    assert(dropdown_intercepts_input());
    assert(dropdown_pointer(630, 470, 0, 1, 0));
    assert(!dropdown_intercepts_input());
    assert(!dropdown_popup && last_control == 80 && last_value == 0 && messages == 1);
    assert(!dropdown_pointer(630, 470, 0, 0, 0)); // Outside click has no later release leak.
    assert(process_dropdown_click_event(&source, 30, 80) && dropdown_popup);
    token = begin(); assert(attach(token, &dropdown, 1) == 0);
    int px = dropdown_popup->bx + 30, py = dropdown_popup->by + 2 + DROPDOWN_ROW;
    assert(dropdown_pointer(px, py, 1, 0, 1));
    assert(dropdown_pointer(px, py, 0, 1, 0));
    assert(!dropdown_popup && first_dropdown->selected == 1 && last_value == 1);
    assert(finish(token) == -EAGAIN); // A prepared old selection cannot overwrite the native update.
    dropdown.value = 1;
    token = begin(); assert(attach(token, &dropdown, 1) == 0); assert(finish(token) == 0);
    assert(process_dropdown_click_event(&source, 30, 80));
    assert(dropdown_key(MSG_KEYDOWN, KEY_END));
    assert(dropdown_key(MSG_KEYUP, KEY_END));
    assert(dropdown_key(MSG_KEYDOWN, KEY_ENTER));
    assert(dropdown_key(MSG_KEYUP, KEY_ENTER));
    assert(!dropdown_popup && last_value == 2 && first_dropdown->selected == 2);
    dropdown.value = 2;
    token = begin(); assert(attach(token, &dropdown, 1) == 0); assert(finish(token) == 0);
    assert(process_dropdown_click_event(&source, 30, 80));
    assert(dropdown_key(MSG_KEYDOWN, KEY_ESC));
    assert(dropdown_key(MSG_KEYDOWN, KEY_ESC)); // A held dismissal key cannot repeat into the parent.
    assert(dropdown_key(MSG_KEYUP, KEY_ESC));
    assert(!dropdown_popup && last_value == 2);
    assert(process_dropdown_click_event(&source, 30, 80));
    assert(dropdown_key(MSG_KEYDOWN, KEY_HOME));
    assert(dropdown_key(MSG_KEYUP, KEY_HOME));
    assert(dropdown_key(MSG_KEYDOWN, '\n'));
    assert(dropdown_key(MSG_KEYUP, '\n'));
    assert(!dropdown_popup && last_value == 0 && first_dropdown->selected == 0);
    dropdown.value = 0;
    token = begin(); assert(attach(token, &dropdown, 1) == 0); assert(finish(token) == 0);
    assert(process_dropdown_click_event(&source, 30, 80));
    assert(dropdown_key(MSG_KEYDOWN, '\t'));
    assert(dropdown_key(MSG_KEYUP, '\t'));
    assert(!dropdown_popup && last_value == 0);
    assert(process_dropdown_click_event(&source, 30, 80));
    SHEET other_window{};
    dropdown_check_focus(&other_window);
    assert(!dropdown_popup && !dropdown_intercepts_input() && last_value == 0);
    // Invalid counts, unterminated payloads and blank labels fail atomically.
    for (const char *invalid : {"Chinese\n", "Chinese\n\nJapanese", "Chinese"})
    {
        std::strcpy(dropdown.text, invalid);
        token = begin(); assert(attach(token, &dropdown, 1) == -EINVAL); assert(finish(token, false) == 0);
    }
    std::memset(dropdown.text, 'x', sizeof(dropdown.text));
    token = begin(); assert(attach(token, &dropdown, 1) == -EINVAL); assert(finish(token, false) == 0);
    std::strcpy(dropdown.text, "Chinese\nEnglish\nJapanese");
    assert(process_dropdown_click_event(&source, 30, 80));
    token = begin(); assert(attach(token, nullptr, 0) == 0); assert(finish(token) == 0);
    assert(!first_dropdown && !dropdown_popup && !active_dropdown);
    dropdown.extent = 10; dropdown.value = 9;
    std::strcpy(dropdown.text, "0\n1\n2\n3\n4\n5\n6\n7\n8\n9");
    token = begin(); assert(attach(token, &dropdown, 1) == 0); assert(finish(token) == 0);
    fail_allocation = true;
    assert(process_dropdown_click_event(&source, 30, 80));
    assert(!dropdown_popup && !active_dropdown && last_value == 9);
    fail_allocation = false;
    source.bx = 560; source.by = 200; screen.scry = 120;
    assert(process_dropdown_click_event(&source, 30, 80));
    assert(dropdown_popup && popup_rows < 10 && popup_first > 0);
    assert(dropdown_popup->bx + dropdown_popup->width <= screen.scrx);
    assert(dropdown_popup->by + dropdown_popup->height <= screen.scry);
    assert(dropdown_scroll(0x7fffffff) && popup_first == 0);
    assert(dropdown_scroll(-0x7fffffff) && popup_first == 10 - popup_rows);
    window_paint_forget_window(&window);
    assert(!dropdown_popup && !active_dropdown && !first_dropdown);
    assert(!dropdown_intercepts_input());
    source.bx = source.by = 0; screen.scry = 480;

    token=begin(); dirty(token); assert(attach(token,items,4)==0);
    {
        WindowPaintCall call(XAPI_DRAW_TEXT,token);
        assert(call.valid);
        window_paint_process_exit(&process);
        assert(finish(token)==-EBADF);
        // The in-flight call pins both the unpublished pixels and control list.
        assert(call.state);
    }
    test_free(source.buffer);
    for (auto *p:paint_button_themes) test_free(p);
    assert(allocations.empty());
    std::puts("native_controls=atomic duplicate_ids=rejected focus=preserved edit_race=retried decode_cache=passed cleanup=passed");
}
