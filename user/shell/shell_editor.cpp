#include <xtext_layout.h>
#include "st_proto.h"

// 文本编辑器全局变量
char editor_buffer[8192];
int  editor_cursor  = 0;
bool editor_running = false;
extern bool editor_line_ready;

char *editor_read_file(char *filename)
{
    char full_path[512];

    if (filename[0] == '/') { strcpy(full_path, filename); }
    else
    {
        strcpy(full_path, current_path);
        if (full_path[strlen(full_path) - 1] != '/') strcat(full_path, "/");
        strcat(full_path, filename);
    }

    if (xj380_ensure_file_access(full_path, XFA_READ) < 0)
    {
        if (errno == ENOENT && xj380_ensure_file_access(full_path, XFA_WRITE | XFA_CREATE) == 0)
        {
            // A new document has no data to read. Check its creation rights
            // before replacing the current editor buffer with an empty one.
            editor_buffer[0] = '\0';
            editor_cursor = 0;
            return editor_buffer;
        }
        print_to_console(shell_tr("shell.editor.editor_read_denied_the_current_text__b4eb5e15", "编辑器：读取权限被拒绝，原内容已保留", "Editor: read denied; the current text was kept"));
        return NULL;
    }
    int ret = xapi_ReadFile(full_path, editor_buffer, sizeof(editor_buffer) - 1, 0);
    if (ret < 0)
    {
        print_to_console(shell_tr("shell.editor.editor_read_failed_the_current_text__20f037ad", "编辑器：读取失败，原内容已保留", "Editor: read failed; the current text was kept"));
        return NULL;
    }
    else
    {
        editor_buffer[ret] = '\0';
    }

    editor_cursor = 0;
    return editor_buffer;
}

void editor_save_file(char *filename, char *content)
{
    char full_path[512];

    if (filename[0] == '/') { strcpy(full_path, filename); }
    else
    {
        strcpy(full_path, current_path);
        if (full_path[strlen(full_path) - 1] != '/') strcat(full_path, "/");
        strcat(full_path, filename);
    }

    if (xj380_ensure_file_access(full_path, XFA_WRITE | XFA_CREATE) < 0)
    {
        print_to_console(shell_tr("shell.editor.editor_save_denied_edits_were_kept_a24109df", "编辑器：保存权限被拒绝，修改仍保留", "Editor: save denied; edits were kept"));
        return;
    }
    int ret = xapi_WriteFile(full_path, content, strlen(content), 0);
    if (ret < 0)
    {
        char error_msg[256];
        snprintf(error_msg, sizeof(error_msg), shell_tr("shell.editor.editor_cannot_save_file_s_b0abcf04", "编辑器: 无法保存文件 '%s'", "Editor: cannot save file '%s'"), filename);
        print_to_console(error_msg);
    }
    else
    {
        char success_msg[256];
        snprintf(success_msg,
                 sizeof(success_msg),
                 shell_tr("shell.editor.editor_saved_s_d_bytes_bcc9bf87", "编辑器: 文件 '%s' 已保存 (%d 字节)", "Editor: saved '%s' (%d bytes)"),
                 filename,
                 (int)strlen(content));
        print_to_console(success_msg);
    }
}

void editor_display_help()
{
    print_to_console(shell_tr("shell.editor.text_editor_commands_e20a9477", "=== 文本编辑器命令 ===", "=== Text Editor Commands ==="));
    print_to_console(shell_tr("shell.editor.i_text_insert_text_at_the_current_po_a3101c54", "i [文本]    - 在当前位置插入文本", "i [text]    - Insert text at the current position"));
    print_to_console(shell_tr("shell.editor.d_line_delete_a_line_current_line_if_b8969927", "d [行号]    - 删除指定行 (不指定则删除当前行)", "d [line]    - Delete a line (current line if omitted)"));
    print_to_console(shell_tr("shell.editor.l_show_all_lines_ae24a994", "l           - 显示所有行", "l           - Show all lines"));
    print_to_console(shell_tr("shell.editor.l_start_end_show_a_range_of_lines_5474460c", "l [起始]-[结束] - 显示指定范围的行", "l [start]-[end] - Show a range of lines"));
    print_to_console(shell_tr("shell.editor.s_old_new_replace_text_70343be5", "s /旧文本/新文本 - 替换文本", "s /old/new/ - Replace text"));
    print_to_console(shell_tr("shell.editor.g_line_go_to_a_line_02fcaf23", "g [行号]    - 跳转到指定行", "g [line]    - Go to a line"));
    print_to_console(shell_tr("shell.editor.c_clear_the_buffer_384e3463", "c           - 清空缓冲区", "c           - Clear the buffer"));
    print_to_console(shell_tr("shell.editor.w_save_the_file_51b19d4c", "w           - 保存文件", "w           - Save the file"));
    print_to_console(shell_tr("shell.editor.q_quit_the_editor_eed46fdf", "q           - 退出编辑器", "q           - Quit the editor"));
    print_to_console(shell_tr("shell.editor.h_show_this_help_afe0dc6f", "h           - 显示此帮助", "h           - Show this help"));
    print_to_console("=====================");
}

char *editor_get_line(int line_num, char *buffer, int buffer_size)
{
    static char line_buf[256];
    char       *start        = buffer;
    int         current_line = 1;

    while (*start && current_line < line_num)
    {
        if (*start == '\n') { current_line++; }
        start++;
    }

    if (current_line < line_num) { return NULL; }

    int i = 0;
    while (*start && *start != '\n' && i < buffer_size - 1)
    {
        line_buf[i++] = *start++;
    }
    line_buf[i] = '\0';

    return line_buf;
}

int editor_count_lines(char *buffer)
{
    int   lines = 1;
    char *ptr   = buffer;

    while (*ptr)
    {
        if (*ptr == '\n') { lines++; }
        ptr++;
    }

    return lines;
}

static inline void *editor_memmove(void *dest, const void *src, size_t n)
{
    uint8_t       *pdest = (uint8_t *)dest;
    const uint8_t *psrc  = (const uint8_t *)src;

    if (src > dest)
    {
        for (size_t i = 0; i < n; i++) { pdest[i] = psrc[i]; }
    }
    else if (src < dest)
    {
        for (size_t i = n; i > 0; i--) { pdest[i - 1] = psrc[i - 1]; }
    }

    return dest;
}

void text_editor(char *filename)
{
    if (filename == NULL || *filename == '\0')
    {
        print_to_console_zh(shell_tr("shell.editor.editor_missing_file_name_d75b41a2", "编辑器: 缺少文件名", "Editor: missing file name"));
        print_to_console_zh(shell_tr("shell.editor.usage_edit_file_0283043b", "用法: edit 文件名", "Usage: edit file"));
        return;
    }

    char *content     = editor_read_file(filename);
    if (!content) return;
    int   total_lines = editor_count_lines(content);

    char welcome_msg[256];
    snprintf(welcome_msg,
             sizeof(welcome_msg),
             shell_tr("shell.editor.text_editor_editing_s_d_lines_d_byte_8c8d0d4c", "文本编辑器 - 编辑: %s (%d 行, %d 字节)", "Text Editor - Editing: %s (%d lines, %d bytes)"),
             filename,
             total_lines,
             (int)strlen(content));
    print_to_console_zh(welcome_msg);
    print_to_console_zh(shell_tr("shell.editor.type_h_to_show_help_commands_ecc271ae", "输入 'h' 查看帮助命令", "Type 'h' to show help commands"));

    editor_running = true;
    char edit_cmd[256];
    char edit_args[256];

    while (editor_running)
    {
        char prompt[32];
        int  current_line = editor_count_lines(editor_buffer) - editor_count_lines(editor_buffer + editor_cursor) + 1;
        snprintf(prompt, sizeof(prompt), "EDIT[%d]:", current_line);
        ptt_console_sp(prompt);

        p_inbuf = 0;
        input_buf[0] = 0;
        editor_line_ready = false;
        while (!editor_line_ready)
        {
            shell_process_messages();
            if (p_chbuffer) flush_buffer();
            update_terminal_cursor_blink(16);
            xapi_Sleep(16);
        }
        editor_line_ready = false;
        input_buf[p_inbuf] = '\0';
        strncpy(edit_cmd, input_buf, sizeof(edit_cmd) - 1);
        edit_cmd[sizeof(edit_cmd) - 1] = 0;

        char  command = edit_cmd[0];
        char *args    = edit_cmd + 1;
        while (*args == ' ')
            args++;

        switch (command)
        {
        case 'i':
            if (strlen(args) > 0)
            {
                int len = strlen(args);
                if (strlen(editor_buffer) + len < sizeof(editor_buffer) - 1)
                {
                    editor_memmove(editor_buffer + editor_cursor + len, editor_buffer + editor_cursor,
                                   strlen(editor_buffer + editor_cursor) + 1);
                    memcpy(editor_buffer + editor_cursor, args, len);
                    editor_cursor += len;

                    char msg[64];
                    snprintf(msg, sizeof(msg), shell_tr("shell.editor.inserted_d_characters_c7d5d390", "已插入 %d 字符", "Inserted %d characters"), len);
                    print_to_console_zh(msg);
                }
                else
                {
                    print_to_console_zh(shell_tr("shell.editor.error_buffer_is_full_23cf29d4", "错误: 缓冲区已满", "Error: buffer is full"));
                }
            }
            break;

        case 'l':
            if (strlen(args) == 0)
            {
                char *line_start = editor_buffer;
                int   line_num   = 1;

                while (*line_start)
                {
                    char  line_display[300];
                    char *line_end = strchr(line_start, '\n');
                    int   line_len = line_end ? (line_end - line_start) : strlen(line_start);

                    if (line_len > 250) line_len = 250;
                    strncpy(line_display, line_start, line_len);
                    line_display[line_len] = '\0';

                    char line_num_str[16];
                    snprintf(line_num_str, sizeof(line_num_str), "%3d: ", line_num);

                    char full_line[320];
                    strcpy(full_line, line_num_str);
                    strcat(full_line, line_display);
                    print_to_console(full_line);

                    if (line_end) { line_start = line_end + 1; }
                    else { break; }
                    line_num++;
                }
            }
            break;

        case 'd':
            {
                char *line_start = editor_buffer;
                char *line_end   = strchr(editor_buffer, '\n');
                if (line_end)
                {
                    int line_len = line_end - editor_buffer;
                    editor_memmove(editor_buffer, line_end + 1, strlen(line_end + 1) + 1);
                    editor_cursor = 0;
                    print_to_console_zh(shell_tr("shell.editor.deleted_current_line_4d6a638b", "已删除当前行", "Deleted current line"));
                }
                else
                {
                    editor_buffer[0] = '\0';
                    editor_cursor    = 0;
                    print_to_console_zh(shell_tr("shell.editor.deleted_current_line_4d6a638b", "已删除当前行", "Deleted current line"));
                }
            }
            break;

        case 's':
            {
                char *old_text = args;
                char *new_text = NULL;

                if (*old_text == '/')
                {
                    old_text++;
                    new_text = strchr(old_text, '/');
                    if (new_text)
                    {
                        *new_text = '\0';
                        new_text++;
                        char *end = strchr(new_text, '/');
                        if (end) *end = '\0';
                    }
                }

                if (old_text && new_text)
                {
                    char *pos = strstr(editor_buffer, old_text);
                    if (pos)
                    {
                        int old_len = strlen(old_text);
                        int new_len = strlen(new_text);

                        if (strlen(editor_buffer) + new_len - old_len < sizeof(editor_buffer) - 1)
                        {
                            editor_memmove(pos + new_len, pos + old_len, strlen(pos + old_len) + 1);
                            memcpy(pos, new_text, new_len);
                            print_to_console_zh(shell_tr("shell.editor.replaced_text_8a150759", "已替换文本", "Replaced text"));
                        }
                        else
                        {
                            print_to_console_zh(shell_tr("shell.editor.error_replacement_would_overflow_the_48e10fbb", "错误: 替换后缓冲区会溢出", "Error: replacement would overflow the buffer"));
                        }
                    }
                    else
                    {
                        print_to_console_zh(shell_tr("shell.editor.no_matching_text_found_c1f0e35c", "未找到匹配的文本", "No matching text found"));
                    }
                }
                else
                {
                    print_to_console_zh(shell_tr("shell.editor.usage_s_old_new_68662e81", "用法: s /旧文本/新文本/", "Usage: s /old/new/"));
                }
            }
            break;

        case 'c':
            editor_buffer[0] = '\0';
            editor_cursor    = 0;
            print_to_console_zh(shell_tr("shell.editor.buffer_cleared_a2528da2", "缓冲区已清空", "Buffer cleared"));
            break;

        case 'w':
            editor_save_file(filename, editor_buffer);
            break;

        case 'q':
            editor_running = false;
            print_to_console_zh(shell_tr("shell.editor.quit_editor_fbd9ed39", "退出编辑器", "Quit editor"));
            break;

        case 'h':
            editor_display_help();
            break;

        default:
            print_to_console_zh(shell_tr("shell.editor.unknown_command_type_h_for_help_76e63b2a", "未知命令。输入 'h' 查看帮助。", "Unknown command. Type 'h' for help."));
            break;
        }
    }
}
