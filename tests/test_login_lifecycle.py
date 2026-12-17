"""Exercise the production login UI with separate app and message threads."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from i18n_test_support import prepare_i18n


ROOT = Path(__file__).resolve().parents[1]

XAPI_STUB = r"""
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
using HDLE = uint64_t;
using UINT64 = uint64_t;
using INT64 = int64_t;
using UINT32 = uint32_t;
using INT32 = int32_t;
#include "xtext.h"
struct XTextRect { INT32 x, y, width, height; };
using MsgPrcor = void (*)(UINT64, UINT64, UINT64);
struct XCOLOR { uint8_t Red, Green, Blue; };
struct XCOLORA { uint8_t Red, Green, Blue, Alpha; };
struct XWINDOW { UINT32 width, height; char *title; uint8_t sets; };
struct LoginUserInfo { char name[64]; };
struct XFILE { void *buffer; UINT64 length; };
enum { XWIN_LOGIN = 5, XKEY_BACKSPACE = 129, XKEY_TAB, XKEY_ENTER };
enum { MSG_CHAR = 1, MSG_SPCHAR, MSG_LBUTTON };
void xapi_CreateWindow(HDLE *, XWINDOW *);
void xapi_SetWindowTitle(HDLE, char *);
void xapi_GetWindowSize(HDLE, UINT64 *, UINT64 *);
void SetMsgPrcor(HDLE, MsgPrcor);
void xapi_CloseWindow(HDLE);
void xapi_Sleep(UINT64);
UINT64 xapi_GetTimeNano();
UINT64 xapi_UserOobeRequired();
UINT64 xapi_UserList(LoginUserInfo *, UINT64);
UINT64 xapi_UserLogin(const char *, const char *);
UINT64 xapi_UserCreateFirst(const char *, const char *);
XFILE *xapi_OpenFile(const char *);
void xapi_CloseFile(XFILE *);
void xapi_GetPicSize(UINT32 *, UINT32 *, const char *);
void xapi_DrawPicture(HDLE, UINT32, UINT32, UINT32, UINT32, char *);
void xapi_DrawRect(HDLE, UINT32, UINT32, UINT32, UINT32, UINT32, bool);
void xapi_DrawTextTop(HDLE, INT32, INT32, char *, UINT32, UINT32);
void xapi_DrawTextInRect(HDLE, INT32, INT32, INT32, INT32, char *, UINT32, UINT32);
void xapi_DrawMonoTextTop(HDLE, INT32, INT32, char *, UINT32);
INT64 xapi_GetTextMetrics(const XTextStyle *, const char *, XTextMetrics *);
INT64 xapi_GetTextPosition(const XTextStyle *, const char *, UINT32, INT32 *);
INT64 xapi_DrawTextEx(HDLE, INT32, INT32, const char *, const XTextStyle *, UINT32, const XTextRect *);
void xapi_ReadBufferA(HDLE, UINT32, UINT32, UINT32, UINT32, XCOLOR *);
void xapi_WriteBufferA(HDLE, UINT32, UINT32, UINT32, UINT32, XCOLORA *);
void xapi_RefreshWindow(HDLE);
void xapi_RefreshPartWindow(HDLE, UINT32, UINT32, UINT32, UINT32);
"""

JSON_STUB = r"""
#pragma once
enum { XAPI_JSON_PARSE_OK, XAPI_JSON_VALUE_OBJECT, XAPI_JSON_VALUE_STRING };
struct XJsonValue { int type; union { char *stringValue; } as; };
struct XJsonDocument { XJsonValue *root; };
inline int xapi_parseJson(const char *, XJsonDocument *) { return -1; }
inline XJsonValue *xapi_jsonObjectGet(XJsonValue *, const char *) { return nullptr; }
inline void xapi_freeJsonDocument(XJsonDocument *) {}
"""

I18N_STUB = r"""
#pragma once
#include "host_i18n.h"
int xapi_GetLoginLanguage(const char *);
inline int xj380_read_language() { return XJ380_LANGUAGE_ZH_CN; }
inline char *xj380_tr_lang(int, const char *zh, const char *) { return const_cast<char *>(zh); }
"""


class LoginLifecycleTests(unittest.TestCase):
    def test_success_failure_queued_input_and_close_publication(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-login-lifecycle-") as directory:
            tmp = Path(directory)
            prepare_i18n(tmp)
            for name, content in (("x3api.h", XAPI_STUB), ("xapi_json.h", JSON_STUB),
                                  ("xj380_i18n.h", I18N_STUB)):
                (tmp / name).write_text(content)
            (tmp / "xtext.h").write_bytes((ROOT / "user/xapi/include/xtext.h").read_bytes())
            binary = tmp / "login-test"
            subprocess.run([compiler, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-fno-pie", "-no-pie",
                            "-pthread", "-I", str(tmp), "-I", str(ROOT / "user/include"), str(ROOT / "tests/login_lifecycle_harness.cpp"),
                            "-o", str(binary)], check=True)
            for language in range(7):
                for mode in ("login", "oobe"):
                    for submit in ("enter", "special-enter", "mouse", "mouse-top"):
                        for failure in ("success", "retry"):
                            with self.subTest(language=language, mode=mode, submit=submit, failure=failure):
                                subprocess.run([str(binary), mode, submit, failure, str(language)],
                                               check=True, timeout=15,
                                               env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0",
                                                    "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
