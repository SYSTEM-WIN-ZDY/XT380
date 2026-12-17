"""Exercise xPhoton's real rasterizer, transactions, codecs and GUI event logic."""
import importlib.util
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest
from unittest import mock
from native_text_test_support import prepare_native_text_headers

ROOT = Path(__file__).resolve().parents[1]
APP = ROOT / "user/xphoton"


class XphotonTests(unittest.TestCase):
    def compile_and_run(self, directory, harness, sources, flags=()):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        binary = directory / harness
        (directory / "math.hpp").write_text("#pragma once\n#include <cmath>\n")
        subprocess.run(
            [compiler, "-std=c++11", "-O1", "-g", "-Wall", "-Wextra", "-pthread",
             "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
             "-I", str(directory), "-I", str(ROOT / "user/include"), str(ROOT / f"tests/{harness}.cpp"),
             *[str(APP / source) for source in sources], *flags, "-o", str(binary)],
            check=True, timeout=180)
        subprocess.run([str(binary), str(directory)], check=True, timeout=60,
                       env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0",
                            "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})

    def test_raster_history_viewport_codec_and_failed_save(self):
        with tempfile.TemporaryDirectory(prefix="xj380-xphoton-core-") as directory:
            self.compile_and_run(
                Path(directory), "xphoton_core_harness",
                ["canvas.cpp", "tools.cpp", "history.cpp", "image_io.cpp", "png_codec.cpp"],
                ["-Wl,--wrap=malloc", "-Wl,--wrap=rename", "-Wl,--wrap=write", "-Wl,--wrap=fsync"])

    def test_gui_input_dialogs_selection_and_message_queue(self):
        with tempfile.TemporaryDirectory(prefix="xj380-xphoton-app-") as directory:
            tmp = Path(directory)
            prepare_native_text_headers(tmp)
            (tmp / "xclipboard.h").write_text((ROOT / "include/xclipboard.h").read_text())
            (tmp / "file_access.h").write_bytes((ROOT / "user/xapi/include/file_access.h").read_bytes())
            (tmp / "xpermissions.h").write_bytes((ROOT / "user/xapi/include/xpermissions.h").read_bytes())
            messages = (ROOT / "user/xapi/include/libsys.h").read_text()
            gui = (ROOT / "user/xapi/include/xguiapi.h").read_text()
            keys = gui[gui.index("enum XAPI_SPECIAL_KEY"):gui.index("// 4-5")]
            (tmp / "x3api.h").write_text(r'''
#pragma once
#include <cstdint>
#include "xpermissions.h"
using UINT32 = uint32_t;
using UINT64 = uint64_t;
using INT64 = int64_t;
using HDLE = uint64_t;
#include "native_text_host_api.h"
using MsgPrcor = void (*)(UINT64, UINT64, UINT64);
struct XWINDOW { UINT32 width, height; char *title; unsigned char sets; };
struct XCOLORA { unsigned char Red, Green, Blue, Alpha; };
struct XImeContext { unsigned size, version; UINT64 window, control, flags; };
struct UserInfo { char name[64]; int user_type; };
void xapi_GetCurrentUser(UserInfo *);
#define XIME_ABI_VERSION 1
#define XWIN_NORMAL 0
#define XWIN_SUPPORT_RESIZEABLE 0x80
#define XAPI_FILE_DIALOG_OPEN 0
#define XAPI_FILE_DIALOG_SAVE 1
void xapi_CreateWindow(HDLE *, XWINDOW *);
void xapi_SetIcon(HDLE, char *);
void SetMsgPrcor(HDLE, MsgPrcor);
void xapi_SetWindowTitle(HDLE, char *);
void xapi_GetWindowSize(HDLE, UINT64 *, UINT64 *);
void xapi_DrawText(HDLE, UINT32, UINT32, char *, UINT32, UINT32);
void xapi_DrawRect(HDLE, UINT32, UINT32, UINT32, UINT32, UINT32, bool);
UINT64 xapi_CaptureScreen(XCOLORA *, UINT64, UINT32 *, UINT32 *);
UINT64 xapi_CalcTextWidth(char *, UINT32);
void xapi_WriteBufferA(HDLE, UINT32, UINT32, UINT32, UINT32, XCOLORA *);
void xapi_RefreshWindow(HDLE);
void xapi_Sleep(UINT64);
void xapi_GetPicSize(UINT32 *, UINT32 *, char *);
bool xapi_LoadPicture(XCOLORA *, UINT32, UINT32, char *);
UINT64 xapi_FileDialog(UINT64, char *, char *, char *, UINT64);
int xapi_ImeSetContext(const XImeContext *);
''' + "\n".join(re.findall(r"^#define\s+MSG_\w+\s+\d+.*$", messages, re.M)) + "\n" + keys)
            (tmp / "xj380_i18n.h").write_text(r'''
#pragma once
inline int xj380_read_language() { return 0; }
inline const char *xj380_tr_key_lang(int, const char *, const char *fallback) { return fallback; }
''')
            self.compile_and_run(
                tmp, "xphoton_app_harness",
                ["app.cpp", "ui.cpp", "canvas.cpp", "tools.cpp", "history.cpp", "image_io.cpp", "png_codec.cpp"])

    def test_build_startup_codec_dependencies_and_image_staging(self):
        with tempfile.TemporaryDirectory(prefix="xj380-xphoton-graph-") as directory:
            tmp = Path(directory)
            graph = tmp / "build.ninja"
            subprocess.run(["python3", str(ROOT / "tools/gen_ninja.py"), "--out", str(graph)],
                           cwd=ROOT, check=True)
            text = graph.read_text()
            edge = re.search(r"build out/xphoton\.elf: user_ld (.*?)(?=\n[^ ])", text, re.S).group(0)
            self.assertIn("out/xapi/start.cpp.o", edge)
            self.assertNotIn("out/xapi/constart.cpp.o", edge)
            for source in APP.glob("*.cpp"):
                self.assertIn(f"user/xphoton/{source.name}", text)
                self.assertIn(f"out/xphoton/{source.stem}.o", edge)
            self.assertIn("third_party/litehtml/containers/test/lodepng.cpp", text)
            spec = importlib.util.spec_from_file_location("xphoton_staging", ROOT / "tools/ninja_build.py")
            staging = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(staging)
            with mock.patch.object(staging, "cp") as copy, mock.patch.object(staging, "cp_glob"):
                staging.copy_system_apps(tmp)
                staging.copy_common_assets(tmp)
                copy.assert_any_call(ROOT / "out/xphoton.elf", tmp / "apps/builtin/xphoton/xphoton.elf")
                copy.assert_any_call(APP / "assets/xphoton.png", tmp / "system/resources/icon")
            self.assertTrue((APP / "assets/xphoton.png").read_bytes().startswith(b"\x89PNG\r\n\x1a\n"))
            self.assertIn('path: b"/apps/builtin/xphoton/xphoton.elf"',
                          (ROOT / "user/launcher/launcher.rs").read_text())


if __name__ == "__main__":
    unittest.main()
