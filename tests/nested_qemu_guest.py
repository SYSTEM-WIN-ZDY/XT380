"""Prepare the outer XJ380 test user's Bash session and x86 TCG probe."""
from pathlib import Path
import re


TCG_EXIT = (0x2A << 1) | 1  # isa-debug-exit encodes the guest's OUT value.
LOGIN = "Creating User Process. Process Name: login"
DESKTOP = r"graphics: desktop launch pid=[1-9][0-9]*"
DOCK = r"graphics: dock launch attempt=[1-9][0-9]* pid=[1-9][0-9]*"


def tcg_marker(token: str) -> str:
    return "NESTED_TCG " + token


def done_marker(token: str) -> str:
    return "NESTED_DONE " + token


def firmware(token: str) -> bytes:
    """A 64 KiB PC BIOS with no stack, disk, interrupt or firmware dependencies."""
    code = bytearray(b"\xfa")  # cli
    for byte in (tcg_marker(token) + "\n").encode("ascii"):
        code.extend((0xB0, byte, 0xE6, 0xE9))  # mov al, byte / out 0xe9, al
    code.extend(b"\xb0\x2a\xe6\xf4\xf4\xeb\xfd")  # debug exit, or halt and loop
    rom = code.ljust(65536, b"\xff")
    # x86 reset vector. Switch to the legacy BIOS alias at F000:0000.
    rom[-16:-11] = b"\xea\x00\x00\x00\xf0"
    return bytes(rom)


_PROLOGUE = r"""probe() {
    local name=$1 expected=$2 status
    shift 2
    printf '%s\n' "$name" > progress.txt
    LD_LIBRARY_PATH=/apps/qemu/lib "$qemu" "$@" > "$name.txt" 2> "$name.stderr"
    status=$?
    printf '%s\n' "$status" > "$name.status"
    [[ $status == "$expected" ]]
}
run_nested() {
    unset LD_PRELOAD
    local qemu=/apps/qemu/qemu-system-x86_64
    probe version 0 --version || return
    probe accel 0 -accel help || return
    probe machine 0 -machine help || return
"""

_TCG = r"""    probe tcg @EXIT@ -machine q35 -accel tcg,thread=single,tb-size=64 -cpu max -smp 1 -m 64 \
        -L /apps/qemu/share -bios tcg.bin -nodefaults -display none -nic none -monitor none -serial none \
        -debugcon file:tcg.log -device isa-debug-exit,iobase=0xf4,iosize=4 -no-reboot || return
    [[ -s tcg.log && $(<tcg.log) == "NESTED_TCG $token" ]] || return
"""

_OPTIONS = r"""        -machine q35 -accel tcg,thread=single,tb-size=64 -cpu max -smp 1 -m 2048 \
        -bios /apps/qemu/OVMF.fd -L /apps/qemu/share -display @DISPLAY@ -nic none -no-reboot \
        -serial "file:$serial" -monitor @MONITOR@ \
        -drive if=none,id=system,format=raw,file=inner.img,cache=writeback,aio=threads \
        -device ahci,id=ahci -device ide-hd,bus=ahci.0,drive=system,bootindex=0"""
_GUI_DISPLAY = "sdl,gl=off -audio none"


_BOOT = r"""    # The monitor reads a pipe. Keep the login evidence separate from
    # the outer machine's own serial console and graphical login.
    local busybox=/apps/busybox/busybox
    # The UART emits one write per byte. Keep that stream on tmpfs and
    # publish a bounded number of whole-file snapshots to the outer ext4 disk.
    local serial="/tmp/nested-$token.log"
    wait_inner() {
        local pattern=$1 remaining=$2 match=$3
        while [[ ! -s boot.status && $remaining -gt 0 ]]; do
            if [[ -s "$serial" ]]; then
                "$busybox" cat "$serial" > inner-serial.log || return
                "$busybox" grep "$match" "$pattern" inner-serial.log && return 0
            fi
            "$busybox" sleep 3 || break
            ((remaining--))
        done
        printf 'Inner serial did not reach %s\n' "$pattern" >&2
        return 1
    }
    screen() {
        local target=$1 i
        : > "$target" || return
        printf 'screendump %s\n' "$target"
        # P6 header plus 1280x768 RGB. Do not queue overlapping HMP dumps.
        for ((i=0; i<60; i++)); do
            "$busybox" sleep 1 || return
            [[ ! -s boot.status ]] || return
            if [[ -s "$target" && $("$busybox" stat -c %s "$target") == 2949136 ]]; then
                return 0
            fi
        done
        return 1
    }
    capture_inner() {
        wait_inner '@LOGIN@' 400 -Fq || return
        # Process creation precedes the first visible frame by a variable delay.
        # Check a white input pixel in QEMU's binary P6 screenshot before
        # publishing the ready marker or sending any input to the login form.
        local attempt pixel frame="/tmp/nested-$token.ppm"
        for ((attempt=0; attempt<40; attempt++)); do
            "$busybox" sleep 4 || return
            screen "$frame" || return
            pixel=$("$busybox" od -An -tu1 -j @SAMPLE@ -N 3 "$frame") || return
            if [[ $pixel =~ 255[[:space:]]+255[[:space:]]+255 ]]; then
                "$busybox" cat "$frame" > login.ppm || return
                printf '%s\n' "$token" > login.ready
                break
            fi
        done
        [[ -s login.ready ]] || return
@DESKTOP_STEPS@    }
    monitor_commands() {
        capture_inner
        [[ -s boot.status ]] || printf 'quit\n'
    }
    monitor_commands 2> monitor.stderr | probe boot 0 \
@OPTIONS@
    [[ ! -s "$serial" ]] || "$busybox" cat "$serial" > inner-serial.log
"""

_LOGIN_KEYS = r"""        # Ordinary existing-account login directs key events to the password
        # field immediately. Keep the keys spaced out under nested TCG.
        local key
        for key in w i n e 1 2 3 ret; do
            printf 'sendkey %s\n' "$key"
            "$busybox" sleep 1 || return
        done
"""

_DESKTOP_STEPS = r"""        wait_inner '@DESKTOP@' 100 -Eq || return
        wait_inner '@DOCK@' 60 -Eq || return
        "$busybox" sleep 16 || return
        screen "$frame" || return
        "$busybox" cat "$frame" > desktop.ppm || return
        "$busybox" sleep @HOLD@
"""

_GUI_ENV = r"""    local -x QEMU_MODULE_DIR=/apps/qemu/modules
    local -x SDL_VIDEODRIVER=x11 SDL_RENDER_DRIVER=software SDL_AUDIODRIVER=dummy
"""

_EPILOGUE = r"""}
if cd /users/runtimeprobe && [[ ! -e .nested-started ]]; then
    : > .nested-started
    run_nested
    # Only the completed run may place the full marker on disk. The host also
    # checks every expected stage's exit status and output, including failures.
    printf 'NESTED_%s %s\n' DONE "$token" > done.txt
fi
"""


def demo_launcher() -> str:
    """Interactive launch has no test monitor, input injection or automatic quit."""
    options = _OPTIONS.replace("@DISPLAY@", _GUI_DISPLAY).replace("@MONITOR@", "none")
    return r"""#!/usr/bin/bash
cd "$HOME" || exit 1
unset LD_PRELOAD
serial=/tmp/xj380-qemu-$$.log
export LD_LIBRARY_PATH=/apps/qemu/lib
""" + _GUI_ENV.replace("local -x", "export") + "exec /apps/qemu/qemu-system-x86_64 " + options.lstrip() + "\n"


def prepare(home: Path, token: str, mode: str) -> None:
    """Stage a one-shot script in a disposable image. Never run it on the host."""
    if mode not in ("version", "tcg", "boot", "desktop", "gui"):
        raise ValueError("unknown nested QEMU mode")
    if not re.fullmatch(r"[A-Za-z0-9_-]{1,64}", token):
        raise ValueError("invalid nested QEMU token")
    home.mkdir(parents=True, exist_ok=True)
    script = f"token={token}\n" + _PROLOGUE
    if mode != "version":
        (home / "tcg.bin").write_bytes(firmware(token))
        script += _TCG.replace("@EXIT@", str(TCG_EXIT))
    if mode in ("boot", "desktop", "gui"):
        steps = ""
        if mode in ("desktop", "gui"):
            steps = _LOGIN_KEYS if mode == "desktop" else ""
            steps += _DESKTOP_STEPS.replace("@DESKTOP@", DESKTOP).replace("@DOCK@", DOCK)
            steps = steps.replace("@HOLD@", "18" if mode == "gui" else "3")
        if mode == "gui":
            script += _GUI_ENV
        display = _GUI_DISPLAY if mode == "gui" else "none"
        x, y = (300, 200) if mode == "boot" else (380, 182)
        sample = len(b"P6\n1280 768\n255\n") + 3 * (1280 * y + x)
        boot = _BOOT.replace("@LOGIN@", LOGIN).replace("@SAMPLE@", str(sample))
        options = _OPTIONS.replace("@DISPLAY@", display).replace("@MONITOR@", "stdio")
        script += boot.replace("@DESKTOP_STEPS@", steps).replace("@OPTIONS@", options)
    if mode == "gui":
        launcher = home / "start-qemu.sh"
        launcher.write_text("#!/usr/bin/bash\n" + script + _EPILOGUE)
        launcher.chmod(0o755)
    else:
        (home / ".bashrc").write_text(script + _EPILOGUE)
