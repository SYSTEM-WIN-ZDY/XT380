// Test-only linker wrapper: observe the real trusted queue without changing
// its admission, priority, payload or rendering. Never included in the image build.
#include <proto.hpp>
#include <xhighlight.h>
#include <krlibc.h>

int settings_notice_real(uint32_t style, const char *text) asm("__real__Z21highlight_notice_postjPKc");
int settings_notice_wrap(uint32_t style, const char *text) asm("__wrap__Z21highlight_notice_postjPKc");

int settings_notice_wrap(uint32_t style, const char *text)
{
    int result = settings_notice_real(style, text);
    if (text && !strncmp(text, "系统设置被", strlen("系统设置被")))
        write_serial_fmt("SETTINGS_ALERT_AUDIT style=%u result=%d text=%s\n", style, result, text);
    return result;
}
