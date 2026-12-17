"""Check real caption pixels, including translucent white overflow and clipping."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_window_paint import function

ROOT = Path(__file__).resolve().parents[1]


class WindowCaptionTests(unittest.TestCase):
    def test_real_font_halo_pixels_and_allocation_failure(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("host C++ compiler required")
        with tempfile.TemporaryDirectory(prefix="xj380-window-caption-") as directory:
            work = Path(directory)

            def stub(name, content):
                path = work / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(content)

            stub("proto.hpp", "#pragma once\n#include <cstdlib>\n#include <cstring>\n"
                 "using Rune=int;\nint chartorune(Rune*,const char*);\n")
            stub("math.hpp", "#pragma once\n#include <cmath>\n")
            stub("krlibc.h", "#pragma once\n#include <proto.hpp>\n")
            stub("cpu/lock.h", "#pragma once\n#include <mutex>\nusing spin_t=std::mutex;\n"
                 "#define SPIN_INIT {}\ninline void spin_lock(spin_t*p){p->lock();}\n"
                 "inline void spin_unlock(spin_t*p){p->unlock();}\n")
            api = (ROOT / "include/ttf.h").read_text().split("// Reference bounds", 1)[1].split("// font/ttf/", 1)[0]
            stub("ttf.h", "#pragma once\n#include <xtext.h>\n#include <ttf_font.h>\n"
                 "struct SHEET_BUFFER{unsigned char r,g,b,a;};\n"
                 "struct SHEET{void*buffer;unsigned width,height;};\n// Reference bounds" + api)
            caption = (ROOT / "graphics/window/windowm.cpp").read_text()
            begin = caption.index("static constexpr int CAPTION_FRAME_HEIGHT")
            end = caption.index("static bool redraw_window_frame_with_buffers", begin)
            stub("window_caption.inc", caption[begin:end])
            blend = (ROOT / "kernel/graphics2d/cpu.cpp").read_text()
            stub("coverage_blend.inc", function(blend, "G2DColor g2d_blend_coverage("))
            binary = work / "caption"
            subprocess.run([compiler, "-std=c++17", "-O1", "-g", "-fsanitize=address,undefined",
                            "-fno-omit-frame-pointer", "-fno-pie", "-no-pie", "-I", str(work),
                            "-idirafter", str(ROOT / "include"), str(ROOT / "tests/window_caption_harness.cpp"),
                            "-o", str(binary)], check=True)
            subprocess.run([str(binary), str(ROOT / "font/ttf/XJ380F.ttf"), str(ROOT / "font/ttf/XJ380C.ttf")],
                           check=True, timeout=60,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
