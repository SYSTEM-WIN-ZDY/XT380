#include <screen_capture.h>
#include <highlight_notice.h>
#include <errno.h>
#include <ime_utf8.h>
#include <krlibc.h>
#include <proto.hpp>
#include <stdio.h>
#include <user/i18n.h>
#include <user/ui_language.h>

int screen_capture_post_notice()
{
    tcb_t task = get_current_task();
    if (!task || !task->parent_group) return -ESRCH;
    pcb_t process = task->parent_group;
    char name[sizeof(process->name)];
    memcpy(name, process->name, sizeof(name));
    name[sizeof(name) - 1] = '\0';
    int language = ui_language_snapshot();
    const char *display_name = !name[0] || !ime_utf8_valid(name, sizeof(name)) ?
                              xj380_translate(language, "system_notices.application", NULL) : name;
    char message[192];
    snprintf(message, sizeof(message), xj380_translate(language, "system_notices.screen_capture", NULL), display_name,
             (unsigned long long)process->pid);
    // Queue admission is part of capture authorization: no silent capture if
    // the notice backend is unavailable or its queue cannot accept the ALERT.
    return highlight_notice_post(XHIGHLIGHT_ALERT, message);
}
