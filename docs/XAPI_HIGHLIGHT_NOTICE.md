# Highlight notices / 重点栏

Include `xapi.h`, `xguiapi.h`, or the standalone C/C++ header `xhighlight.h`:

```c
int result = xapi_HighlightNotice(XHIGHLIGHT_SUCCESS, "操作已完成");
```

`xapi_HighlightNotice(style, text)` uses syscall 7491 and returns 0 when the
request has been copied and queued, or a negative errno. It requires no window,
callback or animation handle. Accepted notices survive application exit.
The kernel entry point is `highlight_notice_post(style, text)` from
`highlight_notice.h`; kernel modules may call the exported symbol. Both entry
points are for normal thread context, outside spin locks and interrupt handlers.

| Macro | Number | Meaning | Allowed users | Hold |
| --- | --- | --- | --- | --- |
| `XHIGHLIGHT_IMPORTANT` | 1 | A / 重点 / blue | All | 5s |
| `XHIGHLIGHT_REMINDER` | 2 | B / 提醒 / yellow | All | 5s |
| `XHIGHLIGHT_ALERT` | 3 | C / 告警 / orange | Root/System | 5s |
| `XHIGHLIGHT_WARNING` | 4 | D / 警告 / red | Root/System | 10s |
| `XHIGHLIGHT_SUCCESS` | 5 | E / 成功 / green | All | 5s |

Root/System and trusted kernel submissions are class X. Admin, Visitor and Custom
are class Z. Admin's existing UID 0 mapping does not grant C/D access. User types
and priorities are captured at submission; applications cannot supply either.

The seven priority queues are D, C, B/X, B/Z, A/X, A/Z, E. Each preserves request
order, with no X/Z distinction for E. Only D interrupts an unfinished lower
priority notice; it never interrupts another D. The interrupted request keeps
its original sequence and returns ahead of newer requests at its priority.
Its next playback restarts the entire entrance, hold and exit. The outgoing
visual finishes smoothly within 750ms before the oldest D starts. A notice
already complete on that frame is retired rather than replayed.

The background expands from a centered vertical line for 500ms using cubic
ease-out. Text then fades in for 250ms. The full hold starts after fade-in;
text fades out for 250ms, then the background contracts for 500ms using the
reversed entrance samples. Total uninterrupted durations are 6.5s and 11.5s.
All stages use the existing monotonic graphics frame clock and fixed-point
animation core. Each integer width keeps the screen's parity for exact centering.

The 24px bar sits at y=40, 16px below the current 24px shortcut bar. It uses
the exact background/endcap RGB values in `art-design/重点栏.png`, 3px endcaps,
12px text padding and white system-font text. Width follows glyph measurements;
long text is fitted with `...` at UTF-8 scalar boundaries and at least 32px
horizontal screen margins. The font renderer's own line-size limit also caps
the bar on unusually wide screens.

Text is a NUL-terminated UTF-8 string of at most `XHIGHLIGHT_TEXT_MAX` (1024)
bytes, excluding NUL. Empty/invalid UTF-8 strings and unknown styles return
`-EINVAL`; inaccessible pointers return `-EFAULT`, excessive byte lengths
`-ENAMETOOLONG`, and forbidden styles `-EPERM`. ASCII control characters are
converted to spaces for single-line presentation. Allocation failure returns
`-ENOMEM`; an unavailable graphics backend returns `-ENODEV`.

There are 128 outstanding slots, counting pending and active requests. Normal
submissions can use the first 112; 16 further slots are reserved for D. A full
queue returns `-EAGAIN` without replacing any accepted request. Requeue uses the
original request and capacity slot. A session change during copying also returns
`-EAGAIN` so callers may retry. Successful login clears old-session application
requests; trusted kernel requests remain. No process or user-memory pointer is
retained by accepted requests.

The renderer contributes its cached glyph mask and background to the existing
`dock_ct_sheet` snapshot after the sheet manager lock is released. There is no
additional sheet, z-order or input target. Dock drawing buffers and hit testing
remain owned by the Dock; clearing/redrawing the Dock cannot erase a notice,
and hiding the notice exposes current Dock content. Screenshots of composed
frames include the notice. Refreshes cover the union of old/new rectangles.

Playback waits for the desktop and Dock. If they become unavailable or a login/
fullscreen screen hides them, the current request returns to its queue and
restarts after desktop visibility returns. Font allocation failures retain the
request and retry later. Waiting and invisible time never consume its hold.

`/apps/highlight-demo/highlight-demo.elf` opens a keyboard-driven demo. Pass `A` through `E`
and an optional quoted message to submit once without a window, or pass
`--sequence` to exercise priority, warning preemption and application-exit
lifetime. C/D tests require a Root/System process; ordinary desktop Admin
processes must receive `-EPERM`.

Host regression tests execute the production queue, user-copy boundary, real
syscall case, animation core, timeline and painter under AddressSanitizer and
UndefinedBehaviorSanitizer:

```sh
python3 -m unittest discover -s tests -p 'test_highlight_notice.py' -v
```

Build with the canonical Ninja generator and validate real fonts, transparency,
Dock repainting, login and repeated application launches in QEMU.
