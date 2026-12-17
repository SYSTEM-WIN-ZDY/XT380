#include <xtext_layout.h>
#include <ime_utf8.h>
#include "../xapi/include/krlibc.h"
#include "../xapi/include/x3api.h"
#include "convert.h"
#include "st_proto.h"
#include "terminal_screen.h"

extern int  cur_x;
extern int  cur_y;
extern int *ab_x;
extern int *ab_y;
extern char char_buffer[64];
extern int  p_chbuffer;
extern bool command_ck_lock;

enum TerminalKeyCode
{
    TERM_KEY_ESC = 128,
    TERM_KEY_BACKSPACE,
    TERM_KEY_TAB = 130,
    TERM_KEY_ENTER,
    TERM_KEY_CAPS,
    TERM_KEY_SHIFT,
    TERM_KEY_CTRL,
    TERM_KEY_ALT,
    TERM_KEY_SPACE,
    TERM_KEY_F1 = 136,
    TERM_KEY_F2,
    TERM_KEY_F3,
    TERM_KEY_F4,
    TERM_KEY_F5,
    TERM_KEY_F6,
    TERM_KEY_F7,
    TERM_KEY_F8,
    TERM_KEY_F9,
    TERM_KEY_F10,
    TERM_KEY_F11,
    TERM_KEY_F12,
    TERM_KEY_NUM_LOCK,
    TERM_KEY_SCROLL_LOCK,
    TERM_KEY_HOME,
    TERM_KEY_UP,
    TERM_KEY_PAGE_UP,
    TERM_KEY_LEFT,
    TERM_KEY_RIGHT,
    TERM_KEY_END,
    TERM_KEY_DOWN,
    TERM_KEY_PAGE_DOWN,
    TERM_KEY_INSERT,
    TERM_KEY_DELETE,
};

char app_input_buffer[1024];
int  p_input_buffer = 0;
bool input_is_enter = false;

void terminal_child_putchar(uint64_t packed)
{
    char text[8] = {}; memcpy(text, &packed, sizeof(packed));
    size_t count = ime_utf8_scalar_bytes(text, 4);
    if (!count || p_input_buffer + count >= sizeof(app_input_buffer)) return;
    memcpy(app_input_buffer + p_input_buffer, text, count);
    p_input_buffer += count; app_input_buffer[p_input_buffer] = 0;
    ptt_console_sp(text);
    reset_terminal_cursor_blink(); show_terminal_cursor(false); xapi_RefreshWindow(handle);
}

bool terminal_child_special_key(uint64_t key)
{
    const char *seq = NULL;
    switch (key)
    {
    case TERM_KEY_ESC: seq = "\x1b"; break;
    case TERM_KEY_TAB: seq = "\t"; break;
    case TERM_KEY_F1: seq = "\x1bOP"; break;
    case TERM_KEY_F2: seq = "\x1bOQ"; break;
    case TERM_KEY_F3: seq = "\x1bOR"; break;
    case TERM_KEY_F4: seq = "\x1bOS"; break;
    case TERM_KEY_F5: seq = "\x1b[15~"; break;
    case TERM_KEY_F6: seq = "\x1b[17~"; break;
    case TERM_KEY_F7: seq = "\x1b[18~"; break;
    case TERM_KEY_F8: seq = "\x1b[19~"; break;
    case TERM_KEY_F9: seq = "\x1b[20~"; break;
    case TERM_KEY_F10: seq = "\x1b[21~"; break;
    case TERM_KEY_F11: seq = "\x1b[23~"; break;
    case TERM_KEY_F12: seq = "\x1b[24~"; break;
    case TERM_KEY_HOME: seq = "\x1b[H"; break;
    case TERM_KEY_UP: seq = "\x1b[A"; break;
    case TERM_KEY_PAGE_UP: seq = "\x1b[5~"; break;
    case TERM_KEY_LEFT: seq = "\x1b[D"; break;
    case TERM_KEY_RIGHT: seq = "\x1b[C"; break;
    case TERM_KEY_END: seq = "\x1b[F"; break;
    case TERM_KEY_DOWN: seq = "\x1b[B"; break;
    case TERM_KEY_PAGE_DOWN: seq = "\x1b[6~"; break;
    case TERM_KEY_INSERT: seq = "\x1b[2~"; break;
    case TERM_KEY_DELETE: seq = "\x1b[3~"; break;
    default: return false;
    }

    int len = (int)strlen(seq);
    if (p_input_buffer + len >= (int)sizeof(app_input_buffer) - 1) return true;
    strcpy(&app_input_buffer[p_input_buffer], seq);
    p_input_buffer += len;
    input_is_enter = true;
    terminal_child_flush_input_if_requested();
    return true;
}

void terminal_child_backspace()
{
    if (p_input_buffer <= 0) return;

    int previous = (int)ime_utf8_previous(app_input_buffer, p_input_buffer);
    p_input_buffer = previous;
    app_input_buffer[p_input_buffer] = '\0';

    hide_terminal_cursor(false);
    terminal_erase_input_char();
    reset_terminal_cursor_blink();
    show_terminal_cursor(false);
    xapi_RefreshWindow(handle);
}

void terminal_child_submit_line()
{
    if (p_input_buffer < (int)sizeof(app_input_buffer) - 1)
    {
        app_input_buffer[p_input_buffer++] = '\n';
        app_input_buffer[p_input_buffer] = '\0';
    }
    newline();
    input_is_enter = true;
    terminal_child_flush_input_if_requested();
    reset_terminal_cursor_blink();
    show_terminal_cursor(true);
    xapi_RefreshWindow(handle);
}

void terminal_child_flush_input_if_requested()
{
    if (!check_read_xttp_buffer() || !input_is_enter) return;

    input_is_enter = false;
    write_xttp_buffer(app_input_buffer);
    app_input_buffer[0] = '\0';
    p_input_buffer      = 0;
    reset_terminal_cursor_blink();
    show_terminal_cursor(true);
}

void tam_flush_buffer()
{
    if (p_chbuffer > 0)
    {
        char_buffer[p_chbuffer] = '\0';
        char temp[256];
        strcpy(temp, char_buffer);
        p_chbuffer = 0;
        size_t count = strlen(temp);
        if (p_input_buffer + count >= sizeof(app_input_buffer)) return;
        memcpy(app_input_buffer + p_input_buffer, temp, count + 1);
        p_input_buffer += count;
        ptt_console_sp(temp);
        reset_terminal_cursor_blink();
        show_terminal_cursor(false);
        xapi_RefreshWindow(handle);
    }
}

#include <stdint.h>

#define TERM_LEFT_X      8
#define TERM_TOP_Y       4
#define TERM_CELL_WIDTH  (xtext_mono_cell().width)
#define TERM_CELL_HEIGHT (xtext_mono_cell().height)
#define TERM_COLS        (terminal_screen.columns)
#define TERM_ROWS        (terminal_screen.rows)
#define TERM_RIGHT_X     (TERM_LEFT_X + TERM_COLS * TERM_CELL_WIDTH)
#define TERM_SEQ_MAX     256
#define TERM_PARAM_MAX   32

extern char app_input_buffer[1024];
extern int  p_input_buffer;
extern bool input_is_enter;

int terminal_width = TML_X;
int terminal_height = TML_Y;
static TerminalScreen terminal_screen = {};
static bool terminal_pending_wrap = false;
static XCOLOR *terminal_pixels;
static size_t terminal_pixel_capacity;

static UINT32 ansi_color_table[16] = {
    0x000000ff, 0xaa0000ff, 0x00aa00ff, 0xaa5500ff,
    0x0000aaff, 0xaa00aaff, 0x00aaaaff, 0xaaaaaaff,
    0x555555ff, 0xff5555ff, 0x55ff55ff, 0xffff55ff,
    0x5555ffff, 0xff55ffff, 0x55ffffff, 0xffffffff,
};

struct TerminalStyle
{
    UINT32 fg;
    UINT32 bg;
    bool bold;
    bool faint;
    bool underline;
    bool inverse;
    bool conceal;
    bool strike;
};

static TerminalStyle terminal_style = {
    TERMINAL_TEXT_COLOR, BACKGROUND_COLOR, false, false, false, false, false, false,
};

static int  terminal_saved_x = TERM_LEFT_X;
static int  terminal_saved_y = TERM_TOP_Y;
static int  terminal_scroll_top = 0;
static int  terminal_scroll_bottom = -1;
static bool terminal_wrap_mode = true;
static bool terminal_origin_mode = false;
static bool terminal_insert_mode = false;

static int  terminal_parser_state = 0;
static char terminal_sequence[TERM_SEQ_MAX];
static int  terminal_sequence_len = 0;
static char terminal_utf8[5];
static int terminal_utf8_used, terminal_utf8_expected;

static int clamp_int(int value, int min_value, int max_value)
{
    if (value < min_value) return min_value;
    if (value > max_value) return max_value;
    return value;
}

static UINT32 make_color(int r, int g, int b)
{
    return ((UINT32)(r & 0xff) << 24) | ((UINT32)(g & 0xff) << 16) | ((UINT32)(b & 0xff) << 8) | 0xff;
}

static int utf8_char_len(unsigned char c)
{
    if ((c & 0x80) == 0x00) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

static int terminal_col()
{
    return clamp_int((cur_x - TERM_LEFT_X) / TERM_CELL_WIDTH, 0, TERM_COLS - 1);
}

static int terminal_row()
{
    return clamp_int((cur_y - TERM_TOP_Y) / TERM_CELL_HEIGHT, 0, TERM_ROWS - 1);
}

static void terminal_set_cursor(int row, int col)
{
    row = clamp_int(row, 0, TERM_ROWS - 1);
    col = clamp_int(col, 0, TERM_COLS - 1);
    cur_x = TERM_LEFT_X + col * TERM_CELL_WIDTH;
    cur_y = TERM_TOP_Y + row * TERM_CELL_HEIGHT;
    terminal_pending_wrap = false;
}

static UINT32 terminal_effective_fg()
{
    if (terminal_style.conceal) return terminal_style.bg;
    return terminal_style.inverse ? terminal_style.bg : terminal_style.fg;
}

static UINT32 terminal_effective_bg()
{
    return terminal_style.inverse ? terminal_style.fg : terminal_style.bg;
}

static void terminal_reset_style()
{
    terminal_style.fg = TERMINAL_TEXT_COLOR;
    terminal_style.bg = BACKGROUND_COLOR;
    terminal_style.bold = false;
    terminal_style.faint = false;
    terminal_style.underline = false;
    terminal_style.inverse = false;
    terminal_style.conceal = false;
    terminal_style.strike = false;
}

static UINT32 terminal_palette_color(int index)
{
    index = clamp_int(index, 0, 255);
    if (index < 16) return ansi_color_table[index];
    if (index >= 232)
    {
        int gray = 8 + (index - 232) * 10;
        return make_color(gray, gray, gray);
    }

    int n = index - 16;
    int level[6] = {0, 95, 135, 175, 215, 255};
    return make_color(level[n / 36], level[(n / 6) % 6], level[n % 6]);
}

static TerminalCell terminal_blank(UINT32 color = BACKGROUND_COLOR)
{
    TerminalCell cell = {};
    cell.fg = TERMINAL_TEXT_COLOR;
    cell.bg = color;
    cell.width = 1;
    return cell;
}

static void terminal_paint_rect(int x1, int y1, int x2, int y2, UINT32 color)
{
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 >= terminal_width) x2 = terminal_width - 1;
    if (y2 >= terminal_height) y2 = terminal_height - 1;
    if (x2 < x1 || y2 < y1) return;
    xapi_DrawRect(handle, x1, y1, x2, y2, color, true);
}

static void terminal_paint_cell(int row, int column)
{
    // Damage may begin in the second half of a wide character.
    if (terminal_screen.at(row, column).width == 0 && column > 0) --column;
    const TerminalCell &cell = terminal_screen.at(row, column);
    int span = cell.width == 2 && column + 1 < TERM_COLS ? 2 : 1;
    int x = TERM_LEFT_X + column * TERM_CELL_WIDTH;
    int y = TERM_TOP_Y + row * TERM_CELL_HEIGHT;
    int width = span * TERM_CELL_WIDTH;
    terminal_paint_rect(x, y, x + width - 1, y + TERM_CELL_HEIGHT - 1, cell.bg);
    XTextRect clip = {x, y, width, TERM_CELL_HEIGHT};
    if (clip.x + clip.width > terminal_width) clip.width = terminal_width - clip.x;
    if (clip.y + clip.height > terminal_height) clip.height = terminal_height - clip.y;
    if (clip.width <= 0 || clip.height <= 0) return;
    if (cell.flags & TERMINAL_ARROW)
    {
        for (int line = 0; line < clip.height; ++line)
        {
            int distance = line * 2 - TERM_CELL_HEIGHT + 1;
            if (distance < 0) distance = -distance;
            int pixels = TERM_CELL_WIDTH * (TERM_CELL_HEIGHT - distance) / TERM_CELL_HEIGHT;
            if (pixels > 0) terminal_paint_rect(x, y + line, x + pixels - 1, y + line, cell.fg);
        }
    }
    else if (cell.text[0])
    {
        XTextStyle style = xtext_style(XTEXT_FONT_MONO, 10, XTEXT_ANCHOR_BASELINE);
        xapi_DrawTextEx(handle, x, y + xtext_mono_cell().baseline, cell.text, &style, cell.fg, &clip);
    }
    if (cell.flags & TERMINAL_UNDERLINE)
        terminal_paint_rect(x, y + TERM_CELL_HEIGHT - 2, x + width - 1, y + TERM_CELL_HEIGHT - 2, cell.fg);
    if (cell.flags & TERMINAL_STRIKE)
        terminal_paint_rect(x, y + TERM_CELL_HEIGHT / 2, x + width - 1, y + TERM_CELL_HEIGHT / 2, cell.fg);
}

void terminal_redraw_cursor_cell()
{
    if (terminal_screen.cells) terminal_paint_cell(terminal_row(), terminal_col());
}

static void terminal_paint_rows(int first, int last)
{
    for (int row = first; row <= last; ++row)
        for (int column = 0; column < TERM_COLS;)
        {
            terminal_paint_cell(row, column);
            column += terminal_screen.at(row, column).width == 2 ? 2 : 1;
        }
}

static void terminal_update_used(int row)
{
    int used = TERM_COLS;
    while (used > 0)
    {
        const TerminalCell &cell = terminal_screen.at(row, used - 1);
        if (cell.text[0] || cell.width == 0 || cell.bg != BACKGROUND_COLOR || cell.flags) break;
        --used;
    }
    terminal_screen.lines[row].used = used;
}

static void terminal_clear_cells(int row, int first, int last, UINT32 color)
{
    if (terminal_screen.at(row, first).width == 0 && first > 0) --first;
    if (terminal_screen.at(row, last).width == 2 && last + 1 < TERM_COLS) ++last;
    for (int column = first; column <= last; ++column)
        terminal_screen.at(row, column) = terminal_blank(color);
    if (last == TERM_COLS - 1) terminal_screen.lines[row].wrapped = false;
    terminal_update_used(row);
    for (int column = first; column <= last; ++column) terminal_paint_cell(row, column);
}

static void terminal_fill_rect(int x1, int y1, int x2, int y2, UINT32 color)
{
    if (x2 < x1 || y2 < y1 || x2 < TERM_LEFT_X || y2 < TERM_TOP_Y) return;
    int first = clamp_int((x1 - TERM_LEFT_X) / TERM_CELL_WIDTH, 0, TERM_COLS - 1);
    int last = clamp_int((x2 - TERM_LEFT_X) / TERM_CELL_WIDTH, first, TERM_COLS - 1);
    int top = clamp_int((y1 - TERM_TOP_Y) / TERM_CELL_HEIGHT, 0, TERM_ROWS - 1);
    int bottom = clamp_int((y2 - TERM_TOP_Y) / TERM_CELL_HEIGHT, top, TERM_ROWS - 1);
    for (int row = top; row <= bottom; ++row) terminal_clear_cells(row, first, last, color);
}

bool terminal_resize(int width, int height)
{
    if (width < 1 || height < 1) return false;
    if (terminal_screen.cells && width == terminal_width && height == terminal_height) return true;
    hide_terminal_cursor(false);
    int columns = (width - 2 * TERM_LEFT_X) / TERM_CELL_WIDTH;
    int rows = (height - TERM_TOP_Y - 4) / TERM_CELL_HEIGHT;
    if (columns < 1) columns = 1;
    if (rows < 1) rows = 1;
    int row = terminal_screen.cells ? terminal_row() : 0;
    int column = terminal_screen.cells ? terminal_col() : 0;
    if (!terminal_screen.resize(columns, rows, row, column, terminal_pending_wrap, terminal_blank())) return false;
    terminal_width = width;
    terminal_height = height;
    size_t pixels = (size_t)width * height;
    if (pixels > terminal_pixel_capacity && pixels <= (size_t)-1 / sizeof(XCOLOR))
    {
        // Pixel copies accelerate scrolling; the retained cells remain the
        // source of truth and can repaint if this optional allocation fails.
        free(terminal_pixels);
        terminal_pixels = (XCOLOR *)malloc(pixels * sizeof(XCOLOR));
        terminal_pixel_capacity = terminal_pixels ? pixels : 0;
    }
    bool pending_wrap = terminal_pending_wrap;
    terminal_set_cursor(row, column);
    terminal_pending_wrap = pending_wrap;
    terminal_saved_x = TERM_LEFT_X + clamp_int((terminal_saved_x - TERM_LEFT_X) / TERM_CELL_WIDTH, 0,
                                               TERM_COLS - 1) * TERM_CELL_WIDTH;
    terminal_saved_y = TERM_TOP_Y + clamp_int((terminal_saved_y - TERM_TOP_Y) / TERM_CELL_HEIGHT, 0,
                                               TERM_ROWS - 1) * TERM_CELL_HEIGHT;
    terminal_scroll_top = 0;
    terminal_scroll_bottom = TERM_ROWS - 1;
    terminal_paint_rect(0, 0, width - 1, height - 1, BACKGROUND_COLOR);
    terminal_paint_rows(0, TERM_ROWS - 1);
    reset_terminal_cursor_blink();
    show_terminal_cursor(true);
    return true;
}

void terminal_clear_screen()
{
    for (int row = 0; row < TERM_ROWS; ++row) terminal_screen.clear_row(row, terminal_blank());
    terminal_paint_rect(0, 0, terminal_width - 1, terminal_height - 1, BACKGROUND_COLOR);
    terminal_set_cursor(0, 0);
}

static void terminal_save_cursor()
{
    terminal_saved_x = cur_x;
    terminal_saved_y = cur_y;
}

static void terminal_restore_cursor()
{
    cur_x = terminal_saved_x;
    cur_y = terminal_saved_y;
    terminal_set_cursor(terminal_row(), terminal_col());
}

static void terminal_scroll_region_up(int top, int bottom, int lines)
{
    top = clamp_int(top, 0, TERM_ROWS - 1);
    bottom = clamp_int(bottom, top, TERM_ROWS - 1);
    lines = clamp_int(lines, 1, bottom - top + 1);

    terminal_screen.scroll_up(top, bottom, lines, terminal_blank(terminal_effective_bg()));
    int moved = (bottom - top + 1 - lines) * TERM_CELL_HEIGHT;
    int y = TERM_TOP_Y + top * TERM_CELL_HEIGHT;
    if (terminal_pixels && moved > 0)
    {
        xapi_ReadBuffer(handle, 0, y + lines * TERM_CELL_HEIGHT, terminal_width, moved, terminal_pixels);
        xapi_WriteBuffer(handle, 0, y, terminal_width, moved, terminal_pixels);
        terminal_paint_rect(0, y + moved, terminal_width - 1,
                            TERM_TOP_Y + (bottom + 1) * TERM_CELL_HEIGHT - 1, terminal_effective_bg());
    }
    else terminal_paint_rows(top, bottom);
}

static void terminal_scroll_region_down(int top, int bottom, int lines)
{
    top = clamp_int(top, 0, TERM_ROWS - 1);
    bottom = clamp_int(bottom, top, TERM_ROWS - 1);
    lines = clamp_int(lines, 1, bottom - top + 1);

    terminal_screen.scroll_down(top, bottom, lines, terminal_blank(terminal_effective_bg()));
    int moved = (bottom - top + 1 - lines) * TERM_CELL_HEIGHT;
    int y = TERM_TOP_Y + top * TERM_CELL_HEIGHT;
    if (terminal_pixels && moved > 0)
    {
        xapi_ReadBuffer(handle, 0, y, terminal_width, moved, terminal_pixels);
        xapi_WriteBuffer(handle, 0, y + lines * TERM_CELL_HEIGHT, terminal_width, moved, terminal_pixels);
        terminal_paint_rect(0, y, terminal_width - 1, y + lines * TERM_CELL_HEIGHT - 1, terminal_effective_bg());
    }
    else terminal_paint_rows(top, bottom);
}

static void terminal_index(bool carriage_return)
{
    int row = terminal_row();
    int col = carriage_return ? 0 : terminal_col();
    if (row == terminal_scroll_bottom) { terminal_scroll_region_up(terminal_scroll_top, terminal_scroll_bottom, 1); }
    else { row++; }
    terminal_set_cursor(row, col);
}

void terminal_newline()
{
    terminal_screen.lines[terminal_row()].wrapped = false;
    terminal_index(true);
}

static void terminal_reverse_index()
{
    int row = terminal_row();
    if (row == terminal_scroll_top) { terminal_scroll_region_down(terminal_scroll_top, terminal_scroll_bottom, 1); }
    else { row--; }
    terminal_set_cursor(row, terminal_col());
}

static void terminal_erase_line(int mode)
{
    int row_y = TERM_TOP_Y + terminal_row() * TERM_CELL_HEIGHT;
    if (mode == 0) terminal_fill_rect(cur_x, row_y, TERM_RIGHT_X - 1, row_y + TERM_CELL_HEIGHT - 1, terminal_effective_bg());
    else if (mode == 1) terminal_fill_rect(TERM_LEFT_X, row_y, cur_x + TERM_CELL_WIDTH - 1, row_y + TERM_CELL_HEIGHT - 1, terminal_effective_bg());
    else terminal_fill_rect(TERM_LEFT_X, row_y, TERM_RIGHT_X - 1, row_y + TERM_CELL_HEIGHT - 1, terminal_effective_bg());
}

static void terminal_erase_display(int mode)
{
    int row = terminal_row();
    int row_y = TERM_TOP_Y + row * TERM_CELL_HEIGHT;

    if (mode == 0)
    {
        terminal_erase_line(0);
        if (row < TERM_ROWS - 1)
            terminal_fill_rect(TERM_LEFT_X, row_y + TERM_CELL_HEIGHT, TERM_RIGHT_X - 1,
                               TERM_TOP_Y + TERM_ROWS * TERM_CELL_HEIGHT - 1, terminal_effective_bg());
    }
    else if (mode == 1)
    {
        if (row > 0)
            terminal_fill_rect(TERM_LEFT_X, TERM_TOP_Y, TERM_RIGHT_X - 1, row_y - 1, terminal_effective_bg());
        terminal_erase_line(1);
    }
    else
    {
        terminal_fill_rect(0, 0, terminal_width - 1, terminal_height - 1, terminal_effective_bg());
        if (mode == 3) terminal_set_cursor(0, 0);
    }
}

static void terminal_delete_chars(int count)
{
    int row = terminal_row(), column = terminal_col();
    if (terminal_screen.at(row, column).width == 0 && column > 0) --column;
    count = clamp_int(count, 1, TERM_COLS - column);
    int end = column + count;
    if (end < TERM_COLS && terminal_screen.at(row, end).width == 0) ++end;
    if (end < TERM_COLS)
        memmove(&terminal_screen.at(row, column), &terminal_screen.at(row, end),
                (size_t)(TERM_COLS - end) * sizeof(TerminalCell));
    for (int col = TERM_COLS - (end - column); col < TERM_COLS; ++col)
        terminal_screen.at(row, col) = terminal_blank(terminal_effective_bg());
    terminal_update_used(row);
    terminal_screen.lines[row].wrapped = false;
    terminal_pending_wrap = false;
    terminal_paint_rows(row, row);
}

static void terminal_insert_chars(int count)
{
    int row = terminal_row(), column = terminal_col();
    if (terminal_screen.at(row, column).width == 0 && column > 0) --column;
    count = clamp_int(count, 1, TERM_COLS - column);
    int copied = TERM_COLS - column - count;
    if (copied > 0)
        memmove(&terminal_screen.at(row, column + count), &terminal_screen.at(row, column),
                (size_t)copied * sizeof(TerminalCell));
    for (int col = column; col < column + count; ++col)
        terminal_screen.at(row, col) = terminal_blank(terminal_effective_bg());
    if (terminal_screen.at(row, TERM_COLS - 1).width == 2)
        terminal_screen.at(row, TERM_COLS - 1) = terminal_blank(terminal_effective_bg());
    terminal_update_used(row);
    terminal_screen.lines[row].wrapped = false;
    terminal_pending_wrap = false;
    terminal_paint_rows(row, row);
}

static void terminal_draw_char(const char *text, int len, int width_cells)
{
    int span = width_cells > TERM_COLS ? TERM_COLS : width_cells;
    if (terminal_pending_wrap || terminal_col() + span > TERM_COLS)
    {
        if (terminal_wrap_mode)
        {
            terminal_screen.lines[terminal_row()].wrapped = true;
            terminal_index(true);
        }
        else terminal_set_cursor(terminal_row(), TERM_COLS - span);
    }
    if (terminal_insert_mode) terminal_insert_chars(span);
    int row = terminal_row(), column = terminal_col();
    terminal_clear_cells(row, column, column + span - 1, terminal_effective_bg());
    TerminalCell cell = terminal_blank(terminal_effective_bg());
    cell.fg = terminal_effective_fg();
    cell.width = width_cells;
    cell.flags = (terminal_style.underline ? TERMINAL_UNDERLINE : 0) |
                 (terminal_style.strike ? TERMINAL_STRIKE : 0);
    for (int i = 0; i < len && i < 4; ++i) cell.text[i] = text[i];
    terminal_screen.at(row, column) = cell;
    if (span == 2)
    {
        cell.width = 0;
        cell.text[0] = 0;
        terminal_screen.at(row, column + 1) = cell;
    }
    if (terminal_screen.lines[row].used < column + span) terminal_screen.lines[row].used = column + span;
    terminal_paint_cell(row, column);
    if (column + span >= TERM_COLS)
    {
        terminal_set_cursor(row, TERM_COLS - 1);
        // Delay wrapping until the next printable character. A following LF
        // must advance only once, and a final-column glyph must remain editable.
        terminal_pending_wrap = terminal_wrap_mode;
    }
    else terminal_set_cursor(row, column + span);
}

void terminal_erase_input_char()
{
    int row = terminal_row(), column = terminal_col();
    if (!terminal_pending_wrap)
    {
        if (column > 0) --column;
        else
        {
            if (row == 0 || !terminal_screen.lines[row - 1].wrapped) return;
            --row;
            column = terminal_screen.lines[row].used - 1;
            if (column < 0) return;
        }
    }
    if (terminal_screen.at(row, column).width == 0 && column > 0) --column;
    int span = terminal_screen.at(row, column).width == 2 && column + 1 < TERM_COLS ? 2 : 1;
    terminal_clear_cells(row, column, column + span - 1, terminal_effective_bg());
    terminal_set_cursor(row, column);
    // A wide character may have wrapped with an unused cell on the old row.
    if (column == 0 && row > 0 && terminal_screen.lines[row - 1].wrapped)
    {
        int used = terminal_screen.lines[row - 1].used;
        terminal_set_cursor(row - 1, used < TERM_COLS ? used : TERM_COLS - 1);
        terminal_pending_wrap = used == TERM_COLS;
        terminal_screen.lines[row - 1].wrapped = false;
    }
}

static void terminal_draw_arrow(UINT32 color, UINT32 background)
{
    terminal_style.fg = color;
    terminal_style.bg = background;
    terminal_draw_char(" ", 1, 1);
    int row = terminal_row();
    int column = terminal_pending_wrap ? TERM_COLS - 1 : terminal_col() - 1;
    terminal_screen.at(row, column).flags = TERMINAL_ARROW;
    terminal_paint_cell(row, column);
}

void terminal_draw_prompt(const char *path, const char *user)
{
    TerminalStyle saved = terminal_style;
    terminal_reset_style();
    terminal_style.bg = 0x00a2e8ff;
    terminal_style.fg = 0xffffffff;
    ptt_console_sp((char *)" ");
    ptt_console_sp((char *)path);
    ptt_console_sp((char *)" ");
    terminal_draw_arrow(0x00a2e8ff, 0xfff200ff);
    terminal_style.fg = TERMINAL_TEXT_COLOR;
    terminal_style.bg = 0xfff200ff;
    ptt_console_sp((char *)" ");
    ptt_console_sp((char *)user);
    ptt_console_sp((char *)" ");
    terminal_draw_arrow(0xfff200ff, BACKGROUND_COLOR);
    terminal_reset_style();
    ptt_console_sp((char *)" ");
    terminal_style = saved;
}

static void terminal_send_response(const char *response)
{
    int len = (int)strlen(response);
    if (len <= 0 || p_input_buffer + len >= (int)sizeof(app_input_buffer) - 1) return;
    strcpy(&app_input_buffer[p_input_buffer], response);
    p_input_buffer += len;
    input_is_enter = true;
}

static void parse_params(const char *seq, int len, bool *private_q, int *params, int *count)
{
    *private_q = false;
    *count = 0;
    int i = 0;
    if (i < len && (seq[i] == '?' || seq[i] == '>' || seq[i] == '='))
    {
        *private_q = seq[i] == '?';
        i++;
    }

    bool have = false;
    int value = 0;
    for (; i <= len && *count < TERM_PARAM_MAX; i++)
    {
        char c = i < len ? seq[i] : ';';
        if (c >= '0' && c <= '9')
        {
            value = value * 10 + (c - '0');
            have = true;
        }
        else if (c == ';' || c == ':')
        {
            params[(*count)++] = have ? value : -1;
            have = false;
            value = 0;
        }
        else if (c >= 0x20 && c <= 0x2f)
        {
            continue;
        }
    }
}

static int param_or(int *params, int count, int index, int def_value)
{
    if (index >= count || params[index] < 0) return def_value;
    return params[index];
}

static void apply_sgr(int *params, int count)
{
    if (count == 0)
    {
        terminal_reset_style();
        return;
    }

    for (int i = 0; i < count; i++)
    {
        int p = params[i] < 0 ? 0 : params[i];
        if (p == 0) terminal_reset_style();
        else if (p == 1) terminal_style.bold = true;
        else if (p == 2) terminal_style.faint = true;
        else if (p == 4) terminal_style.underline = true;
        else if (p == 7) terminal_style.inverse = true;
        else if (p == 8) terminal_style.conceal = true;
        else if (p == 9) terminal_style.strike = true;
        else if (p == 21 || p == 22) { terminal_style.bold = false; terminal_style.faint = false; }
        else if (p == 24) terminal_style.underline = false;
        else if (p == 27) terminal_style.inverse = false;
        else if (p == 28) terminal_style.conceal = false;
        else if (p == 29) terminal_style.strike = false;
        else if (p == 39) terminal_style.fg = TERMINAL_TEXT_COLOR;
        else if (p == 49) terminal_style.bg = BACKGROUND_COLOR;
        else if (p >= 30 && p <= 37) terminal_style.fg = ansi_color_table[p - 30 + (terminal_style.bold ? 8 : 0)];
        else if (p >= 40 && p <= 47) terminal_style.bg = ansi_color_table[p - 40];
        else if (p >= 90 && p <= 97) terminal_style.fg = ansi_color_table[p - 90 + 8];
        else if (p >= 100 && p <= 107) terminal_style.bg = ansi_color_table[p - 100 + 8];
        else if ((p == 38 || p == 48) && i + 1 < count)
        {
            bool is_fg = p == 38;
            int mode = params[++i];
            if (mode == 5 && i + 1 < count)
            {
                UINT32 color = terminal_palette_color(param_or(params, count, ++i, 0));
                if (is_fg) terminal_style.fg = color;
                else terminal_style.bg = color;
            }
            else if (mode == 2 && i + 3 < count)
            {
                int r = param_or(params, count, ++i, 0);
                int g = param_or(params, count, ++i, 0);
                int b = param_or(params, count, ++i, 0);
                UINT32 color = make_color(r, g, b);
                if (is_fg) terminal_style.fg = color;
                else terminal_style.bg = color;
            }
        }
    }
}

static void terminal_reset()
{
    terminal_reset_style();
    terminal_scroll_top = 0;
    terminal_scroll_bottom = TERM_ROWS - 1;
    terminal_wrap_mode = true;
    terminal_origin_mode = false;
    terminal_insert_mode = false;
    terminal_utf8_used = terminal_utf8_expected = 0;
    set_terminal_cursor_enabled(true, false);
    clear_screen();
    terminal_set_cursor(0, 0);
}

static void terminal_set_mode(bool private_q, int *params, int count, bool enabled)
{
    for (int i = 0; i < count; i++)
    {
        int p = params[i];
        if (private_q)
        {
            if (p == 6)
            {
                terminal_origin_mode = enabled;
                terminal_set_cursor(enabled ? terminal_scroll_top : 0, 0);
            }
            else if (p == 7)
            {
                terminal_wrap_mode = enabled;
                terminal_pending_wrap = false;
            }
            else if (p == 25) set_terminal_cursor_enabled(enabled, false);
            else if (p == 1048)
            {
                if (enabled) terminal_save_cursor();
                else terminal_restore_cursor();
            }
            else if (p == 1049)
            {
                if (enabled) terminal_save_cursor();
                else terminal_restore_cursor();
                terminal_erase_display(2);
                terminal_set_cursor(0, 0);
            }
        }
        else
        {
            if (p == 4) terminal_insert_mode = enabled;
        }
    }
}

static void dispatch_csi(char final_char)
{
    bool private_q = false;
    int params[TERM_PARAM_MAX];
    int count = 0;
    parse_params(terminal_sequence, terminal_sequence_len, &private_q, params, &count);

    int n = param_or(params, count, 0, 1);
    switch (final_char)
    {
    case 'A': terminal_set_cursor(terminal_row() - n, terminal_col()); break;
    case 'B': terminal_set_cursor(terminal_row() + n, terminal_col()); break;
    case 'C': terminal_set_cursor(terminal_row(), terminal_col() + n); break;
    case 'D': terminal_set_cursor(terminal_row(), terminal_col() - n); break;
    case 'E': terminal_set_cursor(terminal_row() + n, 0); break;
    case 'F': terminal_set_cursor(terminal_row() - n, 0); break;
    case 'G':
    case '`': terminal_set_cursor(terminal_row(), param_or(params, count, 0, 1) - 1); break;
    case 'H':
    case 'f': {
        int row = param_or(params, count, 0, 1) - 1;
        int col = param_or(params, count, 1, 1) - 1;
        if (terminal_origin_mode) row += terminal_scroll_top;
        terminal_set_cursor(row, col);
        break;
    }
    case 'J': terminal_erase_display(param_or(params, count, 0, 0)); break;
    case 'K': terminal_erase_line(param_or(params, count, 0, 0)); break;
    case 'L': terminal_scroll_region_down(terminal_row(), terminal_scroll_bottom, n); break;
    case 'M': terminal_scroll_region_up(terminal_row(), terminal_scroll_bottom, n); break;
    case 'P': terminal_delete_chars(n); break;
    case '@': terminal_insert_chars(n); break;
    case 'S': terminal_scroll_region_up(terminal_scroll_top, terminal_scroll_bottom, n); break;
    case 'T': terminal_scroll_region_down(terminal_scroll_top, terminal_scroll_bottom, n); break;
    case 'X':
        terminal_fill_rect(cur_x, TERM_TOP_Y + terminal_row() * TERM_CELL_HEIGHT,
                           cur_x + n * TERM_CELL_WIDTH - 1,
                           TERM_TOP_Y + (terminal_row() + 1) * TERM_CELL_HEIGHT - 1, terminal_effective_bg());
        break;
    case 'Z': terminal_set_cursor(terminal_row(), ((terminal_col() - 1) / 8) * 8); break;
    case 'a': terminal_set_cursor(terminal_row(), terminal_col() + n); break;
    case 'd': terminal_set_cursor(param_or(params, count, 0, 1) - 1, terminal_col()); break;
    case 'e': terminal_set_cursor(terminal_row() + n, terminal_col()); break;
    case 'm': apply_sgr(params, count); break;
    case 'n':
        if (param_or(params, count, 0, 0) == 5) terminal_send_response("\x1b[0n");
        else if (param_or(params, count, 0, 0) == 6)
        {
            char response[32];
            int row = terminal_row() + 1;
            int col = terminal_col() + 1;
            snprintf(response, sizeof(response), "\x1b[%d;%dR", row, col);
            terminal_send_response(response);
        }
        break;
    case 'r': {
        int top = param_or(params, count, 0, 1) - 1;
        int bottom = param_or(params, count, 1, TERM_ROWS) - 1;
        if (top < 0) top = 0;
        if (bottom >= TERM_ROWS) bottom = TERM_ROWS - 1;
        if (top < bottom)
        {
            terminal_scroll_top = top;
            terminal_scroll_bottom = bottom;
            terminal_set_cursor(terminal_origin_mode ? top : 0, 0);
        }
        break;
    }
    case 's': terminal_save_cursor(); break;
    case 'u': terminal_restore_cursor(); break;
    case 'h': terminal_set_mode(private_q, params, count, true); break;
    case 'l': terminal_set_mode(private_q, params, count, false); break;
    default: break;
    }
}

static void dispatch_osc()
{
    int sep = -1;
    for (int i = 0; i < terminal_sequence_len; i++)
    {
        if (terminal_sequence[i] == ';')
        {
            sep = i;
            break;
        }
    }
    if (sep <= 0 || sep >= terminal_sequence_len - 1) return;

    int code = 0;
    for (int i = 0; i < sep; i++)
    {
        if (terminal_sequence[i] < '0' || terminal_sequence[i] > '9') return;
        code = code * 10 + (terminal_sequence[i] - '0');
    }

    if (code == 0 || code == 2)
    {
        terminal_sequence[terminal_sequence_len] = '\0';
        xapi_SetWindowTitle(handle, &terminal_sequence[sep + 1]);
    }
}

static void terminal_begin_sequence(int state)
{
    terminal_parser_state = state;
    terminal_sequence_len = 0;
}

static void terminal_append_sequence(unsigned char ch)
{
    if (terminal_sequence_len < TERM_SEQ_MAX - 1)
        terminal_sequence[terminal_sequence_len++] = (char)ch;
}

static void process_escape_byte(unsigned char ch)
{
    switch (ch)
    {
    case '[': terminal_begin_sequence(2); break;
    case ']': terminal_begin_sequence(3); break;
    case 'P':
    case '^':
    case '_':
    case 'X': terminal_begin_sequence(5); break;
    case '7': terminal_save_cursor(); terminal_parser_state = 0; break;
    case '8': terminal_restore_cursor(); terminal_parser_state = 0; break;
    case 'c': terminal_reset(); terminal_parser_state = 0; break;
    case 'D': terminal_index(false); terminal_parser_state = 0; break;
    case 'E': terminal_index(true); terminal_parser_state = 0; break;
    case 'M': terminal_reverse_index(); terminal_parser_state = 0; break;
    case '(':
    case ')':
    case '*':
    case '+':
    case '-':
    case '.':
    case '/':
    case '#': terminal_parser_state = 6; break;
    default: terminal_parser_state = 0; break;
    }
}

static void process_control(unsigned char ch)
{
    if (ch == '\a') return;
    if (ch == '\b')
    {
        if (terminal_col() > 0) terminal_set_cursor(terminal_row(), terminal_col() - 1);
        return;
    }
    if (ch == '\t')
    {
        terminal_set_cursor(terminal_row(), ((terminal_col() / 8) + 1) * 8);
        return;
    }
    if (ch == '\n' || ch == '\v' || ch == '\f')
    {
        terminal_newline();
        return;
    }
    if (ch == '\r')
    {
        terminal_set_cursor(terminal_row(), 0);
        return;
    }
}

static void terminal_process_byte(unsigned char ch)
{
    if (terminal_parser_state == 1)
    {
        process_escape_byte(ch);
        return;
    }
    if (terminal_parser_state == 2)
    {
        if (ch >= 0x40 && ch <= 0x7e)
        {
            dispatch_csi((char)ch);
            terminal_parser_state = 0;
        }
        else terminal_append_sequence(ch);
        return;
    }
    if (terminal_parser_state == 3)
    {
        if (ch == '\a')
        {
            dispatch_osc();
            terminal_parser_state = 0;
        }
        else if (ch == '\x1b') terminal_parser_state = 4;
        else terminal_append_sequence(ch);
        return;
    }
    if (terminal_parser_state == 4)
    {
        if (ch == '\\')
        {
            dispatch_osc();
            terminal_parser_state = 0;
        }
        else
        {
            terminal_append_sequence('\x1b');
            terminal_append_sequence(ch);
            terminal_parser_state = 3;
        }
        return;
    }
    if (terminal_parser_state == 5)
    {
        if (ch == '\x1b') terminal_parser_state = 7;
        return;
    }
    if (terminal_parser_state == 6)
    {
        terminal_parser_state = 0;
        return;
    }
    if (terminal_parser_state == 7)
    {
        terminal_parser_state = (ch == '\\') ? 0 : 5;
        return;
    }

    if (ch == '\x1b')
    {
        terminal_parser_state = 1;
        return;
    }
    if (ch < 0x20 || ch == 0x7f)
    {
        process_control(ch);
        return;
    }
}

void ptt_console_sp(char *str)
{
    if (terminal_scroll_bottom < 0) terminal_scroll_bottom = TERM_ROWS - 1;
    hide_terminal_cursor(false);
    char *p = str;
    while (*p != '\0')
    {
        if (terminal_utf8_used)
        {
            if (((unsigned char)*p & 0xc0) != 0x80)
            {
                terminal_utf8_used = terminal_utf8_expected = 0;
                terminal_draw_char("?", 1, 1);
                continue;
            }
            terminal_utf8[terminal_utf8_used++] = *p++;
            if (terminal_utf8_used == terminal_utf8_expected)
            {
                terminal_utf8[terminal_utf8_used] = 0;
                if (ime_utf8_scalar_bytes(terminal_utf8, terminal_utf8_used))
                {
                    int advance = xtext_metrics(XTEXT_FONT_MONO, 10, terminal_utf8).advance_x;
                    int width = clamp_int((advance + TERM_CELL_WIDTH - 1) / TERM_CELL_WIDTH, 1, 2);
                    terminal_draw_char(terminal_utf8, terminal_utf8_used, width);
                }
                else terminal_draw_char("?", 1, 1);
                terminal_utf8_used = terminal_utf8_expected = 0;
            }
            continue;
        }
        if (terminal_parser_state != 0 || *p == '\x1b' || (unsigned char)*p < 0x20 || (unsigned char)*p == 0x7f)
        {
            terminal_process_byte((unsigned char)*p++);
            continue;
        }

        if ((unsigned char)*p < 0x80) terminal_draw_char(p++, 1, 1);
        else
        {
            terminal_utf8_expected = utf8_char_len((unsigned char)*p);
            if (terminal_utf8_expected == 1) { terminal_draw_char("?", 1, 1); ++p; }
            else
            {
                terminal_utf8[0] = *p++;
                terminal_utf8_used = 1;
            }
        }
    }
}

void tam_main_loop()
{
    terminal_scroll_top = 0;
    terminal_scroll_bottom = TERM_ROWS - 1;
    reset_terminal_cursor_blink();
    show_terminal_cursor(true);
    while (true)
    {
        shell_process_messages();
        // 获取输入
        xapi_Sleep(16);
        __asm__ volatile("pause\n\t");
        if (p_chbuffer) { tam_flush_buffer(); }
        update_terminal_cursor_blink(16);

        // 检查输出缓冲区
        char output_stream[1024];
        memset(output_stream, 0, sizeof(output_stream));
        read_xttp_buffer(output_stream);
        if (output_stream[0] != '\0')
        {
            ptt_console_sp(output_stream);
            reset_terminal_cursor_blink();
            show_terminal_cursor(false);
            memset(output_stream, 0, (strlen(output_stream) + 1) * sizeof(uint8_t));
            xapi_RefreshWindow(handle);
            terminal_app_mark_finish_output();
        }

        // 检查输入缓冲区
        terminal_child_flush_input_if_requested();
    }
}
