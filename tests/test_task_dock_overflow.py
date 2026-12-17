"""Run the production dock layout, painting and pointer capture with sanitizers."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class TaskDockOverflowTests(unittest.TestCase):
    def test_layout_and_interaction(self):
        desktop = (ROOT / "graphics/desktop.cpp").read_text()
        sheet = (ROOT / "include/graphics/sheet.h").read_text()
        start = desktop.index("TASK_DOCK_BLOCK tmp_dock_block")
        end = desktop.index("void draw_app_message_box(", start)
        blend = desktop[desktop.index("SHEET_BUFFER LCD_AlphaBlend("):desktop.index("void draw_logo(")]
        block = sheet[sheet.index("struct TASK_DOCK_BLOCK\n{"):sheet.index("// graphics/draw.cpp")]
        block = block[:block.index("};") + 2]
        with tempfile.TemporaryDirectory(prefix="xj380-dock-overflow-") as directory:
            work = Path(directory)
            (work / "graphics").mkdir()
            (work / "graphics/task_dock_layout.h").symlink_to(ROOT / "include/graphics/task_dock_layout.h")
            (work / "dock.inc").write_text(blend + desktop[start:end])
            (work / "dock_block.inc").write_text(block)
            executable = work / "dock"
            subprocess.run([
                os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                "-Wno-missing-field-initializers", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                "-fno-pie", "-no-pie", "-g", "-I", str(work),
                str(ROOT / "tests/task_dock_overflow_harness.cpp"), "-o", str(executable),
            ], cwd=ROOT, check=True)
            subprocess.run([str(executable)], cwd=ROOT, check=True,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})


if __name__ == "__main__":
    unittest.main()
