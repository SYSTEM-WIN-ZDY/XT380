#include <xj380_i18n.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <xapi.h>

namespace
{
static int g_language;
static const char *tr(const char *key, const char *fallback)
{
    return xapi_Translate(g_language, key, fallback);
}


HDLE window;
unsigned requested;
bool quit;

const char *messages[] = {
    "重点：请留意这条信息", "提醒：有一项任务等待处理", "告警：请检查系统状态",
    "警告：需要立即处理", "成功：操作已完成",
};

static int send(unsigned style, const char *text)
{
    int result = xapi_HighlightNotice(style, text);
    char log[128];
    snprintf(log, sizeof(log), "highlight-demo: style=%u result=%d\n", style, result);
    xapi_OutputSerial(log);
    return result;
}

static void receive(UINT64 type, UINT64, UINT64 low)
{
    if (type != MSG_CHAR) return;
    unsigned ch = (unsigned)low & 0xffU;
    if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    if (ch >= 'a' && ch <= 'e') __atomic_store_n(&requested, ch - 'a' + 1, __ATOMIC_RELEASE);
    if (ch == 'q') __atomic_store_n(&quit, true, __ATOMIC_RELEASE);
}

} // namespace

int main(int argc, char **argv, char **)
{
    g_language = xj380_read_language();
    messages[0] = tr("highlight_demo.message_0", "重点：请留意这条信息");
    messages[1] = tr("highlight_demo.message_1", "提醒：有一项任务等待处理");
    messages[2] = tr("highlight_demo.message_2", "告警：请检查系统状态");
    messages[3] = tr("highlight_demo.message_3", "警告：需要立即处理");
    messages[4] = tr("highlight_demo.message_4", "成功：操作已完成");
    // Direct submission deliberately creates no window and exits immediately:
    // accepted requests must keep playing after the application has exited.
    if (argc > 1 && strlen(argv[1]) == 1 && argv[1][0] >= 'A' && argv[1][0] <= 'E')
        return send((unsigned)(argv[1][0] - 'A' + 1), argc > 2 ? argv[2] : messages[argv[1][0] - 'A']) < 0;
    if (argc > 1 && strcmp(argv[1], "--sequence") == 0)
    {
        send(XHIGHLIGHT_IMPORTANT, "第一条重点：警告结束后应完整重播");
        xapi_Sleep(1000);
        send(XHIGHLIGHT_SUCCESS, "成功：按请求顺序等待播放");
        send(XHIGHLIGHT_IMPORTANT, "第二条重点：排在第一条重点之后");
        send(XHIGHLIGHT_REMINDER, "提醒：排在待播放的重点之前");
        xapi_Sleep(500);
        send(XHIGHLIGHT_WARNING, "第一条警告：打断并重新排队当前重点");
        xapi_Sleep(500);
        send(XHIGHLIGHT_WARNING, "第二条警告：同级按先后播放");
        send(XHIGHLIGHT_ALERT, "告警：在警告后、提醒前播放");
        return 0;
    }

    XWINDOW configuration = {};
    configuration.width = 480;
    configuration.height = 180;
    configuration.title = (char *)tr("highlight_demo.title", "重点栏 / Highlight notices");
    configuration.sets = XWIN_NORMAL;
    xapi_CreateWindow(&window, &configuration);
    if (!window) return 1;
    SetMsgPrcor(window, receive);
    xapi_DrawRect(window, 0, 0, 479, 179, 0xf6f7faffU, true);
    xapi_DrawTextTop(window, 16, 14, (char *)tr("highlight_demo.instructions", "按 A / B / C / D / E 发送对应通知，Q 退出。"), 10, 0x182638ffU);
    xapi_DrawTextTop(window, 16, 48, (char *)tr("highlight_demo.ordinary", "普通用户只能使用 A、B、E。"), 10, 0x182638ffU);
    xapi_DrawTextTop(window, 16, 78, (char *)tr("highlight_demo.restricted", "C、D 需要 Root / System；Admin 属于普通用户。"), 10, 0x182638ffU);
    xapi_RefreshWindow(window);
    while (!__atomic_load_n(&quit, __ATOMIC_ACQUIRE))
    {
        unsigned style = __atomic_exchange_n(&requested, 0U, __ATOMIC_ACQ_REL);
        if (style)
        {
            int result = send(style, messages[style - 1]);
            char status[96];
            snprintf(status, sizeof(status), tr("highlight_demo.status", "Style %c: result=%d (0=queued)"), 'A' + style - 1, result);
            xapi_DrawRect(window, 16, 120, 463, 151, 0xf6f7faffU, true);
            xapi_DrawTextTop(window, 16, 120, status, 10, 0x182638ffU);
            xapi_RefreshWindow(window);
        }
        xapi_Sleep(16);
    }
    xapi_CloseWindow(window);
    return 0;
}
