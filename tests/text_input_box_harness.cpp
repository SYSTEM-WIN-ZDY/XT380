#include <cassert>
#include <cstdio>
#include <random>
#include <string>
#include <vector>
#include "../graphics/components/text_input_box.cpp"

static SHEET_INFO sheet_info;
SHEET_INFO       *sht_img = &sheet_info;
static SHEET      sheet = {100, 200}, other_sheet = {300, 400};
static std::string rendered;
static int         caret_x, caret_top, caret_bottom, refreshes;
static int         selected_top, selected_bottom;
static XTextRequest rendered_request;
static std::string clipboard_text;
static bool        fail_copy;

XClipResult clipboard_set_text(const char *text, uint64_t bytes)
{
    if (fail_copy) return -ENOMEM;
    clipboard_text.assign(text, bytes);
    return 1;
}

uint32_t getBX(SHEET_INFO *, SHEET *target)
{
    return target->bx;
}

uint32_t getBY(SHEET_INFO *, SHEET *target)
{
    return target->by;
}

SHEET *found_sheet_byid(SHEET_INFO *, SHEET *target)
{
    return target;
}

void draw_rect(SHEET_INFO *, SHEET *, int, int top, int, int bottom, const SHEET_BUFFER &color)
{
    if (color == SKY_BLUE) { selected_top = top; selected_bottom = bottom; }
    else rendered.clear();
}

void draw_line(SHEET_INFO *, SHEET *, int x1, int y1, int x2, int y2, const SHEET_BUFFER &color)
{
    if (active_text_input_box && color == WIN_BLUE && x1 == x2 && y1 > active_text_input_box->y1 &&
        y2 < active_text_input_box->y2)
    {
        caret_x = x1;
        caret_top = y1;
        caret_bottom = y2;
    }
}

void refresh_part_sheet(SHEET_INFO *, int, int, int, int)
{
    ++refreshes;
}

uint64_t calc_ttf_length(char *text, int)
{
    uint64_t width = 0;
    for (size_t position = 0, length = strlen(text); position < length;)
    {
        size_t count = ime_utf8_scalar_bytes(text + position, length - position);
        assert(count);
        width += count == 4 ? 14 : count > 1 ? 12 : text[position] == 'W' ? 9 : text[position] == 'i' ? 3 : 6;
        if (position && text[position - 1] == 'A' && text[position] == 'V') width -= 2;
        position += count;
    }
    return width;
}

int text_prefix_advance(const char *text, size_t bytes, int, bool)
{
    std::string prefix(text, bytes);
    int width = (int)calc_ttf_length(&prefix[0], 10);
    if (bytes && text[bytes - 1] == 'A' && text[bytes] == 'V') width -= 2;
    return width;
}

bool text_measure(const char *text, int size, bool mono, XTextMetrics *metrics)
{
    assert(size == 10 && !mono);
    *metrics = {};
    metrics->advance_x = text ? (int)calc_ttf_length(const_cast<char *>(text), size) : 0;
    metrics->ascent = 16;
    metrics->descent = 4;
    metrics->reference_top = -13;
    metrics->reference_bottom = 3;
    metrics->line_height = 23;
    return true;
}

bool ttf_text_draw(SHEET *, const XTextRequest *request, const char *text, XTextMetrics *)
{
    rendered = text;
    rendered_request = *request;
    assert(request->style.anchor == XTEXT_ANCHOR_BASELINE && request->flags == XTEXT_CLIP);
    return true;
}

static bool key(uint64_t value)
{
    return process_text_input_box_key_event(&sheet, MSG_KEYDOWN, value);
}

static bool type(const char *text)
{
    return process_text_input_box_key_event(&sheet, MSG_CHAR, ime_utf8_pack(text, strlen(text)));
}

static void expect(const std::string &text, size_t cursor)
{
    text_input_box_regt_p box = active_text_input_box;
    assert(box && box->length == text.size() && box->cursor == cursor);
    char buffer[TEXT_INPUT_BOX_MAX + 1];
    assert(get_text_input_box_text(box->id, buffer, sizeof(buffer)) && text == buffer);
    assert(ime_utf8_valid(buffer, sizeof(buffer)));
    assert(cursor == text.size() || ((unsigned char)text[cursor] & 0xc0) != 0x80);
    assert(box->view_start <= cursor && cursor <= box->length);
    assert(ime_utf8_valid(rendered.c_str(), rendered.size() + 1));
    assert(text.compare(box->view_start, rendered.size(), rendered) == 0);
    assert(box->view_start + rendered.size() >= cursor);
    assert(calc_ttf_length(const_cast<char *>(rendered.c_str()), 10) <= (uint64_t)(box->x2 - box->x1 - 11));
    if (calc_ttf_length(const_cast<char *>(text.c_str()), 10) <= (uint64_t)(box->x2 - box->x1 - 11))
        assert(box->view_start == 0 && rendered == text);
    assert(caret_x == box->x1 + 6 + text_prefix_advance(rendered.c_str(), cursor - box->view_start, 10));
    assert(caret_x >= box->x1 + 6 && caret_x <= box->x2 - 5);
    XTextMetrics metrics = {};
    text_measure(nullptr, 10, false, &metrics);
    int baseline = text_baseline_in_rect(metrics, box->y1 + 2, box->y2 - box->y1 - 3);
    if (!rendered.empty())
    {
        assert(rendered_request.x == box->x1 + 6 && rendered_request.y == baseline);
        assert(rendered_request.clip_x == box->x1 + 6 && rendered_request.clip_width == box->x2 - box->x1 - 11);
    }
    assert(caret_top == box->y1 + 2 && caret_bottom == baseline + 3);
    if (box->anchor != box->cursor)
        assert(selected_top == caret_top && selected_bottom == caret_bottom);
    int x = -1, y = -1;
    assert(text_input_box_ime_context(&sheet, &x, &y) == box->id && x == caret_x && y == box->y2 + 4);
    assert(text_input_box_ime_context(&other_sheet, &x, &y) == 0);
}

static void editing()
{
    assert(!key(KEY_LEFT));
    uint64_t id = register_text_input_box_components(&sheet, 20, 30, 180, "a中😀z");
    assert(id);
    expect("a中😀z", 9);
    int before = refreshes;
    assert(key(KEY_LEFT) && refreshes == before + 1);
    expect("a中😀z", 8);
    assert(type("é"));
    expect("a中😀éz", 10);
    assert(key(KEY_LEFT) && key(KEY_BACKSPACE));
    expect("a中éz", 4);
    assert(key(KEY_LEFT) && key(KEY_DELETE));
    expect("aéz", 1);
    assert(type("😀"));
    expect("a😀éz", 5);
    assert(key(KEY_HOME) && !key(KEY_BACKSPACE) && !key(KEY_LEFT));
    assert(type("W"));
    expect("Wa😀éz", 1);
    assert(key(KEY_END) && !key(KEY_DELETE) && !key(KEY_RIGHT));
    assert(!process_text_input_box_key_event(&sheet, MSG_KEYUP, KEY_LEFT));
    assert(!process_text_input_box_key_event(&other_sheet, MSG_KEYDOWN, KEY_LEFT));
    assert(!type("\n") && !type("\b") && !type("\xc0\xaf"));
    expect("Wa😀éz", 9);
    assert(key('\b'));
    expect("Wa😀é", 8);

    uint64_t second = register_text_input_box_components(&sheet, 20, 80, 180, "second");
    assert(key(KEY_LEFT));
    process_text_input_box_click_event(&sheet, 21, 31);
    expect("Wa😀é", 8);
    process_text_input_box_click_event(&sheet, 21, 81);
    expect("second", 5);
    process_text_input_box_click_event(&sheet, 0, 0);
    assert(!key(KEY_LEFT) && !type("x"));
    process_text_input_box_click_event(&sheet, 21, 81);
    expect("second", 5);
    assert(unregister_text_input_box_component(second) && !key(KEY_LEFT));
    assert(unregister_text_input_box_component(id));
    assert(!get_text_input_box_text(id, nullptr, 0));
}

static void limits()
{
    register_text_input_box_components(&sheet, 20, 30, 1, nullptr);
    assert(active_text_input_box->x2 - active_text_input_box->x1 == TEXT_INPUT_BOX_MIN_WIDTH);
    expect("", 0);
    assert(!key(KEY_LEFT) && !key(KEY_RIGHT) && !key(KEY_HOME) && !key(KEY_END));
    assert(!key(KEY_BACKSPACE) && !key(KEY_DELETE));
    unregister_text_input_box_components(&sheet);

    std::string full(TEXT_INPUT_BOX_MAX, 'x');
    register_text_input_box_components(&sheet, 20, 30, 32, full.c_str());
    expect(full, full.size());
    assert(!type("a") && key(KEY_HOME) && !type("中"));
    assert(key(KEY_DELETE) && !type("é") && key(KEY_DELETE) && type("é"));
    expect("é" + std::string(TEXT_INPUT_BOX_MAX - 2, 'x'), 2);
    unregister_text_input_box_components(&sheet);

    std::string partial = std::string(TEXT_INPUT_BOX_MAX - 1, 'x') + "😀";
    register_text_input_box_components(&sheet, 20, 30, 32, partial.c_str());
    expect(partial.substr(0, TEXT_INPUT_BOX_MAX - 1), TEXT_INPUT_BOX_MAX - 1);
    unregister_text_input_box_components(&sheet);
    std::string exact = std::string(TEXT_INPUT_BOX_MAX - 4, 'x') + "😀";
    register_text_input_box_components(&sheet, 20, 30, 32, exact.c_str());
    expect(exact, TEXT_INPUT_BOX_MAX);
    assert(key(KEY_BACKSPACE));
    expect(exact.substr(0, TEXT_INPUT_BOX_MAX - 4), TEXT_INPUT_BOX_MAX - 4);
    unregister_text_input_box_components(&sheet);
}

static void mixed_navigation()
{
    std::vector<std::string> characters = {"W", "i", "中", "😀", "é", "文", "a"};
    std::string text;
    for (const auto &character : characters) text += character;
    register_text_input_box_components(&sheet, 20, 30, 32, text.c_str());
    size_t cursor = characters.size();
    for (; cursor > 0; --cursor)
    {
        size_t bytes = 0;
        for (size_t i = 0; i < cursor; ++i) bytes += characters[i].size();
        expect(text, bytes);
        assert(key(KEY_LEFT));
    }
    expect(text, 0);

    // Compare edits with a character-based model, independently of byte offsets.
    std::mt19937 random(380);
    const char *insertions[] = {"a", "W", "é", "中", "😀"};
    for (int step = 0; step < 2000; ++step)
    {
        unsigned operation = random() % 7;
        if (operation == 0)
        {
            key(KEY_LEFT);
            if (cursor) --cursor;
        }
        else if (operation == 1)
        {
            key(KEY_RIGHT);
            if (cursor < characters.size()) ++cursor;
        }
        else if (operation == 2)
        {
            key(KEY_BACKSPACE);
            if (cursor) characters.erase(characters.begin() + --cursor);
        }
        else if (operation == 3)
        {
            key(KEY_DELETE);
            if (cursor < characters.size()) characters.erase(characters.begin() + cursor);
        }
        else if (operation == 4 || operation == 5)
        {
            key(operation == 4 ? KEY_HOME : KEY_END);
            cursor = operation == 4 ? 0 : characters.size();
        }
        else
        {
            std::string character = insertions[random() % 5];
            if (text.size() + character.size() <= TEXT_INPUT_BOX_MAX)
            {
                assert(type(character.c_str()));
                characters.insert(characters.begin() + cursor++, character);
            }
        }
        text.clear();
        size_t bytes = 0;
        for (size_t i = 0; i < characters.size(); ++i)
        {
            text += characters[i];
            if (i < cursor) bytes += characters[i].size();
        }
        expect(text, bytes);
    }
    unregister_text_input_box_components(&sheet);
    assert(!first_text_input_box && !active_text_input_box);
}

int main()
{
    editing();
    register_text_input_box_components(&sheet, 20, 30, 180, "AV");
    assert(key(KEY_LEFT));
    expect("AV", 1);
    assert(caret_x == 30 && character_at_x(active_text_input_box, 29) == 1);
    assert(character_at_x(active_text_input_box, 27) == 0);
    unregister_text_input_box_components(&sheet);
    limits();
    mixed_navigation();
    uint64_t id = register_text_input_box_components(&sheet, 20, 30, 180, "a中😀z");
    assert(process_text_input_box_key_event(&sheet, MSG_KEYDOWN, KEY_LEFT, XIME_MOD_SHIFT));
    assert(process_text_input_box_key_event(&sheet, MSG_KEYDOWN, KEY_LEFT, XIME_MOD_SHIFT));
    assert(text_input_box_edit(&sheet, XCLIP_EDIT_COPY, false) > 0 && clipboard_text == "😀z");
    fail_copy = true;
    assert(text_input_box_edit(&sheet, XCLIP_EDIT_CUT, false) == -ENOMEM);
    expect("a中😀z", 4);
    fail_copy = false;
    assert(text_input_box_edit(&sheet, XCLIP_EDIT_CUT, false) > 0);
    expect("a中", 4);
    assert(text_input_box_paste(&sheet, id, "文\r\n字\t", 9) == 0);
    expect("a中文 字 ", 12);
    assert(text_input_box_edit(&sheet, XCLIP_EDIT_SELECT_ALL, false) == 0);
    std::string too_long(256, 'a');
    assert(text_input_box_paste(&sheet, id, too_long.data(), too_long.size()) == -ENOSPC);
    assert(active_text_input_box->anchor == 0 && active_text_input_box->cursor == 12);
    assert(text_input_box_flags(&sheet, id, XTEXT_READ_ONLY) == 0);
    assert(text_input_box_edit(&sheet, XCLIP_EDIT_CUT, false) == -EROFS);
    assert(text_input_box_paste(&sheet, id, "x", 1) == -EROFS);
    assert(text_input_box_edit(&sheet, XCLIP_EDIT_COPY, true) == -EACCES);
    assert(text_input_box_flags(&sheet, id, 0) == 0);
    XTextSelection invalid = {sizeof(invalid), XCLIP_ABI_VERSION, 2, 3};
    assert(text_input_box_selection(&sheet, id, &invalid, true) == -EINVAL);
    assert(text_input_box_pointer(&sheet, 0, 26, 35));
    assert(text_input_box_pointer(&sheet, 1, 44, 35));
    assert(text_input_box_pointer(&sheet, 2, 44, 35));
    assert(active_text_input_box->anchor == 0 && active_text_input_box->cursor == 4);
    process_text_input_box_click_event(&sheet, 44, 35);
    assert(active_text_input_box->anchor == 0 && active_text_input_box->cursor == 4);
    assert(text_input_box_flags(&sheet, id, XTEXT_PASSWORD) == 0);
    assert(text_input_box_context_flags(&sheet) == XTEXT_PASSWORD);
    assert(!rendered.empty() && rendered.find_first_not_of('*') == std::string::npos);
    assert(text_input_box_edit(&sheet, XCLIP_EDIT_COPY, false) == -EACCES);
    unregister_text_input_box_components(&sheet);
    puts("Text input navigation, UTF-8 editing, focus and viewport tests passed");
}
