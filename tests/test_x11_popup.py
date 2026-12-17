# SPDX-License-Identifier: Apache-2.0
"""Exercise XWM popup classification and native publication without a running display."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_graphics_mouse_input import function_source


ROOT = Path(__file__).resolve().parents[1]


class X11PopupTests(unittest.TestCase):
    def test_x11_focus_placement_and_native_publication(self):
        self.assertEqual((ROOT / "include/xwindow_control.h").read_bytes(),
                         (ROOT / "user/xapi/include/xwindow_control.h").read_bytes())
        header = (ROOT / "include/graphics/window/window.h").read_text()
        native = (ROOT / "graphics/window/windowm.cpp").read_text()
        with tempfile.TemporaryDirectory(prefix="xj380-x11-popup-") as directory:
            work = Path(directory)
            (work / "publication.inc").write_text("\n".join([
                function_source(header, "static inline bool window_has_server_frame("),
                function_source(native, "static int popup_origin("),
                function_source(native, "bool publish_normal_window("),
                function_source(native, "static bool window_can_alt_tab("),
            ]))
            binary = work / "popup"
            subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-O1", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-pie", "-no-pie", "-I", str(work),
                            str(ROOT / "tests/x11_popup_harness.cpp"), str(ROOT / "OpenXJ380/user/x11/xwm.cpp"),
                            "-o", str(binary)], check=True, timeout=60)
            subprocess.run([str(binary)], check=True, timeout=15,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
