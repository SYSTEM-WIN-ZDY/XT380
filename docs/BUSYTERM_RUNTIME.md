# Busyterm runtime and reproducible image checks

Every system image containing busyterm includes Bash and its complete glibc
runtime, including the native `vdisk` profile. The optional `complete` profile
adds tools and packages; it no longer supplies the terminal's basic dependencies.

`tools/terminal_runtime.lock.json` pins Void Bash 5.3_2 and Ubuntu glibc
2.43-2ubuntu2.7, including archive URLs and SHA-256 values. The glibc packages
and their source descriptor use the [Ubuntu snapshot](https://snapshot.ubuntu.com/)
at `20261122T000000Z` so newer uploads can replace the live archive entries
without breaking a fresh fetch. The glibc loader,
shared libraries, gconv modules and C.UTF-8 locale all come from that same
Ubuntu source revision. Only the locale data is selected from `libc-bin`;
its utilities and all Debian package installation scripts are excluded.
These programs run as separate user processes. No Bash/glibc implementation is
linked into XJ380 or its kernel. Package copyright notices, metadata, GPL-3 and
LGPL-2.1 texts are installed under `/system/licenses/terminal-runtime`.
Source revisions and the Ubuntu source package URL are recorded in the lock;
distributors must retain the corresponding source and fulfill the packages' existing
redistribution obligations when distributing their binaries.

## A fresh or reinstalled WSL environment

Restore the existing `Bf/xbps-cache` or provision the exact locked packages:

```sh
sudo apt install zstd dpkg
python3 tools/terminal_runtime.py fetch
python3 tools/gen_ninja.py --out build.ninja
./ninja -f build.ninja check.tools
./ninja -f build.ninja all
./ninja -f build.ninja vdisk
```

The regular project dependencies are still required; `check.tools` lists them.
The fetch command verifies downloads before replacing cached archives. Regular
image builds do not download an unpinned replacement or fall back to the host
libc. If a pinned package is unavailable at its upstream URL, restore its
verified archive from the project's retained cache or explicitly review an
update to the lock. Keep that cache outside the WSL distribution's private
filesystem when reinstalling WSL. `XBPS_CACHEDIR` selects its location.

`./ninja prepare` also provisions the locked packages before the optional full
XBPS root. Updating that root does not update the terminal lock implicitly.
Review Bash and all glibc runtime packages together, verify the upstream package
identity, archive checksums, source revisions and notices, then run the tests
below before changing the lock. Builds use the reviewed lock, rather than
following a floating latest version or copying the host's libc.

The 2.43 baseline admits the Ubuntu toolchain libraries copied into complete
images. In particular the host `libtinfo.so.6` can require
`cfgetospeed@GLIBC_2.42`, which the former locked Void glibc 2.41 cannot provide.
Updating the prepared XBPS root does not fix that mixed dependency chain.
If a later host upgrade needs a newer ABI, update the complete runtime lock
and repeat both dependency validation and the busyterm boot acceptance below.

## Staging and validation

The common `stage_full_system` path is used by native/full images and the
installer system payload. After all optional toolchain and package overlays,
the locked runtime replaces active glibc aliases. Additional host toolchain
libraries are exposed to the selected loader only when the package root does
not already supply their SONAME. Ubuntu's loader searches
`/lib/x86_64-linux-gnu`, `/usr/lib/x86_64-linux-gnu`, `/lib`, then `/usr/lib`.
The lock records those compiled defaults and staging publishes the selected
libraries into the multiarch directories as well, preserving prepared-package
precedence. `/usr/lib64` remains an alias of `/usr/lib` for existing consumers;
`/lib64/ld-linux-x86-64.so.2` selects that same glibc build. Musl remains separate.

After FAT link flattening and final staging, the required validator checks
locked content hashes, interpreter paths, recursive `DT_NEEDED`, search paths
and required symbol versions. It resolves absolute symlinks inside the image,
never against the host, and does not execute an ELF or use host `ldd`/cache to
validate image contents. Distribution loader caches are removed during staging;
later cache overlays and active global preloads are rejected so the loader's
actual lookup agrees with the validated paths. The standalone
`stage-linux-compat` command also applies and verifies the locked runtime.
Failure stops before formatting/publishing a new disk
image or encoding a new installer payload. Existing output publication remains
atomic through the image/PAK builders.

The manifest is `/system/licenses/terminal-runtime/MANIFEST.json`. To verify an
existing staging tree:

```sh
python3 tools/terminal_runtime.py verify /path/to/staged-root
```

This is a dependency and version check, not a complete implementation of a
Linux dynamic loader or proof of every program's Linux syscall compatibility.
The production terminal boot test supplies that separate runtime coverage.

## Kernel ABI and terminal recovery

`newfstatat(fd, "", ..., AT_EMPTY_PATH)` uses the descriptor's retained node,
including regular files, O_PATH and unlinked files. Empty paths without the
flag return ENOENT, invalid descriptors return EBADF, and bad user pointers
return EFAULT. AT_FDCWD with an empty path queries the current directory.
AT_NO_AUTOMOUNT is accepted as a no-op. This covers the fstat implementation
used by the Ubuntu 22.04 glibc 2.35 loader.

Bash runs a private rcfile that reports readiness through descriptor 9 before
sourcing the normal user `.bashrc`. If Bash exits 127 before readiness,
busyterm starts the existing static BusyBox rescue shell once. After readiness,
ordinary `exit 127` closes the session. Rescue is a response to startup failure,
not a replacement for the required packaging validation.

Normal stderr is delivered to the application's selected descriptor. It is not
automatically copied to the serial port: Readline uses stderr for prompts and
individual key echoes, and serial backpressure must not delay PTY delivery.
Package-manager stdout/stderr tracing retains its existing dedicated path.
Verbose Linux ABI argv and path traces require compiler flag
`-DCONFIG_TRACE_LINUX_ABI=1`; normal startup and failure diagnostics remain enabled.
Busyterm sleeps for one millisecond between service passes instead of consuming
a CPU at an idle prompt. Actual wake timing depends on the scheduler timer.

## Regression and boot verification

```sh
python3 -m unittest discover -s tests -p test_newfstatat.py -v
python3 -m unittest discover -s tests -p test_terminal_runtime.py -v
python3 -m unittest discover -s tests -p test_busyterm_shell.py -v
python3 -m unittest discover -s tests -p test_fd_lifetime.py -v
python3 -m unittest discover -s tests -p test_pci_exports.py -v
python3 -m unittest discover -s tests -p test_linux_trace.py -v
python3 tests/run_busyterm_qemu.py --artifact-dir out/busyterm-regression
# Verify a copy of an already built complete image, retaining its system files:
python3 tests/run_busyterm_qemu.py --base-image XJ380.img --artifact-dir out/busyterm-full-regression
# Use another Linux filesystem when /tmp has little space:
python3 tests/run_busyterm_qemu.py --base-image XJ380.img \
    --artifact-dir out/busyterm-full-regression --work-dir /var/tmp/xj380-busyterm-work
```

The boot runner stages disposable ext4 images, uses production login, desktop,
kernel and busyterm. An ordinary desktop shortcut targets the installed
`/apps/busyterm/busyterm.elf` and opens two simultaneous Bash sessions. Guest
files record both `$BASH_VERSION` values and the installed libc's version
report; the runner reads them after QEMU stops. A separate private program
executes the build host's glibc loader and AT_EMPTY_PATH syscall. A deliberately
damaged second image verifies static rescue and that `exit 127` does not restart
either established session. Logs,
screenshots and `result.json` stay in the selected local artifact directory.
Shared `XJ380.img` and `serial.log` are not test inputs or outputs.
`--base-image` checks a copy of a built ext4 image and verifies that its kernel
and busyterm match the current build before adding test accounts and data.
The original image and the copied image's system binaries are preserved.
Only disposable account and IME fixtures have their associated recovery journals
reset together, so an existing snapshot cannot overwrite the test preferences.

The guest PTY probe measures a 256-character echo burst, 256 individual stderr
writes and eight Bash launches. Its completion markers distinguish actual
command output from an earlier Readline redraw. The default TCG smoke budgets
are respectively 2, 2 and 15 seconds; these are regression bounds, not interactive
latency guarantees. `--latency-only` runs this probe in one ordinary GUI session.
The runner also rejects unresolved module exports and shell-output mirroring,
and uses the guest's fsynced timing report as its result channel. Optional UART
messages may be dropped at diagnostic queue capacity and do not determine the
probe result. The PCI accessor regression checks
the actual exports required by `virtio-net`.

PR CI runs the focused regressions and QEMU terminal test on Ubuntu 22.04 and
24.04. Local success on one WSL distribution does not substitute for those
matrix runs; each CI job uses the same locked terminal packages.
