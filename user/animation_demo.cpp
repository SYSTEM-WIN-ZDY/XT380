#include <xj380_i18n.h>
#include <stdbool.h>
#include <string.h>
#include <xguiapi.h>
#include <xtuiapi.h>

namespace
{
static int g_language;
static const char *tr(const char *key, const char *fallback)
{
    return xapi_Translate(g_language, key, fallback);
}


struct AnimationPair
{
    XAnimHandle linear;
    XAnimHandle ease_out;
};

static HDLE demo_window;
static unsigned int notification_count;
static bool replay_requested;
static bool movement_requested;
static UINT64 smoke_deadline_ns;

static void receive_message(UINT64 type, UINT64, UINT64 low)
{
    // The message thread only publishes input. The main thread owns drawing
    // and animation handles, so completion cannot race handle publication.
    if (type == MSG_ANIMATION) __atomic_add_fetch(&notification_count, 1U, __ATOMIC_RELAXED);
    else if (type == MSG_LBUTTON) __atomic_store_n(&replay_requested, true, __ATOMIC_RELEASE);
    else if (type == MSG_CHAR && ((low & 0xffU) == 'm' || (low & 0xffU) == 'M'))
        __atomic_store_n(&movement_requested, true, __ATOMIC_RELEASE);
}

static void serial(const char *message)
{
    xapi_OutputSerial((char *)message);
}

static bool terminal(XAnimU32 state)
{
    return state == XANIM_COMPLETED || state == XANIM_CANCELLED;
}

static bool smoke_time_expired()
{
    return smoke_deadline_ns && xapi_GetTimeNano() >= smoke_deadline_ns;
}

static void release(XAnimHandle *handle)
{
    if (*handle) xapi_AnimationRelease(*handle);
    *handle = 0;
}

static bool query(XAnimHandle handle, XAnimSnapshot *snapshot)
{
    *snapshot = {};
    snapshot->size = sizeof(*snapshot);
    snapshot->version = XANIM_ABI_VERSION;
    return xapi_AnimationQuery(handle, snapshot) == 0;
}

static XAnimDesc description(XAnimU32 target, XAnimU64 tag, XAnimU64 duration_ms)
{
    XAnimDesc value = {};
    value.size = sizeof(value);
    value.version = XANIM_ABI_VERSION;
    value.target = target;
    value.window = demo_window;
    value.tag = tag;
    value.duration_ms = duration_ms;
    value.curve.id = XANIM_LINEAR;
    return value;
}

static bool start_pair(AnimationPair *pair)
{
    release(&pair->linear);
    release(&pair->ease_out);
    XAnimDesc value = description(XANIM_TARGET_VALUE, 1, 1200);
    value.flags = XANIM_NOTIFY;
    value.value_count = 1;
    value.to[0] = 300;
    if (xapi_AnimationStart(&value, &pair->linear) < 0) return false;
    value.tag = 2;
    value.curve.id = XANIM_EASE_OUT_CUBIC;
    if (xapi_AnimationStart(&value, &pair->ease_out) == 0) return true;
    release(&pair->linear);
    return false;
}

static bool start_movement(XAnimHandle *handle, int x, int y, XAnimU64 duration_ms)
{
    release(handle);
    XAnimDesc value = description(XANIM_TARGET_WINDOW_POSITION, 3, duration_ms);
    value.flags = XANIM_FROM_CURRENT;
    value.curve.id = XANIM_EASE_OUT_CUBIC;
    value.value_count = 2;
    value.to[0] = x;
    value.to[1] = y;
    return xapi_AnimationStart(&value, handle) == 0;
}

static void paint_bar(int y, int value, UINT32 color)
{
    if (value < 0) value = 0;
    if (value > 300) value = 300;
    // DrawRect includes both endpoints. Keep the bar exactly 300 by 24 pixels
    // and paint disjoint spans so composition cannot catch a cleared fill.
    if (value > 0)
        xapi_DrawRect(demo_window, 20, (UINT32)y, (UINT32)(19 + value), (UINT32)y + 23, color, true);
    if (value < 300)
        xapi_DrawRect(demo_window, (UINT32)(20 + value), (UINT32)y, 319, (UINT32)y + 23, 0xe8e8e8ffU, true);
}

static void paint_values(int linear, int ease_out)
{
    paint_bar(48, linear, 0x4080ffffU);
    paint_bar(108, ease_out, 0x30b080ffU);
    // Submit the tracked dirty bounds, which already include the window frame.
    // RefreshPartWindow takes sheet coordinates rather than drawing coordinates.
    xapi_RefreshWindow(demo_window);
}

static void paint_labels()
{
    xapi_DrawRect(demo_window, 0, 0, 419, 189, 0xffffffffU, true);
    xapi_DrawTextTop(demo_window, 20, 18, (char *)tr("animation_demo.linear", "Linear: 0 -> 300 in 1200 ms"), 11, 0x202020ffU);
    xapi_DrawTextTop(demo_window, 20, 78, (char *)tr("animation_demo.ease_out", "Ease out cubic: same distance and time"), 11, 0x202020ffU);
    xapi_DrawTextTop(demo_window, 20, 152, (char *)tr("animation_demo.instructions", "Click to replay. Press M to move the window."), 11, 0x404040ffU);
    paint_values(0, 0);
    xapi_RefreshWindow(demo_window);
}

static bool wait_for_state(XAnimHandle handle, XAnimU32 wanted, XAnimSnapshot *snapshot)
{
    for (unsigned int attempt = 0; attempt < 150; ++attempt)
    {
        if (smoke_time_expired()) return false;
        if (!query(handle, snapshot)) return false;
        if (snapshot->state == wanted) return true;
        if (terminal(snapshot->state)) return false;
        xapi_Sleep(20);
    }
    return false;
}

static bool smoke_failure(const char *reason)
{
    serial("ANIMATION_SMOKE FAIL ");
    serial(reason);
    serial("\n");
    return false;
}

static bool smoke_values()
{
    AnimationPair pair = {};
    if (!start_pair(&pair)) return smoke_failure("start values");
    bool midpoint = false, complete = false;
    for (unsigned int attempt = 0; attempt < 500; ++attempt)
    {
        if (smoke_time_expired()) break;
        XAnimSnapshot linear = {}, ease_out = {};
        if (!query(pair.linear, &linear) || !query(pair.ease_out, &ease_out))
        {
            release(&pair.linear);
            release(&pair.ease_out);
            return smoke_failure("query values");
        }
        paint_values(linear.values[0], ease_out.values[0]);
        if (linear.progress >= XANIM_PROGRESS_ONE / 4 && linear.progress <= XANIM_PROGRESS_ONE * 3 / 4 &&
            ease_out.values[0] > linear.values[0])
        {
            midpoint = true;
        }
        if (terminal(linear.state) && terminal(ease_out.state))
        {
            complete = linear.state == XANIM_COMPLETED && ease_out.state == XANIM_COMPLETED &&
                       linear.values[0] == 300 && ease_out.values[0] == 300;
            break;
        }
        xapi_Sleep(20);
    }
    release(&pair.linear);
    release(&pair.ease_out);
    if (!midpoint || !complete) return smoke_failure("curve midpoint or endpoint");
    if (!__atomic_load_n(&notification_count, __ATOMIC_RELAXED)) return smoke_failure("notification delivery");
    serial("ANIMATION_SMOKE VALUES PASS\n");
    return true;
}

static bool smoke_controls()
{
    XAnimHandle handle = 0;
    XAnimSnapshot snapshot = {};
    if (!start_movement(&handle, 100, 80, 2000) || !wait_for_state(handle, XANIM_RUNNING, &snapshot))
        return smoke_failure("start movement");
    if (xapi_AnimationControl(handle, XANIM_PAUSE) < 0 || !wait_for_state(handle, XANIM_PAUSED, &snapshot))
        return smoke_failure("pause");
    XAnimSnapshot paused = snapshot;
    xapi_Sleep(60);
    if (!query(handle, &snapshot) || snapshot.state != XANIM_PAUSED ||
        snapshot.elapsed_ms != paused.elapsed_ms || snapshot.values[0] != paused.values[0] ||
        snapshot.values[1] != paused.values[1])
        return smoke_failure("paused value changed");
    if (xapi_AnimationControl(handle, XANIM_RESUME) < 0 || !wait_for_state(handle, XANIM_RUNNING, &snapshot) ||
        xapi_AnimationControl(handle, XANIM_FINISH) < 0 || !wait_for_state(handle, XANIM_COMPLETED, &snapshot) ||
        snapshot.values[0] != 100 || snapshot.values[1] != 80)
        return smoke_failure("resume or finish");
    release(&handle);

    if (!start_movement(&handle, 180, 120, 2000) || !wait_for_state(handle, XANIM_RUNNING, &snapshot) ||
        xapi_AnimationControl(handle, XANIM_CANCEL) < 0 || !query(handle, &snapshot) ||
        snapshot.state != XANIM_CANCELLED)
        return smoke_failure("cancel");
    XAnimSnapshot cancelled = snapshot;
    xapi_Sleep(60);
    if (!query(handle, &snapshot) || snapshot.state != XANIM_CANCELLED ||
        snapshot.values[0] != cancelled.values[0] || snapshot.values[1] != cancelled.values[1])
        return smoke_failure("cancelled value changed");
    release(&handle);
    serial("ANIMATION_SMOKE CONTROLS PASS\n");
    return true;
}

static bool smoke_close()
{
    XAnimDesc value = description(XANIM_TARGET_VALUE, 4, 5000);
    value.value_count = 1;
    value.to[0] = 300;
    XAnimHandle handle = 0;
    if (xapi_AnimationStart(&value, &handle) < 0) return smoke_failure("start before close");
    xapi_CloseWindow(demo_window);
    demo_window = 0;
    XAnimSnapshot snapshot = {};
    if (!query(handle, &snapshot) || snapshot.state != XANIM_CANCELLED)
        return smoke_failure("window close cleanup");
    if (xapi_AnimationRelease(handle) < 0 || query(handle, &snapshot))
        return smoke_failure("released handle remained valid");
    serial("ANIMATION_SMOKE CLOSE PASS\n");
    return true;
}

static int run_interactive()
{
    AnimationPair pair = {};
    XAnimHandle movement = 0;
    int linear_value = 0, ease_out_value = 0;
    bool alternate_position = false;
    if (!start_pair(&pair)) return 1;
    while (true)
    {
        if (__atomic_exchange_n(&replay_requested, false, __ATOMIC_ACQ_REL) && !start_pair(&pair)) return 1;
        if (__atomic_exchange_n(&movement_requested, false, __ATOMIC_ACQ_REL))
        {
            alternate_position = !alternate_position;
            if (!start_movement(&movement, alternate_position ? 100 : 240, alternate_position ? 80 : 180, 500))
                return 1;
        }
        XAnimSnapshot snapshot = {};
        if (pair.linear && query(pair.linear, &snapshot))
        {
            linear_value = snapshot.values[0];
            if (terminal(snapshot.state)) release(&pair.linear);
        }
        if (pair.ease_out && query(pair.ease_out, &snapshot))
        {
            ease_out_value = snapshot.values[0];
            if (terminal(snapshot.state)) release(&pair.ease_out);
        }
        if (movement && query(movement, &snapshot) && terminal(snapshot.state)) release(&movement);
        paint_values(linear_value, ease_out_value);
        xapi_Sleep(20);
    }
}

} // namespace

extern "C" int main(int argc, char *argv[], char *envp[])
{
    (void)envp;
    g_language = xj380_read_language();
    bool smoke = false;
    for (int i = 0; i < argc; ++i)
    {
        if (argv && argv[i] && strcmp(argv[i], "--smoke") == 0) smoke = true;
    }
    if (smoke) serial("ANIMATION_SMOKE BEGIN\n");
    XWINDOW window = {420, 190, (char *)tr("animation_demo.title", "XAPI animation demo"), XWIN_NORMAL};
    xapi_CreateWindow(&demo_window, &window);
    if (!demo_window)
    {
        if (smoke) smoke_failure("create window");
        return 1;
    }
    SetMsgPrcor(demo_window, receive_message);
    paint_labels();
    if (!smoke) return run_interactive();
    smoke_deadline_ns = xapi_GetTimeNano() + 10000000000ULL;
    bool passed = smoke_values() && smoke_controls() && smoke_close();
    if (demo_window) xapi_CloseWindow(demo_window);
    if (passed) serial("ANIMATION_SMOKE PASS\n");
    return passed ? 0 : 1;
}
