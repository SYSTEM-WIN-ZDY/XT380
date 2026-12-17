#include "st_proto.h"
#include "gh_sign.h"
#include <stdint.h>
#include <xposix/sys/stat.h>
#include <xposix/stdlib.h>
#include "command_parse.h"

uint64_t rp = 0;

extern bool input_is_enter; // shell_tam.cpp
extern bool server_mode; // shell_main.cpp

static char shell_word_storage[8192];
static char *shell_words[32];

static const char *shell_variable(const char *name)
{
    return getenv(name);
}

static bool shell_file_exists(const char *path, void *)
{
    struct stat info = {};
    return stat(path, &info) == 0 && S_ISREG(info.st_mode);
}

static bool resolve_external_command_path(char *cmd, char *out, size_t out_size)
{
    if (shell_resolve_command(cmd, getenv("PATH"), current_path, out, out_size, shell_file_exists, NULL))
        return true;
    // Older installations may not yet have a system.env with the per-app
    // directories. Preserve the three historical aliases after PATH lookup.
    const char *aliases[][2] = {
        {"xarchive", "/apps/system/xarchive/xarchive.elf"},
        {"taskmgr", "/apps/system/taskmgr/taskmgr.elf"},
        {"nut", "/apps/builtin/nut/nut.elf"},
    };
    for (size_t i = 0; i < sizeof(aliases) / sizeof(aliases[0]); ++i)
    {
        if (!strcmp(cmd, aliases[i][0]) && strlen(aliases[i][1]) < out_size &&
            shell_file_exists(aliases[i][1], NULL))
        {
            strcpy(out, aliases[i][1]);
            return true;
        }
    }
    return false;
}

static int run_external_command(char *cmd, char *)
{
    char path[4096];
    if (!resolve_external_command_path(cmd, path, sizeof(path))) return 0;
    char *argv[34] = {};
    size_t count = 1;
    argv[0] = path;
    for (size_t i = 1; shell_words[i]; ++i) argv[count++] = shell_words[i];
    argv[count] = NULL;
    int64_t pid = (int64_t)xapi_RunEnv(argv[0], argv, environ);
    if (pid < 0)
    {
        char error[128];
        snprintf(error, sizeof(error), "Cannot run %s (error %d)", cmd, (int)pid);
        print_to_console(error);
        return -1;
    }
    return (int)pid;
}

static bool shell_reload_environment()
{
    char *packed = (char *)malloc(65537);
    if (!packed) return false;
    int64_t size = xapi_GetEnvironment(packed, 65537, 1);
    if (size < 0) { free(packed); return false; }
    // Runtime APIs own the resulting writable table; never point environ at
    // this temporary packed buffer or at a kernel allocation.
    while (environ && environ[0])
    {
        char *name = strdup(environ[0]);
        if (!name) { free(packed); return false; }
        char *equal = strchr(name, '=');
        if (!equal) { free(name); free(packed); return false; }
        *equal = 0;
        int error = unsetenv(name);
        free(name);
        if (error) { free(packed); return false; }
    }
    bool ok = true;
    for (char *p = packed; *p;)
    {
        size_t length = strlen(p);
        char *equal = strchr(p, '=');
        if (equal)
        {
            *equal = 0;
            if (setenv(p, equal + 1, 1)) ok = false;
        }
        p += length + 1;
    }
    free(packed);
    return ok;
}

static bool shell_environment_command(const char *command)
{
    if (!strcmp(command, "env") || (!strcmp(command, "export") && !shell_words[1]))
    {
        if (shell_words[1] && !strcmp(shell_words[1], "reload"))
            print_to_console((char *)(shell_reload_environment() ? "Environment reloaded." : "Environment reload failed."));
        else for (size_t i = 0; environ && environ[i]; ++i) print_to_console(environ[i]);
        return true;
    }
    if (!strcmp(command, "export"))
    {
        for (size_t i = 1; shell_words[i]; ++i)
        {
            char *equal = strchr(shell_words[i], '=');
            if (!equal) continue;
            *equal = 0;
            if (setenv(shell_words[i], equal + 1, 1)) print_to_console((char *)"export: invalid variable or no memory");
            *equal = '=';
        }
        return true;
    }
    if (!strcmp(command, "unset"))
    {
        for (size_t i = 1; shell_words[i]; ++i)
            if (unsetenv(shell_words[i])) print_to_console((char *)"unset: invalid variable");
        return true;
    }
    if (!strcmp(command, "echo"))
    {
        char text[8192];
        size_t length = 0;
        for (size_t i = 1; shell_words[i]; ++i)
        {
            if (i > 1) text[length++] = ' ';
            size_t add = strlen(shell_words[i]);
            memcpy(text + length, shell_words[i], add);
            length += add;
        }
        text[length] = 0;
        print_to_console(text);
        return true;
    }
    return false;
}

void check_command()
{
    if (server_mode)
    {
        input_is_enter = true;
        return;
    }

    xj380_reset_permission_prompts();
    command_ck_lock = true;

    input_buf[p_inbuf] = '\0';
    newline();

    if (!shell_parse_words(input_buf, shell_word_storage, sizeof(shell_word_storage), shell_words,
                           sizeof(shell_words) / sizeof(shell_words[0]), shell_variable))
    {
        print_to_console((char *)"Invalid quoting, too many arguments, or expanded command too long.");
        command_ck_lock = false;
        p_inbuf = 0;
        input_buf[0] = 0;
        paint_arrow_sign(2, cur_y);
        return;
    }
    if (!shell_words[0])
    {
        command_ck_lock = false;
        p_inbuf = 0;
        input_buf[0] = 0;
        paint_arrow_sign(2, cur_y);
        return;
    }
    char *cmd = shell_words[0];
    char argument_text[8192];
    size_t argument_length = 0;
    for (size_t i = 1; shell_words[i]; ++i)
    {
        if (i > 1) argument_text[argument_length++] = ' ';
        size_t add = strlen(shell_words[i]);
        memcpy(argument_text + argument_length, shell_words[i], add);
        argument_length += add;
    }
    argument_text[argument_length] = 0;
    char *args = argument_length ? argument_text : NULL;
    bool should_paint_prompt = true;

    if (shell_environment_command(cmd)) {}
    else if (strcmp("version", cmd) == 0)
    {
        print_to_console_zh(shell_tr("shell.cmd.xingji_spaceterminal_for_xj380_relea_45c671f6", "XINGJI SpaceTerminal for XJ380 [正式版]", "XINGJI SpaceTerminal for XJ380 [Release]"));
        print_to_console_zh(shell_tr("shell.cmd.version_1_0_0_2026_10_4_platform_xj3_aa361b9b", "版本 1.0.0 - 2026/10/4   平台：仅适用于 XJ380", "Version 1.0.0 - 2026/10/4   Platform: XJ380 only"));
        print_to_console_zh(shell_tr("shell.cmd.copyright_c_xingji_interactive_softw_f51712d0", "版权所有(C) XINGJI Interactive Software 2017-2025。保留所有权利。", "Copyright (C) XINGJI Interactive Software 2017-2025. All rights reserved."));
    }
    else if (strcmp("dir", cmd) == 0 || strcmp("ls", cmd) == 0) { print_dir(); }
    else if (strcmp("fork", cmd) == 0)
    {
        uint64_t pid = xapi_Fork();
        if (pid == 0)
        {
            xapi_Execve("/apps/system/shell/shell.elf", NULL, environ);
            exit(127);
        }
    }
    else if (strcmp("mkdir", cmd) == 0)
    {
        if (args == NULL || *args == '\0')
        {
            print_to_console_zh(shell_tr("shell.cmd.mkdir_missing_operand_60b3a7b0", "mkdir：缺少操作数", "mkdir: missing operand"));
            print_to_console_zh(shell_tr("shell.cmd.usage_mkdir_p_directory_787fcfd8", "用法：mkdir [-p] 目录名", "Usage: mkdir [-p] directory"));
        }
        else
        {
            create_directory(args);
        }
    }
    else if (strcmp("cd", cmd) == 0)
    {
        if (args == NULL || *args == '\0') { change_directory((char *)"/"); }
        else
        {
            change_directory(args);
        }
    }
    else if (strcmp("cat", cmd) == 0)
    {
        if (args == NULL || *args == '\0')
        {
            print_to_console_zh(shell_tr("shell.cmd.cat_missing_operand_b339b408", "cat：缺少操作数", "cat: missing operand"));
            print_to_console_zh(shell_tr("shell.cmd.usage_cat_file_0b69e126", "用法：cat 文件名", "Usage: cat file"));
        }
        else
        {
            print_file_content(args);
        }
    }
    else if (strcmp("touch", cmd) == 0)
    {
        if (args == NULL || *args == '\0')
        {
            print_to_console_zh(shell_tr("shell.cmd.touch_missing_operand_84535411", "touch：缺少操作数", "touch: missing operand"));
            print_to_console_zh(shell_tr("shell.cmd.usage_touch_file_95ed3bca", "用法：touch 文件名", "Usage: touch file"));
        }
        else
        {
            create_file(args);
        }
    }
    else if (strcmp("rm", cmd) == 0)
    {
        if (args == NULL || *args == '\0')
        {
            print_to_console_zh(shell_tr("shell.cmd.rm_missing_operand_53497481", "rm：缺少操作数", "rm: missing operand"));
            print_to_console_zh(shell_tr("shell.cmd.usage_rm_file_f5ac0a94", "用法：rm 文件名", "Usage: rm file"));
        }
        else
        {
            remove_file_or_directory(args);
        }
    }
    else if (strcmp("cp", cmd) == 0)
    {
        char *src = args;
        char *dst = NULL;

        if (src)
        {
            while (*src && *src != ' ')
                src++;
            if (*src)
            {
                *src = '\0';
                src  = args;
                dst  = src + strlen(src) + 1;
                while (*dst == ' ')
                    dst++;
            }
        }

        if (src == NULL || dst == NULL || *dst == '\0')
        {
            print_to_console_zh(shell_tr("shell.cmd.cp_missing_operand_52c4e047", "cp：缺少操作数", "cp: missing operand"));
            print_to_console_zh(shell_tr("shell.cmd.usage_cp_source_target_3753d4dd", "用法：cp 源 目标", "Usage: cp source target"));
        }
        else
        {
            copy_file(src, dst);
        }
    }
    else if (strcmp("mv", cmd) == 0)
    {
        //会PF
        // char *src = args;
        // char *dst = NULL;

        // if (src)
        // {
        //     while (*src && *src != ' ')
        //         src++;
        //     if (*src)
        //     {
        //         *src = '\0';
        //         src  = args;
        //         dst  = src + strlen(src) + 1;
        //         while (*dst == ' ')
        //             dst++;
        //     }
        // }

        // if (src == NULL || dst == NULL || *dst == '\0')
        // {
        //     print_to_console("mv: missing operand");
        //     print_to_console_zh("用法：mv 源 目标");
        // }
        // else
        // {
        //     move_file(src, dst);
        // }
    }
    else if (strcmp("pwd", cmd) == 0) { print_working_directory(); }
    else if (strcmp("clear", cmd) == 0) { clear_screen(); }
    else if (strcmp("help", cmd) == 0)
    {
        print_to_console_zh(shell_tr("shell.cmd.available_commands_6a1bdd3e", "可用命令：", "Available commands:"));
        print_to_console_zh(shell_tr("shell.cmd.ls_dir_list_directory_contents_6c18ab97", "  ls, dir     - 列出目录内容", "  ls, dir     - List directory contents"));
        print_to_console_zh(shell_tr("shell.cmd.cd_change_directory_65bf5550", "  cd          - 切换目录", "  cd          - Change directory"));
        print_to_console_zh(shell_tr("shell.cmd.xarchive_zip_tar_archive_manager_hel_3efb49f7", "  xarchive    - ZIP / TAR 压缩文件管理器（--help 查看参数）", "  xarchive    - ZIP / TAR archive manager (--help for arguments)"));
        print_to_console_zh(shell_tr("shell.cmd.pwd_show_current_directory_ab079aa9", "  pwd         - 显示当前目录", "  pwd         - Show current directory"));
        print_to_console_zh(shell_tr("shell.cmd.mkdir_create_a_directory_01f4d64f", "  mkdir       - 创建目录", "  mkdir       - Create a directory"));
        print_to_console_zh(shell_tr("shell.cmd.touch_create_an_empty_file_5d4f28d2", "  touch       - 创建空文件", "  touch       - Create an empty file"));
        print_to_console_zh(shell_tr("shell.cmd.cat_print_file_contents_0ae78847", "  cat         - 显示文件内容", "  cat         - Print file contents"));
        print_to_console_zh(shell_tr("shell.cmd.rm_remove_a_file_or_directory_431904f0", "  rm          - 删除文件或目录", "  rm          - Remove a file or directory"));
        print_to_console_zh(shell_tr("shell.cmd.cp_copy_a_file_b2b1d8e5", "  cp          - 复制文件", "  cp          - Copy a file"));
        print_to_console_zh(shell_tr("shell.cmd.mv_move_or_rename_a_file_4449187b", "  mv          - 移动/重命名文件", "  mv          - Move or rename a file"));
        print_to_console_zh(shell_tr("shell.cmd.clear_clear_the_screen_b6e10ab2", "  clear       - 清屏", "  clear       - Clear the screen"));
        print_to_console_zh(shell_tr("shell.cmd.version_show_version_information_69e21b9f", "  version     - 显示版本信息", "  version     - Show version information"));
        print_to_console_zh(shell_tr("shell.cmd.help_show_this_help_dcbcbdf4", "  help        - 显示此帮助", "  help        - Show this help"));
        print_to_console_zh(shell_tr("shell.cmd.edit_edit_a_file_7e0ab560", "  edit        - 编辑文件", "  edit        - Edit a file"));
        print_to_console_zh(shell_tr("shell.cmd.taskmgr_open_task_manager_5ffe0b55", "  taskmgr     - 打开任务管理器", "  taskmgr     - Open Task Manager"));
        print_to_console_zh(shell_tr("shell.cmd.program_args_run_an_executable_with__48a8e717", "  <程序> [参数...] - 带参数运行可执行文件", "  <program> [args...] - Run an executable with arguments"));
    }
    else if (strcmp("edit", cmd) == 0)
    {
        // xapi_Execve("/apps/system/shell/shell.elf",NULL,NULL);
    }
    else if (strcmp("info", cmd) == 0)
    {
        char version_info[100];
        xapi_GetSystemVersion(version_info);
        print_to_console(info_logo[0]);
        print_to_console(info_logo[1]);
        print_to_console(info_logo[2]);
        print_to_console(info_logo[3]);
        print_to_console(info_logo[4]);
        print_to_console(info_logo[5]);
        print_to_console(version_info);
    }else if(strncmp("RP++", cmd, 4)==0)
    {
        print_to_console_zh(shell_tr("shell.cmd.your_rp_ef96d6b4", "你的 RP：", "Your RP:"));
        rp++;
        char buf[1024];
        uint64_to_string(rp,buf,sizeof(buf));
        print_to_console(buf);
        print_to_console_zh(shell_tr("shell.cmd.good_luck_with_2026_csp_j_s_987901c1", " 祝你2026 CSP J/S 一等奖!\n", " Good luck with 2026 CSP J/S!\n"));
    }
    else
    {
        int pid = run_external_command(cmd, args);
        if (pid > 0)
        {
            should_paint_prompt = false;
            shell_running_external_pid = pid;
            shell_prompt_pending = true;
        }
        else if (!pid)
        {
            struct stat info = {};
            bool directory = check_dir_com(cmd) == 2 ||
                (strchr(cmd, '/') && stat(cmd, &info) == 0 && S_ISDIR(info.st_mode));
            if (directory) change_directory(cmd);
            else print_to_console((char *)"Command not found in PATH.");
        }
    }

    p_inbuf = 0;
    if (should_paint_prompt)
    {
        paint_arrow_sign(2, cur_y + 4);
    }
    command_ck_lock = false;
}
