# Native FPU context regression

Exception, interrupt and syscall entry must preserve the interrupted x87,
MMX, MXCSR and XMM state before calling C. Optimized kernel helpers can use
SSE even when their source contains only integer operations. In particular,
clearing a newly allocated lazy page uses XMM0; losing the interrupted value
can corrupt a retried user instruction or a later user store.

The current kernel enables only x87 and SSE in XCR0 (`0x3`), so its 512-byte
FXSAVE64 images cover the enabled state. These tests do not validate AVX/AVX-512
or a future larger XSAVE layout.

Run the host checks from the parent XJ380 repository root:

```sh
python3 tests/test_fpu_entry.py
python3 tests/test_scheduler_references.py
```

The first executes the production common entry save/call/restore instructions
with privileged transitions simulated, including nested handlers and C stack
alignment. The second checks timer task selection, state-image handoff and
the unchanged-image path when scheduling is declined.

For actual privilege changes and task preemption, first build the current
kernel, modules and user runtime using the normal build settings:

```sh
python3 tools/gen_ninja.py --out build.ninja
ninja -f build.ninja all
python3 tests/run_fpu_context_qemu.py
```

This requires `qemu-system-x86_64`, `mcopy`, `OVMF.fd` and a normal FAT32
`XJ380.img` whose system partition begins at 1 MiB. An alternative compatible
source image can be passed with `--image /path/to/image.img`; bound ext4 images
are not supported by this runner. The timeout defaults to 180 seconds and can
be changed with `--timeout`.

The runner compiles the probe using the generated login compile/link commands,
then copies the source disk into a fresh temporary directory. Only that clone
receives the current kernel/modules and the probe in place of login. Canonical
`out/` artifacts and the source disk are unchanged. The test needs no account
or public network service and makes no GUI login claim.

The native probe checks all sixteen XMM registers, live x87 ST0, x87
control/status/tag and MXCSR across:

- First writes to sixteen newly reserved lazy pages and sixteen warm controls.
- Three threads with different register patterns, totaling 300 raw GETPID,
  300 explicit yields through the implemented XAPI `Sleep(0)`, and 300
  `Sleep(1)` syscalls.
- Twelve long integer loops that allow real timer preemption without a C call
  between loading and checking the FPU image.

`SYS_SCHED_YIELD` is currently declared but not dispatched by the native kernel;
using it would test an unsupported syscall return instead of an explicit
yield. The probe deliberately uses `Sleep(0)`, which reaches
`scheduler_yield()`.

A successful run prints its temporary workspace and a JSON result. That
directory retains `serial.log`, `qemu.log`, `command.json`, the probe and the
disposable disk. The runner requires zero failures, observes normal probe
process exit, then stops QEMU through the host monitor. This is not a clean
guest shutdown or GUI/app-launch regression; those remain separate checks.

After interrupt/scheduler changes, also boot an ordinary disposable system
clone through the real account UI and desktop. Exercise repeated normal app
launches, Control Center navigation and its return-to-desktop action, preserving
serial output and screenshots. Do not replace login with the FPU probe for
that separate GUI check. The 2026-11-01 FAT-clone run reached the first-account
UI and desktop, launched fifteen file managers, navigated System/Appearance,
and returned to the desktop with Control Center exit zero and no page fault.
Its evidence is `/tmp/xj380-fpu-gui-regression-9n63kg1d/result.json`; QEMU was
stopped through the host monitor, so this run makes no clean guest-shutdown
claim.
