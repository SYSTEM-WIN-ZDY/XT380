// Reuse the existing legacy pixel/clip/control checks against the real GUI ABI.
#define main original_text_probe_main
#define check legacy_check
#include "text_runtime_probe.cpp"
#undef check
#undef main
#include <sys/wait.h>
#include <unistd.h>

static void check(const char *name, bool pass)
{
    legacy_check(name, pass);
    // Keep evidence below the bounded serial queue's throughput on four-CPU TCG.
    xapi_Sleep(20);
}

static void record_proof(const char *label)
{
    const char *run_id = getenv("FONT_API_RUN_ID");
    FILE *proof = fopen("/apps/system/login/font-api-proof.txt", "a");
    if (!proof || !run_id)
    {
        if (proof) fclose(proof);
        check("open-proof-file", false);
        return;
    }
    fprintf(proof, "FONT_PROOF %s %s %u\n", run_id, label, failures);
    fflush(proof);
    fsync(fileno(proof));
    fclose(proof);
}

static int exec_child(const char *token)
{
    XTTF stale = {sizeof(XTTF), XTTF_VERSION, 0, XTEXT_FONT_LIGHT, 0, 0};
    while (*token >= '0' && *token <= '9')
        stale.handle = stale.handle * 10 + (*token++ - '0');
    const XTextStyle style   = {XTEXT_FONT_UI, 12, XTEXT_SIZE_NATIVE, XTEXT_ANCHOR_REFERENCE, 0, 0};
    XTextMetrics     metrics = {};
    bool             invalid = xapi_GetTextMetricsSpecify(&stale, &style, "AV中", &metrics) == -9;
    check("exec-revokes-font-handle", invalid);
    return invalid ? 0 : 5;
}

static void fork_exec_check(XTTF *font)
{
    pid_t child = fork();
    if (child == 0)
    {
        const XTextStyle style   = {XTEXT_FONT_UI, 12, XTEXT_SIZE_NATIVE, XTEXT_ANCHOR_REFERENCE, 0, 0};
        XTextMetrics     metrics = {};
        bool valid = xapi_GetTextMetricsSpecify(font, &style, "AV中", &metrics) == 0 && metrics.advance_x > 0;
        valid      = valid && xapi_UninstallTextSpecify(font) == 0;
        check("fork-independent-font-reference", valid);
        _exit(valid ? 0 : 4);
    }
    int status = -1;
    check("fork-child-exits", child > 0 && waitpid(child, &status, 0) == child && status == 0);
    check("parent-font-survives-child-unload", font->handle != 0);

    child = fork();
    if (child == 0)
    {
        char token[32];
        snprintf(token, sizeof(token), "%llu", (unsigned long long)font->handle);
        char         *arguments[] = {(char *)"font-api-probe", (char *)"exec-child", token, NULL};
        extern char **environ;
        execve("/apps/system/login/login.elf", arguments, environ);
        _exit(6);
    }
    status = -1;
    check("exec-child-exits", child > 0 && waitpid(child, &status, 0) == child && status == 0);
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "exec-child")) return exec_child(argv[2]);
    const bool tampered = getenv("FONT_API_TAMPER") != NULL;
    XWINDOW    config   = {1100, 550, (char *)"XJ380 native font API", XWIN_LOGIN};
    HDLE       window   = 0;
    xapi_CreateWindow(&window, &config);
    if (!window) return 2;
    xapi_DrawRect(window, 0, 0, 1099, 549, 0xffffffff, true);
    xapi_DrawTextTop(window, 20, 8, (char *)"Native fonts: F / C / Light / Bold", 12, 0x000000ff);

    XTTF          selected[4] = {};
    const char   *names[]     = {"XJ380F.ttf", "XJ380C.ttf", "XJ380L.ttf", "XJ380B.ttf"};
    const char   *text        = "AV Hgjpq 中文田 é";
    static XCOLOR first[650 * 45], second[650 * 45];
    for (unsigned i = 0; i < 4; ++i)
    {
        INT64 loaded = xapi_LoadTextSpecify(names[i], &selected[i]);
        if (tampered && i == XTEXT_FONT_BOLD)
        {
            check("tampered-font-rejected", loaded == -13 && selected[i].handle == 0 && selected[i].size == 0);
            continue;
        }
        check("load-selected-font", loaded == 0 && selected[i].font == i && selected[i].file_size > 0);
        if (loaded < 0) continue;
        XTextStyle   style   = {i, 16, XTEXT_SIZE_NATIVE, XTEXT_ANCHOR_LINE_TOP, 0, 0};
        XTextMetrics builtin = {}, specified = {};
        // Measure the custom object before the builtin path makes L/B resident.
        check("selected-metrics", xapi_GetTextMetricsSpecify(&selected[i], &style, text, &specified) == 0);
        check("builtin-metrics", xapi_GetTextMetrics(&style, text, &builtin) == 0);
        check("builtin-selected-metrics-agree", !memcmp(&builtin, &specified, sizeof(builtin)));
        unsigned width = 0;
        int      y     = 45 + i * 115;
        if (i == XTEXT_FONT_UI)
            xapi_DrawTextl(window, 23, y, (char *)text, 16, 0x000000ff, &width);
        else if (i == XTEXT_FONT_LIGHT)
            check("draw-light-width", xapi_DrawTextLightl(window, 23, y, text, 16, 0x000000ff, &width) == 0);
        else if (i == XTEXT_FONT_BOLD)
            check("draw-bold-width", xapi_DrawTextBoldl(window, 23, y, text, 16, 0x000000ff, &width) == 0);
        else
        {
            check("draw-mono-explicit",
                  xapi_DrawTextEx(window, 23 - builtin.ink_left, y, text, &style, 0x000000ff, NULL) == 0);
            width = builtin.advance_x;
        }
        check("native-draw-logical-width", width == (unsigned)builtin.advance_x);
        check("draw-selected-font", xapi_DrawTextSpecify(window, 23, y + 50, text, 16, 0x000000ff, &selected[i]) == 0);
        check("measure-selected-width", xapi_CalcTextWidthSpecify(text, 16, &selected[i]) == builtin.advance_x);
        xapi_ReadBuffer(window, 0, y, 650, 45, first);
        xapi_ReadBuffer(window, 0, y + 50, 650, 45, second);
        check("builtin-selected-pixel-equality", !memcmp(first, second, sizeof(first)));
        INT32 caret = 0;
        check("selected-caret", xapi_GetTextPositionSpecify(&selected[i], &style, text, 2, &caret) == 0 && caret > 0);
    }
    xapi_RefreshWindow(window);
    xapi_Sleep(250);
    xapi_OutputSerial((char *)"FONT_RUNTIME SNAPSHOT fonts\n");
    record_proof("SNAPSHOT");
    xapi_Sleep(2500);
    if (!tampered)
    {
        fork_exec_check(&selected[XTEXT_FONT_LIGHT]);
        xapi_CloseWindow(window);
        config.sets = XWIN_NORMAL;
        window = 0;
        xapi_CreateWindow(&window, &config);
        check("normal-control-window", window != 0);
        if (window)
        {
            clip_test(window);
            native_controls(window);
        }
    }
    XTTF empty = {};
    for (unsigned i = 0; i < 4; ++i)
    {
        if (!selected[i].handle) continue;
        XTTF stale = selected[i];
        check("uninstall-clears-caller-storage",
              xapi_UninstallTextSpecify(&selected[i]) == 0 && !memcmp(&selected[i], &empty, sizeof(empty)));
        check("repeated-uninstall", xapi_UninstallTextSpecify(&selected[i]) == 0);
        check("stale-handle-rejected", xapi_DrawTextSpecify(window, 0, 0, "stale", 12, 0, &stale) == -9);
    }
    for (unsigned i = 0; i < 8; ++i)
    {
        check("reload-font", xapi_LoadTextSpecify("XJ380L.ttf", &selected[0]) == 0);
        check("unload-reloaded-font", xapi_UninstallTextSpecify(&selected[0]) == 0);
    }
    char marker[96];
    snprintf(marker, sizeof(marker), "FONT_RUNTIME DONE %s failures=%u\n", failures ? "FAIL" : "PASS", failures);
    xapi_Sleep(250);
    xapi_OutputSerial(marker);
    record_proof(failures ? "DONE_FAIL" : "DONE_PASS");
    while (true)
        xapi_Sleep(1000);
}
