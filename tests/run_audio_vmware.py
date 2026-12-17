"""Run the prepared audio probe disk in an isolated VMware VM (Windows/WSL).

Build capture_vmware_audio.cpp with the Windows SDK first. No original VM is
modified. The template supplies the working PCI/firmware layout, while all
storage/state/serial paths belong to a fresh --work directory. Audio capture
is scoped to the PID recorded in this VM's own vmware.log, including children.
"""
import argparse
import json
from pathlib import Path
import re
import subprocess
import time
from audio_capture_check import check_capture


def windows_path(path):
    path = str(Path(path).resolve())
    if path.startswith("/mnt/") and len(path) > 7 and path[6] == "/":
        return path[5].upper() + ":\\" + path[7:].replace("/", "\\")
    return path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--disk", type=Path, required=True, help="raw disk prepared by run_audio_qemu.py --device-only")
    parser.add_argument("--template", type=Path, required=True)
    parser.add_argument("--work", type=Path, required=True)
    parser.add_argument("--capture-exe", type=Path, required=True)
    parser.add_argument("--device", choices=("es1371", "hdaudio"), default="es1371")
    parser.add_argument("--vmrun", default="/mnt/c/Program Files (x86)/VMware/VMware Workstation/vmrun.exe")
    parser.add_argument("--timeout", type=float, default=240)
    args = parser.parse_args()
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=False)
    values = dict(re.findall(r'^([^=\n]+?)\s*=\s*"(.*)"$', args.template.read_text(encoding="utf8"), re.M))
    for key in list(values):
        if key.startswith(("uuid.", "usb_xhci:", "vmotion.", "ethernet0.", "nvme0.subnqn", "checkpoint.",
                           "guestinfo.")):
            del values[key]
    values.update({".encoding": "UTF-8", "displayName": "XJ380 audio " + args.device + " test",
                   "nvram": "audio.nvram", "nvme0:0.fileName": "system.vmdk", "ide1:0.present": "FALSE",
                   "ethernet0.present": "FALSE", "extendedConfigFile": "audio.vmxf",
                   "vmxstats.filename": "audio.scoreboard", "sound.virtualDev": args.device,
                   "sound.present": "TRUE", "sound.autoDetect": "TRUE", "sound.fileName": "-1",
                   "sound.startConnected": "TRUE", "serial0.fileType": "file",
                   "serial0.fileName": windows_path(work / "serial.log"), "serial0.present": "TRUE",
                   "serial0.append": "FALSE", "uuid.action": "create", "usb.present": "FALSE",
                   "ehci.present": "FALSE", "usb_xhci.present": "FALSE"})
    vmx = work / "audio.vmx"
    vmx.write_text("\n".join(k + ' = "' + v + '"' for k, v in values.items()) + "\n", encoding="utf8")
    subprocess.run(["qemu-img", "convert", "-f", "raw", "-O", "vmdk", "-o", "subformat=monolithicSparse",
                    str(args.disk.resolve(strict=True)), str(work / "system.vmdk")], check=True)
    vmrun = [args.vmrun, "-T", "ws"]
    capture = None
    content = ""
    started = False
    try:
        subprocess.run(vmrun + ["start", windows_path(vmx), "nogui"], check=True)
        started = True
        log = (work / "vmware.log").read_text(errors="replace")
        pid = re.search(r"Log for VMware Workstation pid=(\d+)", log).group(1)
        with (work / "capture.log").open("w") as output:
            capture = subprocess.Popen([str(args.capture_exe.resolve(strict=True)), pid, str(int(args.timeout)),
                                        windows_path(work / "capture.wav")], stdout=output, stderr=output)
            deadline = time.monotonic() + args.timeout
            while time.monotonic() < deadline:
                serial = work / "serial.log"
                content = serial.read_text(errors="replace") if serial.exists() else ""
                if re.search(r"AUDIO_RUNTIME COMPLETE failures=\d+\n", content):
                    break
                if capture.poll() is not None:
                    raise RuntimeError("Audio capture ended early: " + (work / "capture.log").read_text())
                time.sleep(.1)
            (work / "capture.wav.stop").touch()
            capture.wait(timeout=15)
    finally:
        if capture and capture.poll() is None:
            capture.terminate()
            capture.wait(timeout=5)
        if started:
            subprocess.run(vmrun + ["stop", windows_path(vmx), "hard"], check=True)
    evidence = check_capture(work / "capture.wav")
    result = {"device": args.device, "capture_scope": "test VM process tree only", "pid": int(pid),
              "runtime_passed": "AUDIO_RUNTIME COMPLETE failures=0" in content,
              "capture_exit": capture.returncode, "capture": evidence,
              "stopped_via_host_stop": True, "clean_guest_shutdown_claim": False}
    result["passed"] = result["runtime_passed"] and capture.returncode == 0 and evidence["passed"]
    (work / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print("\n".join(line for line in content.splitlines()
                    if "audio:" in line or "AUDIO_RUNTIME" in line or "XAudio:" in line))
    print(json.dumps(result, indent=2))
    if not result["passed"]:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
