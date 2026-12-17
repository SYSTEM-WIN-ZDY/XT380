"""Exercise inline SVG replaced layout and pixels through production NanoSVG."""

import ast
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import os
import subprocess
import tempfile
import unittest

from browser_host_build import ROOT, build_litehtml, include_flags, parser_link_flags, sanitizer_flags


class BrowserInlineSvgTests(unittest.TestCase):
    def test_inline_layout_current_color_mutation_and_bounded_decode(self):
        with tempfile.TemporaryDirectory(prefix="xj380-inline-svg-") as directory:
            work = Path(directory)
            objects = build_litehtml(work / "litehtml")
            tree = ast.parse((ROOT / "tools/gen_ninja.py").read_text())
            webp_sources = next(ast.literal_eval(node.value) for node in ast.walk(tree)
                                if isinstance(node, ast.Assign) and any(
                                    isinstance(target, ast.Name) and target.id == "webp_sources"
                                    for target in node.targets))
            flags = ["-O1", "-g", "-fno-pie", "-fno-builtin", *sanitizer_flags(),
                     "-I" + str(ROOT / "user/browser/third_party/libwebp")]

            def compile_webp(name):
                output = work / (name.replace("/", "-") + ".o")
                subprocess.run([os.environ.get("CC", "gcc"), "-std=c11", *flags, "-DNDEBUG", "-DHAVE_CONFIG_H",
                                "-c", str(ROOT / "user/browser/third_party/libwebp/src" / name),
                                "-o", str(output)], check=True, timeout=90)
                return output

            with ThreadPoolExecutor(max_workers=4) as pool:
                objects += list(pool.map(compile_webp, webp_sources))
            for name in ("user/browser/browser_image_decode.cpp", "user/browser/browser_inline_svg.cpp",
                         "tests/browser_inline_svg_harness.cpp"):
                output = work / (Path(name).stem + ".o")
                subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", *flags, *include_flags(),
                                "-c", str(ROOT / name), "-o", str(output)], check=True, timeout=90)
                objects.append(output)
            binary = work / "inline-svg"
            subprocess.run([os.environ.get("CXX", "g++"), "-no-pie", *sanitizer_flags(),
                            *map(str, objects), *parser_link_flags(), "-o", str(binary)], check=True, timeout=90)
            subprocess.run([str(binary)], check=True, timeout=30, env={**os.environ,
                           "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                           "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
