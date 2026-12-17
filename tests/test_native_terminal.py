"""Run the native terminal's real parser, renderer and event queue under ASan/UBSan."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from test_login_lifecycle import XAPI_STUB

ROOT = Path(__file__).resolve().parents[1]

EXTRA_API = r'''
#include <sys/wait.h>
#include <unistd.h>
enum { XWIN_NORMAL = 0, XWIN_SUPPORT_RESIZEABLE = 0x80, MSG_RESIZE = 8 };
struct UserInfo { unsigned user_type; };
struct XImeContext {
    unsigned size, version; HDLE window; unsigned control, flags; int caret_x, caret_y;
};
enum { XIME_ABI_VERSION = 1, XIME_CONTEXT_ENABLED = 1 };
void xapi_GetCurrentUser(UserInfo *);
void xapi_SetIcon(HDLE, const char *);
void xapi_ImeSetContext(const XImeContext *);
void xapi_ReadBuffer(HDLE, UINT32, UINT32, UINT32, UINT32, XCOLOR *);
void xapi_WriteBuffer(HDLE, UINT32, UINT32, UINT32, UINT32, XCOLOR *);
inline const char *xapi_Translate(int, const char *, const char *fallback) { return fallback; }
'''


class NativeTerminalTests(unittest.TestCase):
    def test_resize_wrap_input_output_and_ansi(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-native-terminal-") as directory:
            work = Path(directory)
            (work / "x3api.h").write_text(XAPI_STUB + EXTRA_API)
            (work / "xtext.h").write_bytes((ROOT / "user/xapi/include/xtext.h").read_bytes())
            (work / "ime_utf8.h").write_bytes((ROOT / "user/xapi/include/ime_utf8.h").read_bytes())
            (work / "xi18n.h").write_text('#pragma once\n#include "xj380_i18n.h"\n')
            (work / "xj380_i18n.h").write_text(
                "#pragma once\nenum { XJ380_LANGUAGE_ZH_CN, XJ380_LANGUAGE_EN_US };\n"
                "inline int xj380_read_language() { return XJ380_LANGUAGE_EN_US; }\n")
            for name in ("st_proto.h", "convert.h", "gh_sign.h", "terminal_screen.h",
                         "shell_main.cpp", "shell_ui.cpp", "shell_tam.cpp"):
                source = (ROOT / "user/shell" / name).read_text()
                source = source.replace('"../xapi/include/x3api.h"', '"x3api.h"')
                source = source.replace('#include "../xapi/include/krlibc.h"', "")
                (work / name).write_text(source)
            binary = work / "terminal"
            subprocess.run([
                compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-Wno-write-strings", "-Wno-unused-parameter", "-fsanitize=address,undefined",
                "-fno-omit-frame-pointer", "-fno-pie", "-no-pie", "-I", str(work),
                "-I", str(ROOT / "user/include"), str(ROOT / "tests/native_terminal_harness.cpp"),
                "-o", str(binary),
            ], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
