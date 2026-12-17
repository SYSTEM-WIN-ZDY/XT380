"""Drive the production wireless panel with deterministic XNet and window adapters."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class CtrlmenuWifiTests(unittest.TestCase):
    def test_hotspot_selection_and_password_lifecycle(self):
        with tempfile.TemporaryDirectory(prefix="xj380-ctrlmenu-wifi-") as directory:
            work = Path(directory)
            for name in ("xauth.h", "xime.h", "xnet.h", "xnet_manager.h", "xnet_wifi.h", "xpaint.h", "permission_types.h"):
                (work / name).write_bytes((ROOT / "user/xapi/include" / name).read_bytes())
            source = (ROOT / "user/ctrlmenu/cm_wifi.cpp").read_text()
            (work / "cm_wifi_production.inc").write_text(re.sub(r"^#include.*$", "", source, flags=re.M))
            binary = work / "wifi-ui"
            subprocess.run(["g++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-pie", "-no-pie", "-I", str(work),
                            str(ROOT / "tests/ctrlmenu_wifi_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
