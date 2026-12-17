#include "include/xguiapi.h"
#include "include/errno.h"
#include "include/string.h"

extern "C" INT64 xapi_SetDropDownItems(XPaintControl *control, const char *const *options, UINT32 count, INT32 selected)
{
    if (!control || !options || !count || count > XPAINT_DROPDOWN_MAX_ITEMS || selected < -1 ||
        selected >= (INT32)count) return -EINVAL;
    // Validate into a local buffer so an invalid update leaves the control intact.
    char labels[sizeof(control->text)];
    size_t used = 0;
    for (UINT32 i = 0; i < count; ++i)
    {
        if (!options[i] || !options[i][0]) return -EINVAL;
        if (i) labels[used++] = '\n';
        for (const char *p = options[i]; *p; ++p)
        {
            if (*p == '\n' || *p == '\r') return -EINVAL;
            if (used >= sizeof(labels) - 1) return -ENOSPC;
            labels[used++] = *p;
        }
    }
    labels[used] = '\0';
    memcpy(control->text, labels, used + 1);
    control->type = XPAINT_DROPDOWN;
    control->flags = 0;
    control->value = selected;
    control->extent = count;
    return 0;
}
