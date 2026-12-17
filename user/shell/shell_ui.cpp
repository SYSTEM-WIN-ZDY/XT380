#include <xtext_layout.h>
#include <ime_utf8.h>
#include "st_proto.h"
#include "convert.h"
#include "gh_sign.h"

#define TERMINAL_CURSOR_WIDTH (xtext_mono_cell().width - 1)
#define TERMINAL_CURSOR_HEIGHT (xtext_mono_cell().height - 1)
#define TERMINAL_CURSOR_BLINK_MS 500

char arrow_head[19][12] = {
    "#########",
    ".########",
    "..#######",
    "...######",
    "....#####",
    ".....####",
    "......###",
    ".......##",
    "........#",
    ".........",
    "........#",
    ".......##",
    "......###",
    ".....####",
    "....#####",
    "...######",
    "..#######",
    ".########",
    "#########"
};

/*
 __  __   _ _____  ___   ___     ___  ____
 \ \/ /  | |___ / ( _ ) / _ \   / _ \/ ___|
  \  /_  | | |_ \ / _ \| | | | | | | \___ \
  /  \ |_| |___) | (_) | |_| | | |_| |___) |
 /_/\_\___/|____/ \___/ \___/   \___/|____/

 */
char info_logo[6][45] = {
    " __  __   _ _____  ___   ___     ___  ____  ",
    " \\ \\/ /  | |___ / ( _ ) / _ \\   / _ \\/ ___| ",
    "  \\  /_  | | |_ \\ / _ \\| | | | | | | \\___ \\ ",
    "  /  \\ |_| |___) | (_) | |_| | | |_| |___) |",
    " /_/\\_\\___/|____/ \\___/ \\___/   \\___/|____/ ",
    " ",
};

static bool terminal_cursor_visible = false;
static bool terminal_cursor_enabled = true;
static uint64_t terminal_cursor_elapsed_ms = 0;

void hide_terminal_cursor(bool refresh)
{
    if (!terminal_cursor_visible) return;

    terminal_redraw_cursor_cell();
    terminal_cursor_visible = false;

    if (refresh) { xapi_RefreshWindow(handle); }
}

void show_terminal_cursor(bool refresh)
{
    if (!terminal_cursor_enabled || paint_cursor_lock || terminal_cursor_visible) return;

    int right = cur_x + TERMINAL_CURSOR_WIDTH;
    int bottom = cur_y + TERMINAL_CURSOR_HEIGHT;
    if (right >= terminal_width) right = terminal_width - 1;
    if (bottom >= terminal_height) bottom = terminal_height - 1;
    if (cur_x < 0 || cur_y < 0 || cur_x > right || cur_y > bottom) return;
    xapi_DrawRect(handle, cur_x, cur_y, right, bottom, TERMINAL_TEXT_COLOR, true);
    terminal_cursor_visible = true;
    XImeContext ime = {};
    ime.size = sizeof(ime);
    ime.version = XIME_ABI_VERSION;
    ime.window = handle;
    ime.control = 1;
    ime.flags = XIME_CONTEXT_ENABLED;
    ime.caret_x = cur_x;
    ime.caret_y = cur_y + xtext_mono_cell().height;
    xapi_ImeSetContext(&ime);

    if (refresh) { xapi_RefreshWindow(handle); }
}

void set_terminal_cursor_enabled(bool enabled, bool refresh)
{
    terminal_cursor_enabled = enabled;
    if (!enabled) { hide_terminal_cursor(refresh); }
    else if (refresh)
    {
        reset_terminal_cursor_blink();
        show_terminal_cursor(true);
    }
}

void reset_terminal_cursor_blink()
{
    terminal_cursor_elapsed_ms = 0;
}

void update_terminal_cursor_blink(uint64_t elapsed_ms)
{
    if (!terminal_cursor_enabled || paint_cursor_lock) return;

    terminal_cursor_elapsed_ms += elapsed_ms;
    if (terminal_cursor_elapsed_ms < TERMINAL_CURSOR_BLINK_MS) return;

    terminal_cursor_elapsed_ms = 0;
    if (terminal_cursor_visible) { hide_terminal_cursor(true); }
    else
    {
        show_terminal_cursor(true);
    }
}

void paint_arrow_sign(int sx, int sy)
{
    (void)sx;
    (void)sy;
    hide_terminal_cursor(false);
    front_line_is_arrow = true;
    UserInfo current_user;
    xapi_GetCurrentUser(&current_user);

    unsigned type = current_user.user_type;
    if (type >= sizeof(user_type_convert_table) / sizeof(user_type_convert_table[0])) type = 4;
    terminal_draw_prompt(current_path, user_type_convert_table[type]);

    reset_terminal_cursor_blink();
    show_terminal_cursor(false);
    xapi_RefreshWindow(handle);
}

void clear_screen()
{
    hide_terminal_cursor(false);
    terminal_clear_screen();
    xapi_RefreshWindow(handle);
}

void print_to_console(char *str)
{
    hide_terminal_cursor(false);
    ptt_console_sp(str);
    newline();
}

void print_to_console_zh(char *str)
{
    print_to_console(str);
}

void putchar_at_cur(char *ch)
{
    size_t count = ime_utf8_scalar_bytes(ch, 4);
    if (!count) return;
    if (p_chbuffer + count >= sizeof(char_buffer)) flush_buffer();
    if (p_chbuffer + count < sizeof(char_buffer))
    {
        memcpy(char_buffer + p_chbuffer, ch, count);
        p_chbuffer += count; char_buffer[p_chbuffer] = 0;
    }
}

void newline()
{
    hide_terminal_cursor(false);
    terminal_newline();
    front_line_is_arrow = false;
}

void backspace()
{
    if (p_inbuf == 0) return;
    int previous = (int)ime_utf8_previous(input_buf, p_inbuf);
    hide_terminal_cursor(false);
    terminal_erase_input_char();
    reset_terminal_cursor_blink();
    show_terminal_cursor(false);
    xapi_RefreshWindow(handle);
    p_inbuf = previous;
    input_buf[p_inbuf] = 0;
}

void flush_buffer()
{
    if (p_chbuffer > 0)
    {
        char_buffer[p_chbuffer] = '\0';
        char temp[256];
        strcpy(temp, char_buffer);
        p_chbuffer = 0;
        size_t count = strlen(temp);
        if (p_inbuf + count >= sizeof(input_buf)) return;
        memcpy(input_buf + p_inbuf, temp, count + 1);
        p_inbuf += count;
        ptt_console_sp(temp);
        reset_terminal_cursor_blink();
        show_terminal_cursor(false);
        xapi_RefreshWindow(handle);
    }
}
