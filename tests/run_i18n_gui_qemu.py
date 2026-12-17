#!/usr/bin/env python3
"""Check ordinary signup/login and application launches in an owned FAT fixture."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time

from run_app_text_audit import Guest, ROOT, run


class GuiGuest(Guest):
    def desktop(self):
        self.wait(lambda text: re.search(r"graphics: desktop launch pid=[0-9]+", text) and
                  re.search(r"graphics: dock launch attempt=[0-9]+ pid=[0-9]+", text), timeout=150)
        time.sleep(3)

    def close(self):
        super().close()
        assert self.process.returncode == 0, self.process.returncode


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True)
    parser.add_argument("--artifact-dir", type=Path, required=True)
    args = parser.parse_args()
    os.environ["PATH"] = str(ROOT) + os.pathsep + os.environ.get("PATH", "")
    original = hashlib.sha256(args.image.read_bytes()).hexdigest()
    evidence = args.artifact_dir.resolve()
    evidence.mkdir(parents=True, exist_ok=True)
    result = {"signup": False, "password_login": False, "file_managers": 0,
              "permission_approvals": 0, "kernel_probe": False, "ready_override": False}
    with tempfile.TemporaryDirectory(prefix="xj380-i18n-gui-") as directory:
        work = Path(directory)
        image = work / "system.img"
        run("cp", "--reflink=auto", "--sparse=always", args.image, image)
        # Only this disposable copy is changed. Signup runs the production UI,
        # sealed authentication, profile initialization and desktop startup.
        for suffix in ("", ".pending", ".commit"):
            subprocess.run(["mdel", "-i", str(image) + "@@1048576", "::/system/config/usereg.dat" + suffix],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for phase in ("signup", "password_login"):
            folder = evidence / phase
            folder.mkdir(exist_ok=True)
            guest = GuiGuest(image, work, folder)
            try:
                guest.wait(lambda text: "Creating User Process. Process Name: login" in text, timeout=150)
                time.sleep(3)
                guest.screenshot("login")
                if phase == "signup":
                    guest.type("i18nuser")
                    guest.key("tab")
                    guest.type("framepass123")
                    guest.key("tab")
                guest.type("framepass123")
                guest.key("ret")
                guest.desktop()
                guest.screenshot("desktop")
                result[phase] = True
                if phase == "password_login":
                    marker = "Creating User Process. Process Name: fmanager"
                    for index in range(15):
                        before = guest.serial().count(marker)
                        guest.click(286, 12)
                        guest.wait(lambda text: text.count(marker) > before, timeout=40)
                        time.sleep(1)
                        for _ in range(3):
                            if not guest.permission():
                                break
                            result["permission_approvals"] += 1
                        result["file_managers"] = index + 1
                    guest.screenshot("fifteen-file-managers")
                    guest.click(321, 12)
                    guest.wait(lambda text: "Creating User Process. Process Name: ctrlmenu" in text, timeout=40)
                    time.sleep(2)
                    guest.screenshot("control-center")
                    guest.click(600, 88)
                    time.sleep(1)
                    guest.click(110, 235)
                    time.sleep(1)
                    guest.screenshot("appearance")
                    guest.click(460, 88)
                    time.sleep(1)
                    guest.screenshot("apps")
                text = guest.serial()
                for failure in ("Page fault virtual address (cr2)", "Kernel Panic", "startup timed out"):
                    assert failure not in text, failure
            except Exception:
                guest.screenshot("failure")
                raise
            finally:
                guest.close()
        result["source_image_unchanged"] = hashlib.sha256(args.image.read_bytes()).hexdigest() == original
        assert result["source_image_unchanged"]
        result["status"] = "PASS"
        (evidence / "verification.json").write_text(json.dumps(result, indent=2))
        print("PASS: ordinary signup, password login, 15 file managers and Control Center", flush=True)


if __name__ == "__main__":
    main()
