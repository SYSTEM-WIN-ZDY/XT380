#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Test a fresh Wine prefix through the real XJ380 login, desktop and BusyTerm."""
import argparse
from contextlib import suppress
import json
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import time
import uuid

from guest_ext4 import GuestExt4
from run_browser_qemu import read_ppm
from run_busyterm_qemu import ROOT, TerminalVM, build, require_unlocked
from test_wine_abi import CASES

HOME = "/users/runtimeprobe"
CHECKS = ("abi", "loader", "server", "init", "cmd", "wait")


def seed_desktop(stage, icon):
    # Only the temporary staging tree ever receives credentials and startup commands.
    home = stage / HOME[1:]
    desktop = home / "desktop"
    desktop.mkdir(parents=True)
    (home / "desktop_icons.dat").write_bytes(
        struct.pack("<III256si", 0x49434f4e, 1, 1, icon.encode(), 62))

    def account(name, kind, password):
        return struct.pack("<64si7?5xQQi64s4x", name, kind, *([True] * 7), 0, 0, 0, password)

    (stage / "system/config/usereg.dat").write_bytes(
        struct.pack("<i4x", 2) + account(b"Root", 0, b"") + account(b"runtimeprobe", 2, b"wine123") + bytes(168 * 126))
    (stage / "settings.json").write_text(json.dumps({"input_method": {"mode": "en"}}))
    return home


def seed(stage, token, repeats):
    home = seed_desktop(stage, "busyterm.jlo")
    desktop = home / "desktop"
    (desktop / "busyterm.jlo").write_text(json.dumps({
        "Path": "/apps/busyterm/busyterm.elf", "Icon": "/system/resources/icon/terminal.png"}))
    (home / ".bashrc").write_text(r"""
if [ ! -e "$HOME/wine-started" ]; then
    cd "$HOME" || return
    : > wine-started
    . /apps/wine-tests/console.sh || return
    run_case() {
        local label=$1 status detail=""
        shift
        printf '%-10s ' "$label"
        "$@" > "$label.out" 2> "$label.err"
        status=$?
        printf '%s\n' "$status" > "$label.status"
        case "$label" in
            loader|cmd|hello-*) IFS= read -r detail < "$label.out" ;;
            server) IFS= read -r detail < "$label.err" ;;
        esac
        printf 'exit %-3s %s\n' "$status" "${detail%$'\r'}"
    }
    run_case abi /apps/wine-tests/wine-abi
    run_case loader "$WINELOADER" --version
    run_case server "$WINESERVER" --version
    run_case init wine_init
    run_case cmd "$WINELOADER" cmd.exe /c echo XJ380_CMD_OK
    for ((i=1; i<=REPEATS; i++)); do
        run_case hello-$i "$WINELOADER" /apps/wine-tests/hello.exe
        [ "$(< hello-$i.status)" = 42 ] || break
    done
    run_case wait "$WINESERVER" -w
    if [[ -s "$WINEPREFIX/system.reg" && -s "$WINEPREFIX/user.reg" &&
          -d "$WINEPREFIX/drive_c" && -L "$WINEPREFIX/dosdevices/c:" &&
          "$WINEPREFIX/dosdevices/c:" -ef "$WINEPREFIX/drive_c" ]]; then
        printf 'ready\n' > prefix.status
    fi
    printf 'WINE_DONE %s\n' TOKEN > wine-done
fi
""".replace("REPEATS", str(repeats)).replace("TOKEN", token))


def wait_done(vm, disk, token, timeout):
    marker = f"WINE_DONE {token}\n".encode()
    deadline = time.monotonic() + timeout
    next_permission, interval = 0, 2
    while not disk.contains(HOME + "/wine-done", marker):
        if "WSOD HALTED" in vm.healthy():
            raise AssertionError("Wine guest kernel WSOD")
        now = time.monotonic()
        if now >= deadline:
            raise AssertionError("Wine guest timeout")
        # A screendump converts a full desktop to PNG. Keep watching the small
        # progress file frequently, back off the UI check when no dialog appears.
        if now >= next_permission:
            interval = 2 if vm.approve_permission() else min(12, interval * 2)
            next_permission = time.monotonic() + interval
        time.sleep(2)


def boot(image, folder, token, cpus, timeout, desktop_test=None, *, command_factory=None, icon_point=(1162, 275),
         keep_screenshots=None):
    result = None
    with tempfile.TemporaryDirectory(prefix="wine-hmp-", dir="/tmp") as tmp, \
            (folder / "qemu.log").open("wb") as log, GuestExt4(image) as disk:
        runtime = Path(tmp)
        # HMP treats whitespace as an argument separator in screendump.
        # Keep all monitor paths short and independent of the output name.
        vm = TerminalVM(runtime)
        command = (command_factory or build.wine_qemu_command)(image, runtime / "serial.log")
        command[command.index("-smp") + 1] = str(cpus)
        command[command.index("-display") + 1] = "none"
        command[command.index("-monitor") + 1] = f"unix:{runtime}/hmp.sock,server=on,wait=off"
        (folder / "command.json").write_text(json.dumps(command, indent=2))
        vm.process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=log, cwd=ROOT)
        try:
            vm.wait(lambda: "Process Name: login" in vm.serial(), 120, "login")

            def visible(name, points):
                for _ in range(45):
                    vm.healthy()
                    width, height, rgb = read_ppm(vm.screenshot(name))
                    if (width, height) == (1280, 768) and all(
                            min(rgb[(y * width + x) * 3:(y * width + x + 1) * 3]) > 180 for x, y in points):
                        return
                    time.sleep(2)
                raise AssertionError(f"timeout waiting for {name}")

            visible("login", [(155, 182), (380, 182)])
            vm.click(210, 180)
            time.sleep(1)
            vm.text("wine123")
            vm.key("ret")
            vm.wait(lambda: "Process login exit" in vm.serial(), 90, "password-login")
            visible("desktop", [icon_point] if desktop_test else [(1162, 275), (1190, 305)])
            if desktop_test:
                # Hide the native log overlay before collecting application screenshots.
                vm.key("ctrl-alt-l")
                time.sleep(.8)
                vm.screenshot("desktop")
            vm.click(1175, 287, double=True)
            if desktop_test:
                result = desktop_test(vm, disk, token, timeout)
            else:
                vm.wait_shell("busyterm: bash ready", 1, False)
                wait_done(vm, disk, token, timeout)
            vm.healthy()
            if keep_screenshots is None or "complete" in keep_screenshots:
                vm.screenshot("complete")
        except Exception:
            if vm.process.poll() is None and (keep_screenshots is None or "failure" in keep_screenshots):
                with suppress(OSError, AssertionError, ValueError):
                    vm.screenshot("failure")
            raise
        finally:
            if vm.process.poll() is None:
                try:
                    vm.monitor("quit")
                    vm.process.wait(timeout=10)
                except (OSError, subprocess.TimeoutExpired):
                    vm.process.kill()
                    vm.process.wait()
            for artifact in runtime.iterdir():
                if (artifact.suffix in (".png", ".ppm") and keep_screenshots is not None
                        and artifact.stem not in keep_screenshots):
                    continue
                if artifact.is_file() and artifact.suffix in (".log", ".png", ".ppm"):
                    shutil.copyfile(artifact, folder / artifact.name)
        if vm.process.returncode:
            raise AssertionError(f"QEMU exited with status {vm.process.returncode}")
        return result


def collect(image, output, repeats):
    labels = [*CHECKS, *(f"hello-{i}" for i in range(1, repeats + 1))]
    files = ["wine-done", "prefix.status", "wine-data/wineboot.log",
             *(name + "." + ext for name in labels for ext in ("out", "err", "status"))]
    errors = {}
    with GuestExt4(image) as disk:
        for name in files:
            try:
                data = disk.read_file(HOME + "/" + name, 4 * 1024 * 1024)
            except KeyError:
                continue
            except (ValueError, OSError, struct.error) as exc:
                # Preserve later command statuses even if an earlier log is too large.
                errors[name] = str(exc)
                continue
            (output / Path(name).name).write_bytes(data)
            if data:
                print(name, data[:384], flush=True)
    return errors


def verify(output, repeats, token=None):
    def read(name):
        path = output / name
        if not path.is_file() or path.is_symlink():
            raise AssertionError("missing guest evidence: " + name)
        return path.read_bytes()

    if not 1 <= repeats <= 10:
        raise ValueError("expected 1 to 10 Windows PE runs")
    if token is not None and read("wine-done") != f"WINE_DONE {token}\n".encode():
        raise AssertionError("missing or stale Wine completion marker")
    for name in CHECKS:
        status = read(name + ".status")
        if status != b"0\n":
            raise AssertionError(f"{name} failed with status {status[:32]!r}")
    expected = [f"WINE_ABI_PASS {case}".encode() for case in CASES] + [b"WINE_ABI_DONE failed=0"]
    if read("abi.out").splitlines() != expected:
        raise AssertionError("unexpected or missing ABI checks")
    if read("loader.out").splitlines() not in ([b"wine-10.0"], [b"wine-10.0 (Debian 10.0~repack-6)"]):
        raise AssertionError("unexpected Wine loader version")
    # The pinned server writes its version to stderr. Accept stdout too, but
    # never concatenate streams into a version string that was not printed.
    if [b"Wine 10.0"] not in (read("server.err").splitlines(), read("server.out").splitlines()):
        raise AssertionError("unexpected Wine server version")
    if read("prefix.status") != b"ready\n" or read("cmd.out").splitlines() != [b"XJ380_CMD_OK"]:
        raise AssertionError("prefix or cmd failed")
    # A redirected program can still write to stdout when its conhost failed
    # to load. Check the client diagnostics as well as the process status.
    for label in ["cmd", *(f"hello-{i}" for i in range(1, repeats + 1))]:
        diagnostics = read(label + ".err")
        if b"err:module:import_dll" in diagnostics or b"err:module:loader_init" in diagnostics:
            raise AssertionError(f"{label} reported a Windows loader failure")
    for i in range(1, repeats + 1):
        if read(f"hello-{i}.status") != b"42\n" or read(f"hello-{i}.out") != b"XJ380_WINE_OK\r\n":
            raise AssertionError(f"Windows PE run {i} failed")


def run_checks(image, output, result, timeout):
    try:
        boot(image, output, result["token"], result["cpus"], timeout)
    finally:
        # A timeout or panic is the primary error, even if the abruptly stopped
        # guest left behind unreadable ext4 metadata. Retain both diagnoses.
        try:
            result["collection_errors"] = collect(image, output, result["repeats"])
        except (ValueError, OSError, struct.error) as exc:
            result["collection_errors"] = {"image": str(exc)}
    if result["collection_errors"]:
        raise AssertionError(f"cannot collect guest evidence: {result['collection_errors']}")
    verify(output, result["repeats"], result["token"])


def main():
    require_unlocked(ROOT)
    from tools import wine_runtime as wine
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--cpus", type=int, choices=(1, 4), default=4)
    parser.add_argument("--repeats", type=int, choices=range(1, 11), default=10)
    parser.add_argument("--timeout", type=int, default=1800, help="seconds allowed after BusyTerm starts")
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True)
    token = uuid.uuid4().hex
    image = output / "test.img"
    result = {"status": "FAIL", "cpus": args.cpus, "repeats": args.repeats, "token": token}
    try:
        with tempfile.TemporaryDirectory(prefix="wine-stage-") as tmp:
            root = Path(tmp) / "stage"
            result["inputs"] = wine.stage_system(root, build.stage_full_system)
            seed(root, token, args.repeats)
            wine.build_disk(root, image)
        run_checks(image, output, result, args.timeout)
        result["wineboot_timeout"] = b"boot event wait timed out" in (output / "wineboot.log").read_bytes()
        result["status"] = "PASS"
    except Exception as exc:
        result["error"] = str(exc)
        raise
    finally:
        (output / "result.json").write_text(json.dumps(result, indent=2) + "\n")


if __name__ == "__main__":
    main()
