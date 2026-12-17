"""Run Gallery's real permission-aware file operations and native UI on the host."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest
from native_text_test_support import prepare_native_text_headers

ROOT = Path(__file__).resolve().parents[1]
APP = ROOT / "user/gallery"
PAINT = ROOT / "user/xphoton"


class GalleryTests(unittest.TestCase):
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
             *[str(source) for source in sources], *flags, "-o", str(binary)],
            check=True, timeout=180)
        subprocess.run(
            [str(binary), str(directory)], check=True, timeout=90,
            env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0",
                 "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})

    def test_permissions_import_save_recovery_and_trash(self):
        with tempfile.TemporaryDirectory(prefix="xj380-gallery-library-") as temporary:
            self.compile_and_run(
                Path(temporary), "gallery_library_harness", [APP / "library.cpp"],
                ["-Wl,--wrap=write", "-Wl,--wrap=rename", "-Wl,--wrap=fsync",
                 "-Wl,--wrap=unlink", "-Wl,--wrap=opendir", "-Wl,--wrap=mkdir"])

    def test_native_app_consent_search_editing_and_input(self):
        with tempfile.TemporaryDirectory(prefix="xj380-gallery-app-") as temporary:
            directory = Path(temporary)
            prepare_native_text_headers(directory)
            for name in ("permission_types.h", "file_access.h", "xpermissions.h", "ime_utf8.h", "xime.h"):
                (directory / name).write_bytes((ROOT / "user/xapi/include" / name).read_bytes())
            gui = (ROOT / "user/xapi/include/xguiapi.h").read_text()
            keys = gui[gui.index("enum XAPI_SPECIAL_KEY"):gui.index("// 4-5")]
            messages = (ROOT / "user/xapi/include/libsys.h").read_text()
            (directory / "x3api.h").write_text(r'''
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include "xpermissions.h"
#include "permission_types.h"
#include "xime.h"
using UINT32 = uint32_t;
using UINT64 = uint64_t;
using INT64 = int64_t;
using HDLE = uint64_t;
#include "native_text_host_api.h"
using MsgPrcor = void (*)(UINT64, UINT64, UINT64);
struct XWINDOW { UINT32 width, height; char *title; unsigned char sets; };
struct XCOLORA { unsigned char Red, Green, Blue, Alpha; };
struct UserInfo { char name[64]; UserType user_type; };
struct XapiSystemStats { uint64_t memory_free_bytes; };
#define XWIN_NORMAL 0
#define XWIN_SUPPORT_RESIZEABLE 0x80
#define XAPI_FILE_DIALOG_OPEN 0
// The native stdio ABI exports these legacy macros. Gallery permission bits
// must remain independent of them regardless of include order.
#define READ 0x2
#define WRITE 0x4
void xapi_GetCurrentUser(UserInfo *);
void xapi_CreateWindow(HDLE *, XWINDOW *);
void xapi_SetIcon(HDLE, char *);
void SetMsgPrcor(HDLE, MsgPrcor);
void xapi_GetWindowSize(HDLE, UINT64 *, UINT64 *);
void xapi_DrawText(HDLE, UINT32, UINT32, char *, UINT32, UINT32);
void xapi_DrawRect(HDLE, UINT32, UINT32, UINT32, UINT32, UINT32, bool);
UINT64 xapi_CaptureScreen(XCOLORA *, UINT64, UINT32 *, UINT32 *);
UINT64 xapi_CalcTextWidth(char *, UINT32);
void xapi_WriteBufferA(HDLE, UINT32, UINT32, UINT32, UINT32, XCOLORA *);
void xapi_RefreshWindow(HDLE);
void xapi_Sleep(UINT64);
UINT64 xapi_GetTimeNano();
UINT64 xapi_GetSystemStats(XapiSystemStats *);
void xapi_GetPicSize(UINT32 *, UINT32 *, char *);
bool xapi_LoadPicture(XCOLORA *, UINT32, UINT32, char *);
UINT64 xapi_FileDialog(UINT64, char *, char *, char *, UINT64);
INT64 xapi_RequestSpecialPermission(uint64_t);
''' + keys + "\n" + "\n".join(re.findall(r"^#define MSG_.*$", messages, re.M)) + "\n")
            (directory / "xj380_i18n.h").write_text(r'''
#pragma once
#include "x3api.h"
inline int xj380_read_language() { return 1; }
inline const char *xj380_tr_key_lang(int, const char *key, const char *fallback)
{
    if (!strcmp(key, "gallery.text.required_permission_was_not_granted"))
        return "Required permission was not granted";
    return fallback;
}
''')
            self.compile_and_run(
                directory, "gallery_app_harness",
                [APP / "app.cpp", APP / "ui.cpp", APP / "library.cpp",
                 PAINT / "canvas.cpp", PAINT / "tools.cpp", PAINT / "history.cpp",
                 PAINT / "image_io.cpp", PAINT / "png_codec.cpp"])


if __name__ == "__main__":
    unittest.main()
