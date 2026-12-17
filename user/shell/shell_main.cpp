#include <ime_utf8.h>
#include "../xapi/include/krlibc.h"
#include "../xapi/include/x3api.h"
#include "convert.h"
#include "gh_sign.h"
#include "st_proto.h"
#include <xi18n.h>

char* user_type_convert_table[5] = {
    "root",
    "system",
    "admin",
    "visitor",
    "~"
};

// 全局变量定义
int  cur_x  = 0;
int  cur_y  = 0;
int *ab_x   = &cur_x;
int *ab_y   = &cur_y;

char char_buffer[64];
int  p_chbuffer = 0;

char input_buf[1024];
int  p_inbuf = 0;

char current_path[512];

bool front_line_is_arrow = false;
bool command_ck_lock     = false;
bool putchar_lock        = false;
bool paint_cursor_lock   = false;

bool server_mode = false;
bool shell_prompt_pending = false;
int shell_running_external_pid = -1;
int shell_language = XJ380_LANGUAGE_ZH_CN;

HDLE handle;

int blkc = 0, cf = 0;

struct ShellMessage
{
    UINT64 type, high, low;
};

// XAPI invokes the callback on a message thread. The main thread owns the
// screen, parser and input buffers, including when a resize reallocates them.
static ShellMessage shell_messages[256];
static unsigned shell_message_read, shell_message_write;

extern bool editor_running;
bool editor_line_ready = false;

char *shell_tr(const char *key, const char *zh_cn, const char *en_us)
{
    return (char *)xapi_Translate(shell_language, key, shell_language == XJ380_LANGUAGE_EN_US ? en_us : zh_cn);
}

void shell_init_language()
{
    shell_language = xj380_read_language();
}

void shell_MessagePrcor(UINT64 Type, UINT64 hData, UINT64 lData)
{
    if (Type != MSG_CHAR && Type != MSG_SPCHAR && Type != MSG_RESIZE) return;
    unsigned write = __atomic_load_n(&shell_message_write, __ATOMIC_RELAXED);
    unsigned next = (write + 1) % 256;
    while (next == __atomic_load_n(&shell_message_read, __ATOMIC_ACQUIRE)) xapi_Sleep(1);
    shell_messages[write] = {Type, hData, lData};
    __atomic_store_n(&shell_message_write, next, __ATOMIC_RELEASE);
}

static void shell_handle_message(const ShellMessage &message)
{
    UINT64 Type = message.type, lData = message.low;
    if (Type == MSG_RESIZE)
    {
        UINT64 width = 0, height = 0;
        // Queued drag events may already be older than the actual window.
        xapi_GetWindowSize(handle, &width, &height);
        if (width > 0 && width <= 0x7fffffff && height > 0 && height <= 0x7fffffff)
            terminal_resize((int)width, (int)height);
        return;
    }
    if (server_mode || shell_prompt_pending)
    {
        switch (Type)
        {
        case MSG_CHAR: terminal_child_putchar(lData); break;
        case MSG_SPCHAR:
            if (lData == '\n') { terminal_child_submit_line(); }
            if (lData == '\b') { terminal_child_backspace(); }
            break;
        }
        return;
    }

    switch (Type)
    {
    case MSG_CHAR: putchar_at_cur((char *)&lData); break;
    case MSG_SPCHAR:
        if (p_chbuffer) flush_buffer();
        if (lData == '\n')
        {
            if (editor_running)
            {
                newline();
                editor_line_ready = true;
            }
            else check_command();
        }
        if (lData == '\b') backspace();
        break;
    }
    return;
}

void shell_process_messages()
{
    for (unsigned processed = 0; processed < 256; ++processed)
    {
        unsigned read = __atomic_load_n(&shell_message_read, __ATOMIC_RELAXED);
        if (read == __atomic_load_n(&shell_message_write, __ATOMIC_ACQUIRE)) break;
        ShellMessage message = shell_messages[read];
        read = (read + 1) % 256;
        __atomic_store_n(&shell_message_read, read, __ATOMIC_RELEASE);
        shell_handle_message(message);
        // The built-in line editor pumps this same queue while reading input.
        if (editor_line_ready) break;
    }
}

static void poll_external_command_prompt()
{
    if (!shell_prompt_pending || shell_running_external_pid <= 0) return;

    int status = 0;
    int pid = waitpid(shell_running_external_pid, &status, WNOHANG);
    if (pid == 0) return;

    shell_running_external_pid = -1;
    shell_prompt_pending = false;
    if (cur_x != 8) { newline(); }
    paint_arrow_sign(2, cur_y);
}

static int shell_main_impl(int argc, char *argv[], char *envp[])
{
    shell_init_language();

    XWINDOW Winfo;
    Winfo.title  = shell_tr("shell.main.terminal_1f8e3739", "终端", "Terminal");
    Winfo.width  = TML_X;
    Winfo.height = TML_Y;
    Winfo.sets   = XWIN_NORMAL | XWIN_SUPPORT_RESIZEABLE;
    xapi_CreateWindow(&handle, &Winfo);
    if (!handle || !terminal_resize(TML_X, TML_Y)) return -1;
    xapi_SetIcon(handle, "/system/resources/icon/terminal.png");
    SetMsgPrcor(handle, shell_MessagePrcor);
    XImeContext ime = {}; ime.size = sizeof(ime); ime.version = XIME_ABI_VERSION;
    ime.window = handle; ime.control = 1; ime.flags = XIME_CONTEXT_ENABLED; ime.caret_x = 10; ime.caret_y = 30;
    xapi_ImeSetContext(&ime);

    mark_terminal();

    // 初始绘制
    clear_screen();

    if (argv != NULL && argv[0] != NULL)
    {
        if (strcmp(argv[0], "-xj380sys-terminal-app-mode") == 0)
        {
            // 这代表是给别的命令行程序用的
            server_mode = true;
            xapi_RefreshWindow(handle);
            tam_main_loop();
            return 0;
        }
    }

    if (getcwd(current_path, sizeof(current_path)) == NULL) { strcpy(current_path, "/"); }
    print_to_console_zh("XINGJI SpaceTerminal for XJ380");
    print_to_console_zh(shell_tr("shell.main.copyright_c_xingji_interactive_softw_13650537", "版权所有(C) XINGJI Interactive Software 2017-2026。保留所有权利。", "Copyright (C) XINGJI Interactive Software 2017-2026. All rights reserved."));
    paint_arrow_sign(2, cur_y);
    reset_terminal_cursor_blink();
    show_terminal_cursor(true);
    xapi_RefreshWindow(handle);
    // Window creation precedes callback/input initialization. Let automation
    // wait for the displayed prompt before sending real keyboard commands.
    xapi_OutputSerial((char *)"shell: input ready\n");
    while (1)
    {
        shell_process_messages();
        if (shell_prompt_pending) { terminal_child_flush_input_if_requested(); }

        // 主循环中检查并刷新缓冲区
        if (p_chbuffer) { flush_buffer(); }

        char output_stream[1024];
        memset(output_stream, 0, sizeof(output_stream));
        read_xttp_buffer(output_stream);
        if (output_stream[0] != '\0')
        {
            ptt_console_sp(output_stream);
            reset_terminal_cursor_blink();
            show_terminal_cursor(false);
            xapi_RefreshWindow(handle);
            terminal_app_mark_finish_output();
        }

        poll_external_command_prompt();

        update_terminal_cursor_blink(16);
        xapi_Sleep(16);
        __asm__ __volatile__("pause");
    }
}

extern "C" int shell_main_cpp(int argc, char *argv[], char *envp[]) asm("_Z4mainiPPcS0_");
extern "C" int shell_main_cpp(int argc, char *argv[], char *envp[])
{
    return shell_main_impl(argc, argv, envp);
}
