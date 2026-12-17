"""Boot an owned Workstation guest and expose its authenticated local console.

This helper has no guest probe/module dependency. The caller supplies ordinary
desktop input and observations through the callback, and retains all evidence.
"""
import json
from pathlib import Path
import secrets
import subprocess

from vnc_window_capture import VncObserver


def windows(path):
    return subprocess.check_output(["wslpath", "-w", str(path.resolve())], text=True).strip()


def run_desktop(work, disk, vmrun, desktop, *, renderer="auto", enable_3d=True):
    work = Path(work).resolve()
    assert str(work).startswith("/mnt/c/"), "VMware artifacts must use a writable Windows C: path"
    converted, vmx = work / "system.vmdk", work / "gpu-probe.vmx"
    subprocess.run(["qemu-img", "convert", "-f", "raw", "-O", "vmdk", "-o", "subformat=monolithicSparse",
                    str(disk), str(converted)], check=True)
    # Reserve/check in the Windows network stack. A WSL mirrored-mode reservation
    # can leave a host forwarding reservation even after its Linux socket closes.
    choose_port = "import socket; s=socket.socket(); s.bind(('127.0.0.1',0)); print(s.getsockname()[1]); s.close()"
    vnc_port = int(subprocess.check_output(["python.exe", "-c", choose_port], text=True, timeout=15))
    vnc_password = secrets.token_urlsafe(6)
    values = {
        ".encoding": "UTF-8", "config.version": "8", "virtualHW.version": "20", "displayName": "XJ380 GPU probe",
        "guestOS": "other-64", "firmware": "efi", "efi.secureBoot.enabled": "FALSE", "memsize": "1024",
        "numvcpus": "4", "cpuid.coresPerSocket": "4", "sata0.present": "TRUE", "sata0:0.present": "TRUE",
        "sata0:0.fileName": "system.vmdk", "sata0:0.deviceType": "disk", "svga.present": "TRUE",
        "svga.vramSize": "67108864", "mks.enable3d": "TRUE" if enable_3d else "FALSE",
        "ethernet0.present": "FALSE", "hpet0.present": "TRUE",
        "sound.present": "TRUE", "sound.virtualDev": "hdaudio", "sound.startConnected": "FALSE",
        "vmmouse.present": "TRUE",
        "serial0.present": "TRUE", "serial0.fileType": "file", "serial0.fileName": windows(work / "serial.log"),
        "serial0.startConnected": "TRUE", "serial0.tryNoRxLoss": "FALSE", "serial0.yieldOnMsrRead": "TRUE",
        "uuid.action": "create", "msg.autoAnswer": "TRUE", "tools.syncTime": "FALSE",
        "RemoteDisplay.vnc.enabled": "TRUE", "RemoteDisplay.vnc.ip": "127.0.0.1",
        "RemoteDisplay.vnc.port": str(vnc_port), "RemoteDisplay.vnc.password": vnc_password,
    }
    if renderer == "dx11":
        values.update({"mks.enableDX12Renderer": "FALSE", "mks.enableDX11Renderer": "TRUE"})
    vmx.write_text("".join(f'{key} = "{value}"\n' for key, value in values.items()))
    vmx_path = windows(vmx)
    with (work / "vmrun.log").open("wb") as log:
        attempted = False
        observer = None
        try:
            attempted = True
            subprocess.run([str(vmrun), "-T", "ws", "start", vmx_path, "nogui"], check=True,
                           stdout=log, stderr=subprocess.STDOUT, timeout=60)
            # Verify the actual listener is loopback-only before opening the
            # authenticated console. No guest tools or guest login API is used.
            query = ("Get-NetTCPConnection -State Listen -LocalPort " + str(vnc_port) +
                     " | Select-Object LocalAddress,LocalPort | ConvertTo-Json -Compress")
            listener = json.loads(subprocess.check_output(["powershell.exe", "-NoProfile", "-Command", query],
                                                         text=True, timeout=30))
            endpoints = listener if isinstance(listener, list) else [listener]
            assert endpoints and all(item["LocalAddress"] == "127.0.0.1" for item in endpoints), endpoints
            (work / "console.json").write_text(json.dumps({"transport": "RFB", "bind": "127.0.0.1",
                                                         "port": vnc_port}, indent=2) + "\n")
            observer = VncObserver("127.0.0.1", vnc_port, vnc_password)
            return desktop(observer, ("127.0.0.1", vnc_port, vnc_password), work / "serial.log")
        finally:
            try:
                if observer:
                    observer.close()
            finally:
                if attempted:
                    # Stop only the exact VMX created by this invocation.
                    try:
                        stopped = subprocess.run([str(vmrun), "-T", "ws", "stop", vmx_path, "hard"], stdout=log,
                                                 stderr=subprocess.STDOUT, timeout=30, check=False)
                        if stopped.returncode:
                            live = subprocess.check_output([str(vmrun), "-T", "ws", "list"], text=True, timeout=30)
                            assert vmx_path.casefold() not in {line.strip().casefold() for line in live.splitlines()}, \
                                "Owned VMware guest is still running after stop failed"
                    finally:
                        # Redact even when cleanup itself fails. Never return or print credentials.
                        vmx.write_text("\n".join(line for line in vmx.read_text().splitlines()
                                                 if not line.startswith(("RemoteDisplay.vnc.password", "RemoteDisplay.vnc.key"))) + "\n")
