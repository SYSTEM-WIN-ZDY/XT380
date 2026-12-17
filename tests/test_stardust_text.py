"""Exercise StardustUI's real XJ380 text pipeline with trusted bundled fonts."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
FRAMEWORK = ROOT / "frameworks/StardustUI"


class StardustTextTests(unittest.TestCase):
    def test_reference_baseline_split_runs_overhangs_and_font_reload(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        fonts = [ROOT / "font/ttf/XJ380F.ttf", FRAMEWORK / "fonts/xiaolai.ttf",
                 ROOT / "font/ttf/XJ380C.ttf"]
        dejavu = Path("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf")
        if dejavu.exists():
            fonts.append(dejavu)
        with tempfile.TemporaryDirectory(prefix="xj380-stardust-text-") as directory:
            tmp = Path(directory)
            textbox = (FRAMEWORK / "src/components/textbox.cpp").read_text()
            signature = "int TextBox::get_line_height(unsigned int text_size) const"
            start = textbox.index(signature)
            end = textbox.index("{", start) + 1
            depth = 1
            while depth:
                depth += (textbox[end] == "{") - (textbox[end] == "}")
                end += 1
            (tmp / "textbox_line_height.inc").write_text(
                textbox[start:end].replace(signature, "static int textbox_line_height(unsigned int text_size)", 1))
            binary = tmp / "stardust-text"
            sources = [FRAMEWORK / name for name in ("src/file.cpp", "src/text/font.cpp",
                       "src/text/text_renderer.cpp", "src/text/truetype/face.cpp",
                       "src/text/rasterizer/rasterizer.cpp")]
            subprocess.run([compiler, "-std=c++17", "-O1", "-g", "-DXJ380", "-Wall", "-Wextra",
                            "-Werror", "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(tmp),
                            str(ROOT / "tests/stardust_text_harness.cpp"), *(str(p) for p in sources),
                            "-o", str(binary)], check=True, timeout=60)
            subprocess.run([str(binary), *(str(p) for p in fonts), str(tmp / "reload.ttf")],
                           check=True, timeout=120, env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0",
                                                      "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
