#include <cassert>
#include <cstdlib>
#include <stdlib.h>
#include <string>
#include <vector>

static int   allocation_budget = -1;
static void *screen_malloc(size_t bytes)
{
    if (allocation_budget == 0) return nullptr;
    if (allocation_budget > 0) --allocation_budget;
    return std::malloc(bytes);
}

static void *screen_calloc(size_t count, size_t bytes)
{
    if (allocation_budget == 0) return nullptr;
    if (allocation_budget > 0) --allocation_budget;
    return std::calloc(count, bytes);
}

#define malloc screen_malloc
#define calloc screen_calloc
#include "terminal_screen.h"
#undef malloc
#undef calloc

#include "shell_main.cpp"
#include "shell_tam.cpp"
#include "shell_ui.cpp"

static int                 actual_width, actual_height, submitted;
static std::vector<UINT32> pixels;
static std::string         sent_input;
static bool                child_reading;
bool                       editor_running = false;

void xapi_DrawRect(HDLE, UINT32 x, UINT32 y, UINT32 right, UINT32 bottom, UINT32 color, bool)
{
    assert(x <= right && y <= bottom);
    // A window can shrink before its queued resize event is consumed. The
    // real graphics ABI clips outstanding drawing to the current client area.
    for (unsigned row = y; row <= bottom && row < (unsigned)actual_height; ++row)
        for (unsigned column = x; column <= right && column < (unsigned)actual_width; ++column)
            pixels[row * actual_width + column] = color;
}

INT64 xapi_DrawTextEx(HDLE window, INT32 x, INT32 baseline, const char *, const XTextStyle *, UINT32 color,
                      const XTextRect *clip)
{
    assert(clip && clip->width > 0 && clip->height > 0);
    assert(x == clip->x && baseline == clip->y + xtext_mono_cell().baseline);
    assert(clip->x >= 0 && clip->x + clip->width <= terminal_width);
    assert(clip->y >= 0 && clip->y + clip->height <= terminal_height);
    xapi_DrawRect(window, clip->x, clip->y, clip->x + clip->width - 1, clip->y + clip->height - 1, color, true);
    return 0;
}

INT64 xapi_GetTextMetrics(const XTextStyle *, const char *text, XTextMetrics *out)
{
    *out             = {};
    out->ch_width    = 9;
    out->line_height = 24;
    out->ascent      = 18;
    out->descent     = 6;
    if (text)
        for (size_t offset = 0; text[offset];)
        {
            size_t length = ime_utf8_scalar_bytes(text + offset, strlen(text + offset));
            assert(length);
            out->advance_x += length >= 3 ? 18 : 9;
            offset         += length;
        }
    return 0;
}

void xapi_ReadBuffer(HDLE, UINT32 x, UINT32 y, UINT32 width, UINT32 height, XCOLOR *out)
{
    assert((size_t)width * height <= terminal_pixel_capacity);
    for (unsigned row = 0; row < height; ++row)
        for (unsigned column = 0; column < width; ++column)
        {
            UINT32 color              = x + column < (unsigned)actual_width && y + row < (unsigned)actual_height
                                            ? pixels[(y + row) * actual_width + x + column]
                                            : BACKGROUND_COLOR;
            out[row * width + column] = {(uint8_t)(color >> 24), (uint8_t)(color >> 16), (uint8_t)(color >> 8)};
        }
}

void xapi_WriteBuffer(HDLE window, UINT32 x, UINT32 y, UINT32 width, UINT32 height, XCOLOR *in)
{
    assert((size_t)width * height <= terminal_pixel_capacity);
    for (unsigned row = 0; row < height; ++row)
        for (unsigned column = 0; column < width; ++column)
        {
            XCOLOR color = in[row * width + column];
            UINT32 value = (UINT32)color.Red << 24 | (UINT32)color.Green << 16 | (UINT32)color.Blue << 8 | 255;
            xapi_DrawRect(window, x + column, y + row, x + column, y + row, value, true);
        }
}

void xapi_CreateWindow(HDLE *window, XWINDOW *)
{
    *window = 1;
}
void xapi_SetWindowTitle(HDLE, char *) {}
void xapi_SetIcon(HDLE, const char *) {}
void SetMsgPrcor(HDLE, MsgPrcor) {}
void xapi_RefreshWindow(HDLE) {}
void xapi_Sleep(UINT64) {}
void xapi_GetCurrentUser(UserInfo *user)
{
    user->user_type = 0;
}
void xapi_ImeSetContext(const XImeContext *context)
{
    assert(context->caret_x >= 0 && context->caret_x < terminal_width);
}
void xapi_GetWindowSize(HDLE, UINT64 *width, UINT64 *height)
{
    *width  = actual_width;
    *height = actual_height;
}
void check_command()
{
    ++submitted;
    newline();
    p_inbuf      = 0;
    input_buf[0] = 0;
}
void mark_terminal() {}
void read_xttp_buffer(char *) {}
void terminal_app_mark_finish_output() {}
bool check_read_xttp_buffer()
{
    return child_reading;
}
void write_xttp_buffer(char *text)
{
    sent_input = text;
}

static void resize_pixels(int width, int height)
{
    actual_width  = width;
    actual_height = height;
    pixels.assign((size_t)width * height, BACKGROUND_COLOR);
}

static void resize_grid(int columns, int rows)
{
    resize_pixels(16 + columns * 9, 8 + rows * 24);
    assert(terminal_resize(actual_width, actual_height));
    assert(TERM_COLS == columns && TERM_ROWS == rows);
}

static void output(const char *text)
{
    ptt_console_sp((char *)text);
}

static std::string row_text(int row)
{
    std::string text;
    for (int column = 0; column < terminal_screen.lines[row].used; ++column)
        if (terminal_screen.at(row, column).width) text += terminal_screen.at(row, column).text;
    return text;
}

static void reset()
{
    hide_terminal_cursor(false);
    terminal_reset();
    p_inbuf = p_chbuffer = p_input_buffer = 0;
    input_buf[0] = char_buffer[0] = app_input_buffer[0] = 0;
    shell_prompt_pending = server_mode = input_is_enter = child_reading = false;
}

static void type(const char *text)
{
    while (*text)
    {
        size_t bytes = ime_utf8_scalar_bytes(text, strlen(text));
        shell_MessagePrcor(MSG_CHAR, 0, ime_utf8_pack(text, bytes));
        text += bytes;
    }
    shell_process_messages();
    if (p_chbuffer) flush_buffer();
}

int main()
{
    handle = 1;
    resize_grid(8, 6);
    reset();
    print_to_console((char *)"abcdefgh");
    assert(terminal_row() == 1 && terminal_col() == 0);
    assert(row_text(0) == "abcdefgh" && row_text(1).empty());
    output("ijklmnop\nZ");
    assert(row_text(1) == "ijklmnop" && row_text(2) == "Z");
    assert(!terminal_screen.lines[1].wrapped);

    reset();
    output("abcdefghijk\n12中x");
    assert(terminal_screen.lines[0].wrapped && !terminal_screen.lines[1].wrapped);
    resize_grid(4, 8);
    assert(row_text(0) == "abcd" && row_text(1) == "efgh" && row_text(2) == "ijk");
    assert(row_text(3) == "12中" && row_text(4) == "x");
    resize_grid(8, 6);
    assert(row_text(0) == "abcdefgh" && row_text(1) == "ijk" && row_text(2) == "12中x");
    assert(terminal_row() == 2 && terminal_col() == 5);
    output("Y");
    assert(row_text(2) == "12中xY");

    reset();
    type("abcdefg中Z");
    assert(row_text(0) == "abcdefg" && row_text(1) == "中Z");
    backspace();
    backspace();
    assert(terminal_row() == 0 && terminal_col() == 7 && !strcmp(input_buf, "abcdefg"));
    type("Q");
    assert(terminal_pending_wrap && row_text(0) == "abcdefgQ");
    backspace();
    assert(terminal_col() == 7 && !terminal_pending_wrap && row_text(0) == "abcdefg");
    type("QZ");
    resize_grid(5, 6);
    backspace();
    assert(!strcmp(input_buf, "abcdefgQ") && row_text(0) == "abcde" && row_text(1) == "fgQ");
    shell_MessagePrcor(MSG_SPCHAR, 0, '\n');
    assert(submitted == 0);
    shell_process_messages();
    assert(submitted == 1);

    reset();
    editor_running = true;
    for (char ch : std::string("one\ntwo\n"))
        shell_MessagePrcor(ch == '\n' ? MSG_SPCHAR : MSG_CHAR, 0, ch);
    shell_process_messages();
    assert(editor_line_ready && !strcmp(input_buf, "one") && submitted == 1);
    editor_line_ready = false;
    p_inbuf           = 0;
    input_buf[0]      = 0;
    shell_process_messages();
    assert(editor_line_ready && !strcmp(input_buf, "two") && submitted == 1);
    editor_line_ready = editor_running = false;

    reset();
    server_mode = true;
    type("abcd中ef");
    assert(!strcmp(app_input_buffer, "abcd中ef") && p_inbuf == 0);
    terminal_child_backspace();
    terminal_child_backspace();
    terminal_child_backspace();
    assert(!strcmp(app_input_buffer, "abcd") && terminal_row() == 0 && terminal_col() == 4);
    child_reading = true;
    shell_MessagePrcor(MSG_SPCHAR, 0, '\n');
    shell_process_messages();
    assert(sent_input == "abcd\n" && p_input_buffer == 0 && !input_is_enter);

    reset();
    resize_grid(8, 6);
    output("\x1b[31mabcdefg");
    output("\xe4");
    assert(row_text(0) == "abcdefg");
    output("\xb8\xad");
    assert(row_text(1) == "中" && terminal_screen.at(1, 0).fg == 0xaa0000ff);
    output("é");
    assert(terminal_col() == 3);
    resize_grid(4, 8);
    assert(row_text(0) == "abcd" && row_text(1) == "efg" && row_text(2) == "中é");
    assert(terminal_screen.at(2, 0).fg == 0xaa0000ff && terminal_screen.at(2, 1).width == 0);
    output("\x1b[1;1H\x1b[2@Z\x1b[P\x1b[2K");
    assert(row_text(0).empty());
    output("\x1b[2;1H\x1b[2X");
    output("\x1b[1;3r\x1b[3;1H\n\x1b[M\x1b[L\x1b[S\x1b[T");

    reset();
    terminal_draw_prompt("/some/very/long/中文/path", "root");
    type("abcdefghi");
    resize_grid(12, 10);
    for (int i = 0; i < 9; ++i)
        backspace();
    assert(p_inbuf == 0);
    show_terminal_cursor(false);
    hide_terminal_cursor(false);
    for (int row = 0; row < TERM_ROWS; ++row)
        for (int col = 0; col < TERM_COLS; ++col)
            if (terminal_screen.at(row, col).width == 0) assert(col > 0 && terminal_screen.at(row, col - 1).width == 2);

    reset();
    for (int i = 0; i < 100; ++i)
        print_to_console((char *)"123456789012345678901234567890");
    resize_grid(200, 45);
    type("window grows");
    resize_pixels(16 + 7 * 9, 8 + 4 * 24);
    shell_MessagePrcor(MSG_RESIZE, 1, 1); // Ignore stale event dimensions.
    assert(TERM_COLS == 200);
    shell_process_messages();
    assert(TERM_COLS == 7 && TERM_ROWS == 4);
    type("中");
    backspace();
    assert(terminal_col() >= 0 && terminal_col() < TERM_COLS);
    assert(terminal_row() >= 0 && terminal_row() < TERM_ROWS);
    assert(!terminal_resize(0, 100) && !terminal_resize(100, 0));

    resize_grid(200, 4);
    reset();
    for (int i = 0; i < 100; ++i)
        output("中");
    resize_grid(3, 110);
    for (int row = 0; row < 100; ++row)
        assert(row_text(row) == "中");
    assert(terminal_row() == 99 && terminal_col() == 2 && !terminal_pending_wrap);

    TerminalCell *saved_cells = terminal_screen.cells;
    for (int budget = 0; budget < 4; ++budget)
    {
        int  row = terminal_row(), column = terminal_col();
        bool pending      = terminal_pending_wrap;
        allocation_budget = budget;
        assert(!terminal_screen.resize(5, 100, row, column, pending, terminal_blank()));
        assert(terminal_screen.cells == saved_cells && terminal_screen.columns == 3);
        assert(row == terminal_row() && column == terminal_col() && pending == terminal_pending_wrap);
    }
    allocation_budget = -1;
    resize_pixels(1, 1);
    assert(terminal_resize(1, 1));
    output("中abcdef\n");
    terminal_screen.release();
    free(terminal_pixels);
    puts(
        "Native terminal: resize/reflow, hard/soft wraps, Unicode, input/backspace, child I/O, ANSI and clipping PASS");
}
