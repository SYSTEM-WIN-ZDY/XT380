"""Verify production calibrated layout against real font coverage under ASan/UBSan."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

class TextLayoutTests(unittest.TestCase):
    def test_real_fonts(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("host C++ compiler required")
        with tempfile.TemporaryDirectory(prefix="xj380-text-layout-") as directory:
            tmp = Path(directory)
            def stub(name, content):
                path = tmp / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(content)
            stub("proto.hpp", "#pragma once\n#include <cstdlib>\n#include <cstring>\nusing Rune=int;\nint chartorune(Rune*,const char*);\n")
            stub("math.hpp", "#pragma once\n#include <cmath>\n")
            stub("krlibc.h", "#pragma once\n#include <proto.hpp>\n")
            stub("cpu/lock.h", "#pragma once\n#include <mutex>\nusing spin_t=std::mutex;\n#define SPIN_INIT {}\ninline void spin_lock(spin_t*p){p->lock();}\ninline void spin_unlock(spin_t*p){p->unlock();}\n")
            stub("xtext.h", (ROOT / "include/xtext.h").read_text())
            stub("ttf_font.h", (ROOT / "include/ttf_font.h").read_text())
            api = (ROOT / "include/ttf.h").read_text().split("// Reference bounds", 1)[1].split("// font/ttf/", 1)[0]
            stub("ttf.h", "#pragma once\n#include <xtext.h>\n#include <ttf_font.h>\n"
                 "struct SHEET_BUFFER{unsigned char r,g,b,a;};\n"
                 "struct SHEET{void*buffer;unsigned width,height;};\n// Reference bounds" + api)
            binary = tmp / "text-layout"
            subprocess.run([compiler, "-std=c++17", "-O1", "-g", "-fsanitize=address,undefined",
                            "-fno-omit-frame-pointer", "-fno-pie", "-no-pie", "-I", str(tmp),
                            "-idirafter", str(ROOT / "include"),
                            str(ROOT / "tests/text_layout_harness.cpp"),
                            str(ROOT / "kernel/graphics2d/surface.cpp"), str(ROOT / "kernel/graphics2d/cpu.cpp"),
                            "-o", str(binary)], check=True)
            fonts = [ROOT / "font/ttf/XJ380F.ttf", ROOT / "font/ttf/XJ380C.ttf",
                     ROOT / "font/ttf/XJ380L.ttf", ROOT / "font/ttf/XJ380B.ttf",
                     ROOT / "frameworks/StardustUI/fonts/xiaolai.ttf",
                     Path("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf")]
            subprocess.run([str(binary), *map(str, filter(Path.exists, fonts))], check=True, timeout=120,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1", "UBSAN_OPTIONS": "halt_on_error=1"})

if __name__ == "__main__":
    unittest.main()
