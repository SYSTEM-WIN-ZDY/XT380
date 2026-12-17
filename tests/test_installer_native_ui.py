# SPDX-License-Identifier: Apache-2.0
"""Actual native SDK/model/UI loop with thread-affinity and wire-format checks."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from i18n_test_support import prepare_i18n
from native_text_test_support import prepare_native_text_headers

ROOT = Path(__file__).resolve().parents[1]


class InstallerNativeUiTests(unittest.TestCase):
    def test_actual_wrappers_controller_callback_queue_and_ui_loop(self):
        if not shutil.which("clang++"):
            self.skipTest("clang++ is required")
        with tempfile.TemporaryDirectory(prefix="xj380-installer-native-ui-") as temporary:
            work = Path(temporary)
            prepare_native_text_headers(work)
            prepare_i18n(work)
            (work / "installer").mkdir()
            shutil.copyfile(ROOT / "user/xapi/include/installer_native.h", work / "installer_native.h")
            shutil.copyfile(ROOT / "include/installer/native_protocol.h", work / "installer/native_protocol.h")
            (work / "krlibc.h").write_text("""#pragma once
#include <cstdio>
#include <cstring>
#include <cstdint>
""")
            (work / "xj380_i18n.h").write_text("""#pragma once
#include "host_i18n.h"
static inline int xj380_read_language() { return 1; }
static inline char *xj380_tr_lang(int language, const char *zh, const char *en)
{ return const_cast<char *>(language == 1 ? en : zh); }
""")
            (work / "x3api.h").write_text("""#pragma once
using UINT64 = unsigned long long;
using INT64 = long long;
using UINT32 = unsigned int;
using HDLE = unsigned long long;
#include "native_text_host_api.h"
enum UserType { XUT_Admin };
struct UserPermisson { unsigned mask; };
static inline unsigned user_type_permission_mask(UserType) { return 127; }
static inline unsigned user_permission_mask(UserPermisson value) { return value.mask; }
struct XWINDOW { UINT64 width, height; char *title; unsigned char sets; };
using MsgPrcor = void (*)(UINT64, UINT64, UINT64);
#define XWIN_FULL_SCR 1
#define MSG_LBUTTON 2
#define MSG_RESIZE 8
#define MSG_KEYDOWN 10
#define XPOWER_SHUTDOWN 2
void xapi_DrawSWText(HDLE,int,int,char *,UINT32);
void xapi_DrawRect(HDLE,int,int,int,int,UINT32,bool);
UINT64 xapi_GetCurrentPermissions(UserPermisson *);
UINT64 xapi_LiftPermissions(UserType);
void xapi_RefreshWindow(HDLE);
UINT64 xapi_PowerAction(UINT64);
void xapi_CreateWindow(HDLE *,XWINDOW *);
void xapi_GetWindowSize(HDLE,UINT64 *,UINT64 *);
void SetMsgPrcor(HDLE,MsgPrcor);
void xapi_Sleep(UINT64);
void xapi_CloseWindow(HDLE);
""")
            keys = (ROOT / "user/xapi/include/xguiapi.h").read_text()
            begin = keys.index("XKEY_ESC = 128")
            end = keys.index("};", begin)
            with (work / "x3api.h").open("a") as header:
                header.write("enum {" + keys[begin:end] + "};\n")
            environment = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=1",
                               UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
            flags = ["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-pthread",
                     "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(work),
                     "-I", str(ROOT / "user/include")]
            sdk = work / "sdk.o"
            result = subprocess.run(flags + ["-c", str(ROOT / "user/xapi/installer_native.cpp"), "-o", str(sdk)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            binary = work / "native-ui"
            result = subprocess.run(flags + [str(ROOT / "tests/installer_native_ui_harness.cpp"), str(sdk),
                                             "-o", str(binary)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            for scenario in ("sdk", "model", "input", "ui", "keyboard", "unavailable", "denied", "query-failure", "unknown"):
                with self.subTest(scenario=scenario):
                    result = subprocess.run([str(binary), scenario], env=environment,
                                            capture_output=True, text=True, timeout=30)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    self.assertIn("native installer UI scenario passed", result.stdout)

    def test_protocol_sdk_mirrors_and_provider_runtime_allowlist(self):
        expected = (ROOT / "include/installer/native_protocol.h").read_bytes()
        for path in ("OpenXJ380/include/installer/native_protocol.h",
                     "user/xapi/include/installer/native_protocol.h",
                     "OpenXJ380/user/xapi/include/installer/native_protocol.h"):
            self.assertEqual((ROOT / path).read_bytes(), expected)
        for path in ("installer_native.cpp", "include/installer_native.h"):
            self.assertEqual((ROOT / "user/xapi" / path).read_bytes(),
                             (ROOT / "OpenXJ380/user/xapi" / path).read_bytes())
        generator = (ROOT / "OpenXJ380/tools/gen_ninja.py").read_text()
        self.assertIn('ROOT / "user/xapi/installer_native.cpp",', generator)


if __name__ == "__main__":
    unittest.main()
