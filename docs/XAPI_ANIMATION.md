# XAPI GUI animation

XAPI animations use the graphics module's frame clock. The engine lives in
`graphics/animation/`; XAPI supplies the user-memory boundary and small syscall
wrappers. The engine advances all animations from one monotonic timestamp,
uses fixed-point interpolation, and submits window damage to the existing
compositor. It creates no thread for an individual animation.

## ABI and targets

Include `xguiapi.h`, `xapi.h`, or the standalone `xanimation.h`. The standalone
header has no dependency on the kernel's graphics structures or hosted libc.
Its mirrored copies in `include/` and `user/xapi/include/` must remain identical.

| Function | Syscall | Number |
| --- | --- | --- |
| `xapi_AnimationStart(description, handle)` | `XAPI_ANIMATION_START` | 7487 |
| `xapi_AnimationControl(handle, operation)` | `XAPI_ANIMATION_CONTROL` | 7488 |
| `xapi_AnimationQuery(handle, snapshot)` | `XAPI_ANIMATION_QUERY` | 7489 |
| `xapi_AnimationRelease(handle)` | `XAPI_ANIMATION_RELEASE` | 7490 |

Every function returns zero on success or a negative errno. Initialize the
entire description to zero, then set `size = sizeof(XAnimDesc)` and
`version = XANIM_ABI_VERSION`. Query requires an output snapshot whose `size`
and `version` are initialized in the same way. V1 descriptions are 128 bytes,
snapshots are 80 bytes, and animation handles are 64-bit process-owned values.
The module copies descriptions during Start and retains no user pointer.

| Target | Values and behavior |
| --- | --- |
| `XANIM_TARGET_WINDOW_POSITION` | Exactly two signed pixel values: X and Y of the outer window frame's top-left corner in screen coordinates. Both axes are committed together. Normal and frameless windows are supported; maximized windows reject this target. |
| `XANIM_TARGET_VALUE` | One to four signed 32-bit values. The application chooses the scale and draws the result, for example 0..1000 for a progress bar. All values share one clock and curve. |

Every target is attached to an existing window owned by the calling process.
Window-position coordinates are screen coordinates; drawing calls continue to
use window-content coordinates. Negative positions can intentionally move a
window partly or entirely offscreen. Positions that would overflow the existing
signed geometry arithmetic are rejected.

`duration_ms` and `delay_ms` are each limited to `XANIM_MAX_TIME_MS` (86,400,000ms,
24 hours). Duration zero applies the exact endpoint when the delay ends.
`elapsed_ms` in a snapshot excludes the delay and paused time, and is capped
at the duration. The engine skips obsolete intermediate frames when rendering
is delayed; elapsed time determines the result rather than a frame counter.

`XANIM_FROM_CURRENT` is available only for window positions. It captures the
position when graphics activates the request, so a transition can start from
the current window location without an application-side position query. With
explicit starts, use `from[0]`/`from[1]` and omit this flag. Unused value slots,
reserved fields, and the V1 curve parameters must all be zero.

## Curves

| Curve ID | Normalized progress `p` from time progress `t` |
| --- | --- |
| `XANIM_LINEAR` | `p = t` |
| `XANIM_EASE_OUT_CUBIC` | `p = 1 - (1 - t)^3` |

Each current value is `from + (to - from) * p`. At half the duration, a 0..200
track produces 100 with linear interpolation and 175 with cubic ease-out.
`snapshot.progress` is the **linear time progress**, in Q16 units from 0 through
`XANIM_PROGRESS_ONE` (65,536). Use `snapshot.values` for the already-eased result.
The engine applies exact endpoints and handles decreasing/negative tracks with
64-bit intermediate arithmetic.

Curve evaluation is selected through the `curve_definitions` table in
`graphics/animation/core.cpp`. Adding a built-in curve requires a new public ID,
an evaluator, a parameter validator and their table entry; timeline and target
adapters remain independent of that choice. Evaluators receive the curve record
so parameterized curves can consume `XAnimCurve.params`, which reserves four signed slots for
future parameterized curves. V1 accepts only the two listed IDs with zero
parameters; unsupported IDs or parameters return `-EINVAL`.

Internally, eased progress is signed Q16. Interpolation preserves negative
progress and overshoot for future back/elastic curves, saturating only the
result to the property's 32-bit representation. The public time-progress field
remains normalized; target adapters can impose narrower legal property ranges.

## Notifications and rendering

For automatic updates, first register the window's existing message procedure
with `SetMsgPrcor`, then set `XANIM_NOTIFY` in the description. Start rejects
notification requests without a usable message procedure and channel.

The existing user-mode window message thread receives `MSG_ANIMATION` (17).
Window message IDs share one namespace: clipboard uses `MSG_EDIT` (18) and
`MSG_PASTE` (19). An animation notification carries:

- `hData` is the animation handle.
- `lData` is the description's unchanged application-defined `tag`.

On receipt, call `xapi_AnimationQuery` to read the latest complete snapshot.
A successful Query acknowledges the corresponding coalesced notification.
Snapshots may have advanced beyond the frame that originally queued the
message. Inspect `snapshot.state` to detect completion or cancellation; do not
count notifications or assume that every frame generates one. A slow consumer
does not block the compositor, and a full channel is retried on later frames.

The window's message pipe is an internal channel. Do not close, repurpose or
share its descriptors. The animation remembers the channel's pipe inode and
rejects delivery if the descriptor numbers now identify a different pipe.
An animation still advances if delivery fails; Query remains available.

Window-position animations update geometry and enqueue old/new damage
automatically. Value animations only produce values. Their application message
handler must erase the previous drawing, paint the current representation, and
call `xapi_RefreshWindow` to submit the accumulated dirty bounds. This includes
normal-window frame offsets automatically. `xapi_RefreshPartWindow` instead
expects sheet-relative, half-open bounds, while drawing uses client-relative
coordinates. Already drawn shapes do not become independent retained objects.

Applications can omit `XANIM_NOTIFY` and query snapshots from their existing
event or redraw loop instead. Query does not advance time or render a frame.
Serialize application drawing and animation controls with the application's
other UI activity when it has more than one drawing thread.

## C and C++ example

The following application body uses APIs available in both C11 and C++11. It
starts a 300ms ease-out window movement and a simultaneous linear progress-bar
animation. The message handler queries the animation passed in `hData`, so it
does not race a separately maintained global animation-handle variable.

```c
#include "stdbool.h"
#include "xguiapi.h"
#include "xtuiapi.h"

static HDLE demo_window;

enum { TAG_MOVE = 1, TAG_PROGRESS = 2 };

static void paint_progress(XAnimI32 value)
{
    UINT32 end = 20U + (UINT32)value * 280U / 1000U;
    xapi_DrawRect(demo_window, 20, 20, 299, 36, 0xe8e8e8ffU, true);
    if (end > 20)
    {
        xapi_DrawRect(demo_window, 20, 20, end - 1, 36, 0x4080ffffU, true);
    }
    xapi_RefreshWindow(demo_window);
}

static void demo_message(UINT64 type, UINT64 hData, UINT64 lData)
{
    XAnimSnapshot snapshot = {0};
    (void)lData;
    if (type != MSG_ANIMATION) return;
    snapshot.size = sizeof(snapshot);
    snapshot.version = XANIM_ABI_VERSION;
    if (xapi_AnimationQuery((XAnimHandle)hData, &snapshot) < 0) return;

    if (snapshot.tag == TAG_PROGRESS) paint_progress(snapshot.values[0]);
    if (snapshot.state == XANIM_COMPLETED || snapshot.state == XANIM_CANCELLED)
    {
        xapi_AnimationRelease(snapshot.handle);
    }
}

static XAnimResult start_movement(void)
{
    XAnimDesc description = {0};
    XAnimHandle handle = 0;
    description.size = sizeof(description);
    description.version = XANIM_ABI_VERSION;
    description.target = XANIM_TARGET_WINDOW_POSITION;
    description.flags = XANIM_FROM_CURRENT | XANIM_NOTIFY;
    description.window = demo_window;
    description.tag = TAG_MOVE;
    description.duration_ms = 300;
    description.curve.id = XANIM_EASE_OUT_CUBIC;
    description.value_count = 2;
    description.to[0] = 100;
    description.to[1] = 80;
    return xapi_AnimationStart(&description, &handle);
}

static XAnimResult start_progress(void)
{
    XAnimDesc description = {0};
    XAnimHandle handle = 0;
    description.size = sizeof(description);
    description.version = XANIM_ABI_VERSION;
    description.target = XANIM_TARGET_VALUE;
    description.flags = XANIM_NOTIFY;
    description.window = demo_window;
    description.tag = TAG_PROGRESS;
    description.duration_ms = 1200;
    description.curve.id = XANIM_LINEAR;
    description.value_count = 1;
    description.from[0] = 0;
    description.to[0] = 1000;
    return xapi_AnimationStart(&description, &handle);
}

int main(int argc, char **argv, char **envp)
{
    XWINDOW configuration = {0};
    (void)argc;
    (void)argv;
    (void)envp;
    configuration.width = 320;
    configuration.height = 80;
    configuration.title = (char *)"XAPI animation";
    configuration.sets = XWIN_NORMAL;
    xapi_CreateWindow(&demo_window, &configuration);
    if (!demo_window) return 1;
    SetMsgPrcor(demo_window, demo_message);
    paint_progress(0);
    if (start_movement() < 0 || start_progress() < 0)
    {
        xapi_CloseWindow(demo_window);
        return 1;
    }
    for (;;) xapi_Sleep(1000);
}
```

This body links through the normal GUI XAPI startup and runtime objects. Its
main thread sleeps while the existing message thread handles notifications.
The sample's terminal handler releases each record. In a larger application,
store the returned handles when subsequent controls are needed, and route
terminal cleanup through the same owner of those handles.

## Control and resource lifetime

| Operation | Behavior |
| --- | --- |
| `XANIM_PAUSE` | Holds elapsed time, including any partially elapsed delay. |
| `XANIM_RESUME` | Continues with the remaining delay/duration; does not restart. |
| `XANIM_CANCEL` | Cancels while retaining the last published value/position. |
| `XANIM_FINISH` | Applies the exact endpoint on the next graphics frame. |
| `xapi_AnimationRelease` | Cancels if active, removes the resource record and invalidates its handle. |

Start reserves a `XANIM_PENDING` record. Graphics transitions it to
`XANIM_RUNNING`, or keeps it pending during a delay. A paused record reports
`XANIM_PAUSED`. `XANIM_COMPLETED` and `XANIM_CANCELLED` are terminal; further
valid controls on them succeed without changing the terminal result. Control
effects on pixels are visible on a subsequent frame, and Query reports the
latest published snapshot.

A newer position animation takes over the same window's position track. With
`XANIM_FROM_CURRENT`, takeover starts from the old animation's current sampled
position. Independent value animations can run concurrently on the same window.
Beginning manual window manipulation cancels the position animation so it does
not fight the pointer or a window-manager geometry change.

The current module provides **256 animation resource records system-wide**.
Completed and cancelled records still occupy a slot until Release. The limit
applies to animation resources, not application creation or window launching.
Release records when finished, including when polling without notifications.
Handle zero, released handles and handles owned by another process are not
usable for control/query/release. Do not pass handles across processes.

Closing a target window cancels its animations; their terminal snapshots remain
queryable by the owning process until Release. No final message is promised
after that window has been destroyed. Process exit reclaims all its records.
Already queued messages may refer to a record that has since been released;
ignore a failed Query in the message handler, as the example does.

Common failures include `-EINVAL` for invalid ABI fields, target/curve/flag
combinations or missing notification registration, `-EFAULT` for inaccessible
user buffers, `-ENOENT` for missing/released resources, `-EPERM` for a window
owned by another process, `-EBUSY` for position animation of a maximized window,
`-ERANGE` for unsafe position arithmetic, and `-ENOSPC` when all records are
occupied. Preserve the signed `XAnimResult` when checking errors.

## Extension and validation

The image includes `/apps/animation-demo/animation-demo.elf`. Launch it to compare a blue
linear bar and green cubic ease-out bar over the same 1,200ms interval. Click
the window to replay, or press M to animate its position from the current
location. The application's main loop owns rendering and handles; its existing
message thread only records input and notification delivery.

Run `/apps/animation-demo/animation-demo.elf --smoke` for a finite GUI regression. It checks
that ease-out leads linear interpolation near the middle, both tracks reach
their exact endpoint, and animation messages reach the user-mode message
thread. It also exercises window movement, pause/resume, finish, cancel,
window-close cleanup and stale-handle rejection. The serial log records
`ANIMATION_SMOKE VALUES PASS`, `ANIMATION_SMOKE CONTROLS PASS`,
`ANIMATION_SMOKE CLOSE PASS`, and finally `ANIMATION_SMOKE PASS`; a failure
prints `ANIMATION_SMOKE FAIL` with its step and returns nonzero.

Opacity, scale and continuously changing window sizes require future target
adapters; they are not accepted V1 target values. In particular, resizing a
window currently allocates buffers and redraws its frame, so a future size
adapter must address buffer reuse rather than invoking that path every frame.
New property targets can reuse the existing timeline and curve table.

Host regression tests execute the production core, notification writer, manager
and ABI wrappers with simulated clocks, graphics, user memory and pipe state.
Run the animation tests, regenerate Ninja and build before runtime validation:

```sh
python3 -B -m unittest discover -s tests -p 'test_animation*.py' -v
python3 tools/gen_ninja.py --out build.ninja
ninja -f build.ninja all
```

QEMU validation should cover GUI login, normal application launches, both curves,
simultaneous animations, takeover, pause/resume, window dragging, and closing a
window or process during an animation. A successful build or host test cannot
establish those visual and runtime properties.
