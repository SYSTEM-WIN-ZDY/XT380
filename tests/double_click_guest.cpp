// Native input regression. The host drives real PS/2 clicks in a disposable image.
#include <libsys.h>
#include <xguiapi.h>

using Word                               = unsigned long long;
static constexpr Word set_input_settings = 128956723895689213ULL;
static unsigned       phase, seen, failures, acknowledged;
static Word           first_capture, first_delivery, first_sequence;

static long call(Word number, Word a = 0, Word b = 0, Word c = 0, Word d = 0, Word e = 0, Word f = 0)
{
    register Word fourth asm("r10") = d;
    register Word fifth asm("r8")   = e;
    register Word sixth asm("r9")   = f;
    asm volatile("syscall"
                 : "+a"(number)
                 : "D"(a), "S"(b), "d"(c), "r"(fourth), "r"(fifth), "r"(sixth)
                 : "rcx", "r11", "cc", "memory");
    return long(number);
}

static void text(const char *value)
{
    call(XAPI_OUTPUT_SERIAL, Word(value));
}

static void message(Word type, Word high, Word low) __attribute__((force_align_arg_pointer));
static void message(Word type, Word high, Word low)
{
    Word captured = 0, sequence = 0;
    bool timed = xapi_DecodePointerMessage(&type, &high, &low, &captured, &sequence);
    if (type == MSG_KEYDOWN)
    {
        __atomic_add_fetch(&acknowledged, 1U, __ATOMIC_RELEASE);
        return;
    }
    if (type != MSG_LBUTTON) return;
    unsigned current = __atomic_load_n(&phase, __ATOMIC_ACQUIRE);
    if (current > 2) return;
    unsigned count = __atomic_load_n(&seen, __ATOMIC_ACQUIRE);
    if ((current == 0 && timed) || (current != 0 && !timed)) __atomic_add_fetch(&failures, 1U, __ATOMIC_RELEASE);
    if (current && count == 0)
    {
        first_capture  = captured;
        first_sequence = sequence;
        first_delivery = Word(call(XAPI_GET_TIME_NANO));
        // Delay only the user's message thread. IRQs and native input keep
        // queueing physical reports while the main thread can still paint.
        call(XAPI_SLEEP, 1800);
    }
    else if (current && count == 1)
    {
        Word delivered    = Word(call(XAPI_GET_TIME_NANO));
        bool in_order     = captured >= first_capture && sequence > first_sequence;
        bool double_click = in_order && captured - first_capture < 1000000000ULL;
        if (!in_order || double_click != (current == 1) || delivered < first_delivery ||
            delivered - first_delivery < 1000000000ULL)
            __atomic_add_fetch(&failures, 1U, __ATOMIC_RELEASE);
    }
    else if (current && count > 1)
        __atomic_add_fetch(&failures, 1U, __ATOMIC_RELEASE);
    __atomic_store_n(&seen, count + 1, __ATOMIC_RELEASE);
}

static bool wait_count(unsigned count)
{
    for (unsigned i = 0; i < 1000; ++i)
    {
        if (__atomic_load_n(&seen, __ATOMIC_ACQUIRE) >= count) return true;
        call(XAPI_SLEEP, 20);
    }
    return false;
}

static bool caption_case(HDLE window, const char *ready, bool maximized)
{
    __atomic_store_n(&acknowledged, 0U, __ATOMIC_RELEASE);
    text(ready);
    for (unsigned i = 0; i < 1000 && !__atomic_load_n(&acknowledged, __ATOMIC_ACQUIRE); ++i)
        call(XAPI_SLEEP, 20);
    Word width = 0, height = 0;
    bool sized = call(XAPI_GET_WIN_SZIE, window, Word(&width), Word(&height)) > 0 && width && height;
    return __atomic_load_n(&acknowledged, __ATOMIC_ACQUIRE) && sized && ((width != 400 || height != 220) == maximized);
}

extern "C" [[noreturn]] __attribute__((force_align_arg_pointer)) void _start()
{
    HDLE    window      = 0;
    XWINDOW description = {400, 220, const_cast<char *>("Double-click input regression"),
                           uint8_t(XWIN_NORMAL | XWIN_SUPPORT_RESIZEABLE)};
    bool    passed      = call(XAPI_CREATE_WINDOW, Word(&window), Word(&description)) > 0 && window &&
                  call(XAPI_SET_MSH_PROCOR, window, Word(message)) > 0;
    // Set runtime defaults in this test guest, without changing saved settings.
    call(set_input_settings, 0, 30, 500, 1000, 100, 1000);
    if (passed)
    {
        text("DOUBLE_CLICK_READY legacy\n");
        passed = wait_count(1) && !__atomic_load_n(&failures, __ATOMIC_ACQUIRE);
    }
    if (passed)
    {
        __atomic_store_n(&seen, 0U, __ATOMIC_RELEASE);
        __atomic_store_n(&phase, 1U, __ATOMIC_RELEASE);
        passed = call(XAPI_SET_MSH_PROCOR, window, Word(message), XAPI_MSG_TIMED_POINTER) > 0;
        text("DOUBLE_CLICK_READY delayed-fast\n");
        passed = passed && wait_count(2) && !__atomic_load_n(&failures, __ATOMIC_ACQUIRE);
    }
    if (passed)
    {
        text("DOUBLE_CLICK_PASS delayed-fast\n");
        __atomic_store_n(&seen, 0U, __ATOMIC_RELEASE);
        __atomic_store_n(&phase, 2U, __ATOMIC_RELEASE);
        text("DOUBLE_CLICK_READY delayed-slow\n");
        passed = wait_count(2) && !__atomic_load_n(&failures, __ATOMIC_ACQUIRE);
    }
    if (passed)
    {
        text("DOUBLE_CLICK_PASS delayed-slow\n");
        __atomic_store_n(&phase, 3U, __ATOMIC_RELEASE);
        passed = caption_case(window, "DOUBLE_CLICK_READY caption-single\n", false) &&
                 caption_case(window, "DOUBLE_CLICK_READY caption-double\n", true) &&
                 caption_case(window, "DOUBLE_CLICK_READY caption-restore\n", false);
    }
    text(passed ? "DOUBLE_CLICK_PASS all\n" : "DOUBLE_CLICK_FAIL\n");
    call(XAPI_SLEEP, 500);
    call(162); // sync before shutting down this disposable guest.
    call(XAPI_POWER_ACTION, XPOWER_SHUTDOWN);
    call(SYS_EXIT_GROUP, passed ? 0 : 1);
    for (;;)
        asm volatile("pause");
}
