#include <x3api.h>
#include <xlaunch.h>
#include <xshortcut.h>
#include <xj380_i18n.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>
#include "../shell/command_parse.h"

static const UINT32 RUN_WIDTH = 520;
static const UINT32 RUN_HEIGHT = 210;
static const UINT64 RUN_BTN_OK = 1001;
static const UINT64 RUN_BTN_CANCEL = 1002;
static const int RUN_INPUT_MAX = 1024;
static const int RUN_ARG_MAX = 128;

static HDLE g_handle = 0;
static UINT64 g_input_id = 0;
static bool g_running = true;
static char g_status[96] = "";
static const char *g_status_key = NULL;
static const char *g_status_fallback = "";
static int g_language = XJ380_LANGUAGE_ZH_CN;

static char *run_tr(const char *key, const char *fallback)
{
    return (char *)xapi_Translate(g_language, key, fallback);
}

static void draw_status()
{
    xapi_DrawRect(g_handle, 16, 150, 310, 177, 0xffffffff, true);
    xapi_DrawMonoTextTop(g_handle, 18, 154, g_status, 0x4b5563ff);
    xapi_RefreshPartWindow(g_handle, 16, 150, 310, 177);
}

static void refresh_status_translation()
{
    strncpy(g_status, run_tr(g_status_key, g_status_fallback), sizeof(g_status) - 1);
    g_status[sizeof(g_status) - 1] = '\0';
    if (g_handle != 0) draw_status();
}

static void set_status_text(const char *key, const char *fallback)
{
    g_status_key = key;
    g_status_fallback = fallback;
    refresh_status_translation();
}

static void close_run_dialog()
{
    if (g_input_id != 0)
    {
        xapi_DeleteTextInputBox(g_input_id);
        g_input_id = 0;
    }
    xapi_CloseWindow(g_handle);
    g_running = false;
}

static void recreate_input_box(const char *text)
{
    if (g_input_id != 0)
    {
        xapi_DeleteTextInputBox(g_input_id);
        g_input_id = 0;
    }
    g_input_id = xapi_PutTextInputBox(g_handle, 70, 112, 420,
                                      (char *)(text == NULL ? "/apps/system/" : text));
}

static bool run_path_exists(const char *path, void *)
{
    struct stat info = {};
    return stat(path, &info) == 0 && S_ISREG(info.st_mode);
}

static const char *run_variable(const char *name)
{
    return getenv(name);
}

static void run_command()
{
    char command[RUN_INPUT_MAX];
    memset(command, 0, sizeof(command));
    xapi_GetTextInputBox(g_input_id, command);

    char *argv[RUN_ARG_MAX];
    char storage[RUN_INPUT_MAX], resolved[4096], cwd[4096];
    memset(argv, 0, sizeof(argv));
    if (!shell_parse_words(command, storage, sizeof(storage), argv, RUN_ARG_MAX, run_variable) || !argv[0])
    {
        set_status_text("elfrun.status.enter_the_elf_path_to_run", "请输入要运行的程序");
        return;
    }

    if (!getcwd(cwd, sizeof(cwd)) ||
        !shell_resolve_command(argv[0], getenv("PATH"), cwd, resolved, sizeof(resolved), run_path_exists, NULL))
    {
        set_status_text("elfrun.status.launch_failed_check_the_path", "启动失败，请检查路径是否正确");
        return;
    }
    argv[0] = resolved;

    INT64 pid = (INT64)xj380_launch_desktop_entry(argv[0], argv);
    if (pid < 0)
    {
        // Keep the actual error available for diagnosing ordinary desktop
        // launches. Arguments may contain private data, so log only the path.
        char diagnostic[384];
        snprintf(diagnostic, sizeof(diagnostic), "ELFRUN_LAUNCH_FAILED error=%lld path=%s\n",
                 (long long)pid, argv[0]);
        xapi_OutputSerial(diagnostic);
        if (xj380_is_shortcut(argv[0])) set_status_text(xj380_shortcut_error((int)pid), "快捷方式无效。");
        else set_status_text("elfrun.status.launch_failed_check_the_path", "启动失败，请检查路径是否正确");
        return;
    }

    close_run_dialog();
}

static void draw_run_dialog()
{
    xapi_DrawRect(g_handle, 0, 0, RUN_WIDTH - 1, RUN_HEIGHT - 1, 0xf4f8ffff, true);
    xapi_DrawRect(g_handle, 0, 0, RUN_WIDTH - 1, 58, 0x2474c6ff, true);
    xapi_DrawRect(g_handle, 0, 58, RUN_WIDTH - 1, RUN_HEIGHT - 1, 0xffffffff, true);
    xapi_DrawMonoTextTop(g_handle, 18, 18, run_tr("elfrun.ui.run", "运行"), 0xffffffff);
    xapi_DrawMonoTextTop(g_handle, 18, 78, run_tr("elfrun.ui.enter_an_elf_path_then_press_enter_or_ok", "输入程序路径或命令，按 Enter 或“确定”运行。"),
                    0x1d3557ff);
    xapi_DrawMonoTextTop(g_handle, 18, 116, run_tr("elfrun.ui.path", "路径:"), 0x111111ff);
    draw_status();

    xapi_DeleteButton(g_handle, RUN_BTN_OK);
    xapi_DeleteButton(g_handle, RUN_BTN_CANCEL);
    xapi_Button(g_handle, RUN_BTN_OK, 332, 160, run_tr("elfrun.ui.ok", "确定"));
    xapi_ButtonEmp(g_handle, RUN_BTN_CANCEL, 418, 160, run_tr("elfrun.ui.cancel", "取消"));
    xapi_RefreshWindow(g_handle);
}

static void run_message(UINT64 type, UINT64 hData, UINT64 lData)
{
    switch (type)
    {
    case MSG_CRL:
        if (hData == RUN_BTN_OK) run_command();
        else if (hData == RUN_BTN_CANCEL) close_run_dialog();
        break;
    case MSG_KEYDOWN:
        if (lData == '\n') run_command();
        else if (lData == XKEY_ESC) close_run_dialog();
        break;
    default:
        break;
    }
}

static int elfrun_main_impl(int argc, char *argv[], char *envp[])
{
    (void)argc;
    (void)argv;
    (void)envp;
    g_language = xj380_read_language();
    set_status_text("elfrun.status.enter_an_elf_path", "请输入程序路径或命令");

    XWINDOW window;
    window.title = run_tr("elfrun.ui.run", "运行");
    window.width = RUN_WIDTH;
    window.height = RUN_HEIGHT;
    window.sets = XWIN_NORMAL;
    xapi_CreateWindow(&g_handle, &window);
    xapi_SetIcon(g_handle, (char *)"/system/resources/icon/unknowexe.png");
    SetMsgPrcor(g_handle, run_message);

    draw_run_dialog();
    recreate_input_box("/apps/system/");

    while (g_running)
    {
        xapi_Sleep(16);
    }
    return 0;
}

extern "C" int elfrun_main_cpp(int argc, char *argv[], char *envp[]) asm("_Z4mainiPPcS0_");
extern "C" int elfrun_main_cpp(int argc, char *argv[], char *envp[])
{
    return elfrun_main_impl(argc, argv, envp);
}
