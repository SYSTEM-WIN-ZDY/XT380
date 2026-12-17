# Screen capture and process privacy

Start `/apps/system/snippingtool/snippingtool.elf` with Win+Shift+S. Drag a rectangle to save
it, press Enter to save the full screen, or press Esc to cancel. `--fullscreen`
saves immediately without the selection overlay. Images are 24-bit BMP files
under `/users/<username>/desktop/screenshot-YYYYMMDD-HHMMSS.bmp`, with numeric
suffixes for existing names. Exclusive POSIX descriptor writes handle short and
interrupted writes and remove incomplete files on failure. The tool's save-result
notification is separate from the operating system's capture-access ALERT.

## Public ABI

| Function | Syscall macro | Number | Result |
| --- | --- | --- | --- |
| `xapi_CaptureScreen(buffer, pixel_capacity, width, height)` | `XAPI_CAPTURE_SCREEN` | 7473 | 0 or negative errno encoded as `UINT64` |
| `xapi_SetSecret()` | `XAPI_SET_SECRET` | 7486 | Signed `INT64`: 0 or negative errno |

7485 remains assigned to `XAPI_IME_USER_DATA`. Only the lowercase public
`xapi_SetSecret()` exists; callers must check its result before displaying
sensitive content.

`xapi_CaptureScreen(NULL, 0, &width, &height)` queries dimensions without reading
pixels. This remains available during protection and does not issue an ALERT.
For a pixel read, supply at least `width * height` tightly packed RGBA pixels.
Rows begin at the top left; alpha is 255. Width and height pointers are required
and receive the current dimensions, including on insufficient capacity. Cast
the existing `UINT64` return type to `INT64` when checking errors.

- `-EACCES`: at least one live process has enabled protection.
- `-ENOSPC`: insufficient pixel capacity; resize and retry.
- `-EAGAIN`: compositor busy, notice queue full, or notice session changed.
- `-ENODEV`: no composed screen or highlight backend is available.
- `-EINVAL`, `-EFAULT`, `-ENOMEM`: invalid dimensions/arithmetic, inaccessible
  user memory, or allocation failure.

## Kernel-originated ALERT

Actual pixel reads call the kernel helper `screen_capture_post_notice()`, which
uses `highlight_notice_post(XHIGHLIGHT_ALERT, ...)` with the calling process's
name and PID. It submits as trusted kernel class X even when the caller is an
ordinary desktop application that cannot itself submit ALERT notices. No
application-side notification call or opt-out is involved.

The full-screen API queues the ALERT after obtaining a stable snapshot and
before copying pixels to user memory. Queue failure denies delivery; a request
rejected before a snapshot does not issue a false success notice. An invalid
destination can still produce an ALERT because screen access was attempted.
`/dev/fb0` pixel reads and raw mappings use the same kernel notice helper.

The existing highlight renderer controls playback: login/fullscreen screens can
defer display until the desktop and Dock are visible. The screenshot selection
overlay can therefore postpone the bar until the tool closes. Accepted notices
survive application exit. The notice contains no caller-supplied text.

## Process-lifetime protection

Successful `xapi_SetSecret()` calls mark the entire caller process, are
idempotent, and cannot be cleared by a public API. As long as any marked process
remains alive, all new whole-screen pixel reads are denied, including reads by
that process. Background, minimized, sleeping, and windowless processes still
count. Threads share one mark. Fork/vfork children inherit it; exec preserves
it. Exit, crashes, and forced termination release ownership only once.

Terminal processes stop blocking capture once they are off all CPUs, even if
their parent never calls `waitpid()`. PCB list membership is protected until
the teardown hook, and final teardown waits for active kernel calls before
freeing the mutex owner's TCB. Normal exit and failed fork cleanup both have
explicit hooks; exec deliberately does not clear protection.

An IRQ-saving spin lock protects only policy metadata. A recoverable sleeping
mutex serializes activation with snapshot creation and user-buffer delivery.
After SetSecret returns successfully, a previously admitted full-screen call
has finished delivering or failed, and further calls cannot start. Large
copies, allocation, notice submission, and waiting do not hold policy or sheet
spin locks or alter the scheduler's boot gate or preemption depth.

Pixels already acquired before successful activation cannot be revoked. Call
SetSecret before rendering sensitive content, and do not assume a failed call
has enabled protection.

## Existing framebuffer mappings

Direct framebuffer mappings are continuously readable without invoking an API.
Protection therefore cannot safely succeed while such a mapping exists. If
any process has obtained a raw `/dev/fb0` mapping, a new SetSecret call returns
`-EBUSY` without marking its caller. It is safe to retry after the mapping's
owning processes and their inheriting children exit.

This reservation is conservative: closing the descriptor, `munmap()`, and exec
do not release it; full process exit does. No active mapping is silently
revoked or reported as protected. While protection is active, new framebuffer
reads and mappings are refused. Rejected mmap operations roll back their VMA
reservation and report an error, not a successful mapping at address zero.
Window-buffer read APIs are restricted to windows belonging to the caller's
process, so another process's window handle is not a capture bypass.

This protects software readback through these operating-system interfaces;
it cannot prevent a host/hypervisor from capturing the guest display.

## Validation

```sh
python3 -B -m unittest discover -s tests -p 'test_screen_capture*.py' -v
python3 -B -m unittest discover -s tests -p test_highlight_notice.py -v
python3 -B -m unittest discover -s tests -p test_gen_ninja.py -v
python3 tools/gen_ninja.py --out build.ninja
ninja -f build.ninja all -j8
```

The security harness executes production policy, mutex recovery, kernel notice
construction, and fbdev read/map functions with ASan and UBSan. It covers
multiple marked processes, idempotence, inherited ownership, unreaped exit,
in-flight delivery, a killed mutex owner still on a CPU, raw-mapping bypasses,
queue/backend failure, and the trusted ALERT style. Capture tests also cover
user-memory errors, capacity/overflow checks, bounded retry, BMP pixels/padding,
short/interrupted writes, exclusive creation, and failed-write cleanup.

The 2026-10-26 QEMU run used a private disk-image copy with the rebuilt kernel,
graphics module, and `tests/screen_capture_runtime_probe.cpp` linked against the
ordinary GUI XAPI runtime. It passed GUI login, kernel ALERT display with the
caller name/PID, denial of application-submitted ALERT, protected pixel-read
denial without buffer modification, dimension queries during protection, exec
preservation, normal exit before waitpid, and repeated native task-manager kills
with capture restored. The probe reported `ALL-PASS=0`; three file-manager
instances and the control center also launched successfully. Win+Shift+S and
Enter saved a structurally validated 1280x768, 24-bit BMP (2,949,174 bytes).
A separate desktop run confirmed the queued kernel ALERT naming snippingtool
and its PID becomes visible after the selection overlay closes, including
a cancelled selection. Both test VMs exited normally through QMP.

This product currently does not call `fbdev_setup()`, so `/dev/fb0` was absent in
that QEMU run. The probe reports and skips those device-only checks when it is
absent; framebuffer read/map policy and mapping inheritance are covered by the
sanitized host harness. If the device is registered in a future integration,
run the device checks there as well. The earlier 2026-10-23 QEMU test established
BMP output and fullscreen/selection operation.
