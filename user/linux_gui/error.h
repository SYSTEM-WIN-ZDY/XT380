// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <x3api.h>
#include <xj380_i18n.h>
#include <libsys.h>

namespace linuxgui
{
static bool close_error;

static void error_event(UINT64 type, UINT64, UINT64)
{
    if (type == MSG_CLOSE) __atomic_store_n(&close_error, true, __ATOMIC_RELEASE);
}

inline int failure(const char *key, const char *fallback)
{
    int language = xj380_read_language();
    char *title = const_cast<char *>(xapi_Translate(language, "linux_gui.title", "Linux application"));
    char *text = const_cast<char *>(xapi_Translate(language, key, fallback));
    XWINDOW description = {640, 120, title, XWIN_NORMAL | XWIN_CLIENT_CLOSE_REQUEST};
    HDLE window = 0;
    xapi_CreateWindow(&window, &description);
    if (!window) return 1;
    close_error = false;
    SetMsgPrcor(window, error_event);
    xapi_DrawRect(window, 0, 0, 639, 119, 0xffffffff, true);
    xapi_DrawMonoTextTop(window, 20, 38, text, 0x222222ff);
    xapi_RefreshWindow(window);
    while (!__atomic_load_n(&close_error, __ATOMIC_ACQUIRE)) xapi_Sleep(20);
    xapi_CloseWindow(window);
    return 1;
}
} // namespace linuxgui
