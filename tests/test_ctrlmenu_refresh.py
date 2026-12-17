"""Run ctrlmenu's actual event publication and paint scheduling against adapters."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def function(source, signature):
    start = source.index(signature)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


class CtrlmenuRefreshTests(unittest.TestCase):
    def test_damage_transactions_coalescing_and_retry(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        graph = (ROOT / "user/ctrlmenu/cm_graph.cpp").read_text()
        settings = (ROOT / "user/ctrlmenu/cm_settings.cpp").read_text()
        main = (ROOT / "user/ctrlmenu/ctrlmenu.cpp").read_text()
        functions = "\n\n".join(function(graph, signature) for signature in (
            "HDLE ctrlmenu_draw_handle()", "void ctrlmenu_invalidate(", "void ctrlmenu_reset_controls()",
            "XPaintControl *ctrlmenu_control(", "UINT64 ctrlmenu_control_id(", "static bool restore_background(",
            "static XTextRect ctrlmenu_clock_rect()", "void draw_background()", "void draw_background_body()", "void draw_background_time()",
            "void ctrlmenu_render_pending()"))
        functions += "\n" + function(main, "void ctrlmenu_MessagePrcor(")
        functions += "\n" + function(settings, "void ctrlmenu_settings_scroll(")
        with tempfile.TemporaryDirectory(prefix="xj380-ctrlmenu-refresh-") as directory:
            tmp = Path(directory)
            (tmp / "xpaint.h").write_text((ROOT / "include/xpaint.h").read_text())
            (tmp / "cm_events.h").write_text((ROOT / "user/ctrlmenu/cm_events.h").read_text())
            (tmp / "ctrlmenu_functions.inc").write_text(functions)
            binary = tmp / "ctrlmenu-refresh"
            subprocess.run([compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                            "-Wno-unused-parameter", "-Wno-unused-function", "-fsanitize=address,undefined",
                            "-fno-pie", "-no-pie", "-I", str(tmp),
                            str(ROOT / "tests/ctrlmenu_refresh_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=60,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
