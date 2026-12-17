"""Exercise the pre-login language service and its real XAPI wrapper."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_ctrlmenu_refresh import function

ROOT = Path(__file__).resolve().parents[1]


class LoginLanguageTests(unittest.TestCase):
    def test_saved_preferences_seed_fallback_and_session_boundary(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        native = (ROOT / "special/xtui.cpp").read_text()
        runtime = (ROOT / "user/xapi/xlanguage.cpp").read_text()
        with tempfile.TemporaryDirectory(prefix="xj380-login-language-") as directory:
            work = Path(directory)
            source = "\n\n".join(function(native, marker) for marker in (
                "static bool login_language_file(", "static int login_default_language(",
                "static bool login_language_json_bounded(",
                "static int login_account_language(", "uint64_t do_xapi_GetLoginLanguage("))
            (work / "native.inc").write_text(source)
            (work / "runtime.inc").write_text(function(runtime, 'extern "C" int xapi_GetLoginLanguage('))
            binary = work / "login-language"
            subprocess.run([compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                            "-I", str(work), "-I", str(ROOT),
                            str(ROOT / "tests/login_language_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
