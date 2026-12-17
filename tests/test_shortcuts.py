"""Exercise production shortcut parsing, launch policy and RGBA icon caching."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest
from test_desktop_clicks import function

ROOT = Path(__file__).resolve().parents[1]


class ShortcutTests(unittest.TestCase):
    def test_parser_resolution_launch_and_icons(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-shortcuts-") as directory:
            tmp = Path(directory)
            for name in ("xshortcut.h", "xapi_json.h", "xlaunch.h"):
                source = (ROOT / "user/xapi/include" / name).read_text()
                source = re.sub(r'^#include "\./liballoc/alloc.h".*$', '', source, flags=re.M)
                (tmp / name).write_text(source)
            shutil.copy2(ROOT / "user/xapi/include/ime_utf8.h", tmp / "ime_utf8.h")
            shutil.copy2(ROOT / "user/include/shortcut_field.h", tmp / "shortcut_field.h")
            sources = ["user/xapi/algorithm/json_impl.inc", "user/xapi/shortcut.cpp",
                       "user/xapi/shortcut_icon.cpp", "user/xapi/launch.cpp"]
            production = "\n\n".join(re.sub(r'^#include.*$', '', (ROOT / path).read_text(), flags=re.M)
                                       for path in sources)
            (tmp / "shortcut_production.inc").write_text(production)
            desktop = (ROOT / "user/desktop/desktop.cpp").read_text()
            begin = desktop.index("static bool seed_desktop_shortcuts()")
            end = desktop.index("static void poll_desktop_directory()", begin)
            (tmp / "desktop_seed.inc").write_text(function(desktop, "static int saved_icon_slot(") + "\n" +
                                                   desktop[begin:end].replace("/system/resources/shortcuts", "templates"))
            (tmp / "templates").mkdir()
            shutil.copy2(ROOT / "resources/shortcuts/浏览器.jlo", tmp / "templates/浏览器.jlo")
            binary = tmp / "shortcuts"
            subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                            "-I", str(tmp), str(ROOT / "tests/shortcuts_harness.cpp"), "-o", str(binary)],
                           check=True)
            subprocess.run([str(binary), str(tmp)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
