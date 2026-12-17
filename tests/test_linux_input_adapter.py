# SPDX-License-Identifier: Apache-2.0
"""Exercise the native adapter with both protocol backends and a fake XAPI."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_graphics_mouse_input import function_source

ROOT = Path(__file__).resolve().parents[1]


class LinuxInputAdapterTests(unittest.TestCase):
    def test_editor_lifetime_and_utf8(self):
        source = (ROOT / "user/wayland/main.cpp").read_text()
        functions = [function_source(source, signature) for signature in
                     ("void set_text_context(", "bool commit_native_text(")]
        with tempfile.TemporaryDirectory(prefix="xj380-ime-adapter-") as directory:
            path = Path(directory)
            (path / "adapter.inc").write_text("\n".join(functions))
            for backend in ("wayland", "x11"):
                with self.subTest(backend=backend):
                    args = ["-DXJ380_XWAYLAND_ADAPTER"] if backend == "x11" else []
                    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++11", "-Wall", "-Wextra", "-Werror",
                                    "-I", path, "-I", ROOT, *args, ROOT / "tests/linux_input_adapter_harness.cpp",
                                    "-o", path / backend], check=True)
                    subprocess.run([path / backend], check=True, timeout=5)


if __name__ == "__main__":
    unittest.main()
