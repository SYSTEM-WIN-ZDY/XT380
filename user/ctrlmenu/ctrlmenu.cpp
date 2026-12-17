#include <x3api.h>
#include <krlibc.h>
#include "cm_proto.h"
#include "cm_events.h"
#include <xposix/time.h>

HDLE handle;

UINT64 win_width;
UINT64 win_height;

bool exit_cm = false;

static CmEventQueue events;

UINT64 ctrlmenu_clock_ns()
{
    struct timespec now = {};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (UINT64)now.tv_sec * 1000000000ULL + now.tv_nsec;
}

void ctrlmenu_MessagePrcor(UINT64 type, UINT64 high, UINT64 low)
{
    if (type != MSG_LBUTTON && type != MSG_ROLLER && type != MSG_CRL && type != MSG_RESIZE &&
        type != MSG_CHAR && type != MSG_SPCHAR) return;
    CmEvent event = {type, high, low, ctrlmenu_clock_ns()};
    while (!events.push(event)) xapi_Sleep(1);
}

static void process_event(UINT64 Type, UINT64 hData, UINT64 lData, UINT64 timestamp)
{
    if (Type != MSG_RESIZE && (cm_account_stale_event(timestamp) || cm_wifi_stale_event(timestamp))) return;
    if (cm_wifi_modal_event(Type, hData, lData)) return;
    if (cm_account_event(Type, hData, lData)) return;
    if (dont_refresh)
    {
        if (Type == MSG_CRL && hData == 114514) delete_input_box(false);
        else if (Type == MSG_CRL && hData == 114515) delete_input_box(true);
        return;
    }
    switch (Type)
    {
    case MSG_LBUTTON:
        process_left_key(hData, lData);
        break;
    case MSG_ROLLER:
        ctrlmenu_settings_scroll((int)hData);
        break;
    case MSG_RESIZE:
        win_width = hData;
        win_height = lData;
        draw_background();
        break;
    case MSG_CRL:
        if (cindex == 3 && ctrlmenu_settings_handle_control(hData, lData)) break;
        if (hData <= 1999) { change_setting_apps(hData); }
        else if (hData == 2001) { change_clock_hour_offset(+1); }
        else if (hData == 2002) { change_clock_hour_offset(-1); }
        else if (hData == 3000) { change_setting_background(); }
        else if (hData == 5000) { change_settings_language(XJ380_LANGUAGE_ZH_CN); }
        else if (hData == 5001) { change_settings_language(XJ380_LANGUAGE_EN_US); }
        else if (hData == 114514) { delete_input_box(false); }
        else if (hData == 114515) { delete_input_box(true); }
        break;
    }
    return;
}

static int ctrlmenu_main_impl(int argc, char *argv[], char *envp[])
{
    (void)envp;

    if (argc == 1 && argv && argv[0])
    {
        if (strcmp(argv[0], "shortdock-open-settings") == 0)
        {
            cindex = 3;
        }
        else if (strcmp(argv[0], "shortdock-open-about") == 0)
        {
            xapi_Run((char *)"/apps/system/xjver/xjver.elf");
            return 0;
        }
        else if (strcmp(argv[0], "shortdock-open-graphics") == 0)
        {
            cindex = 3;
            setting_cindex = 3;
        }
    }

    XWINDOW Winfo;
    Winfo.title = (char *)xj380_tr_key_lang(xj380_read_language(), "ctrlmenu.ui.control_center");
    Winfo.sets  = XWIN_FULL_SCR;
    handle = 0;
    for (int attempt = 0; attempt < 20 && handle == 0; attempt++)
    {
        xapi_CreateWindow(&handle, &Winfo);
        if (handle == 0) xapi_Sleep(50);
    }
    if (handle == 0) return 1;

    xapi_GetWindowSize(handle, &win_width, &win_height);
    if (win_width == 0 || win_height == 0)
    {
        xapi_CloseWindow(handle);
        handle = 0;
        return 1;
    }
    ctrlmenu_settings_init();
    SetMsgPrcor(handle, ctrlmenu_MessagePrcor);

    draw_background();
    TimeType initial_time;
    xapi_GetTimeX(&initial_time);
    int old_min = initial_time.tm_min;
    UINT64 next_clock_check = 0;

    while (!exit_cm)
    {
        CmEvent event;
        // Bound each batch so continuous input cannot starve presentation.
        for (unsigned i = 0; i < CmEventQueue::Capacity && !exit_cm && events.pop(&event); ++i)
            process_event(event.type, event.high, event.low, event.timestamp);
        UINT64 now = ctrlmenu_clock_ns();
        cm_account_tick(now);
        if (cm_wifi_tick(now, ctrlmenu_settings_network_visible())) ctrlmenu_settings_prepare_data(true);
        if (now >= next_clock_check)
        {
            next_clock_check = now + 1000000000ULL;
            TimeType tm;
            xapi_GetTimeX(&tm);
            if (tm.tm_min != old_min)
            {
                draw_background_time();
                if (cindex == 3 && setting_cindex == 5) draw_background_body();
                old_min = tm.tm_min;
            }
        }
        if (!exit_cm) ctrlmenu_render_pending();
        xapi_Sleep(1);
    }
    cm_wifi_modal_close();
    cm_account_close();
    return 0;
}

extern "C" int ctrlmenu_main_cpp(int argc, char *argv[], char *envp[]) asm("_Z4mainiPPcS0_");
extern "C" int ctrlmenu_main_cpp(int argc, char *argv[], char *envp[])
{
    return ctrlmenu_main_impl(argc, argv, envp);
}
