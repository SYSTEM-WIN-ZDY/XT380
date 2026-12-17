"""Exercise screenshot ABI, composed-frame exclusion, and the real BMP writer."""

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


def section(path, start, end):
    source = (ROOT / path).read_text(encoding="utf-8")
    begin = source.index(start)
    return source[begin:source.index(end, begin)]


class ScreenCaptureTests(unittest.TestCase):
    def run_harness(self, source, headers=None):
        compiler = shutil.which("c++")
        if compiler is None:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-screen-capture-") as directory:
            tmp = Path(directory)
            for name, content in (headers or {}).items():
                (tmp / name).write_text(content, encoding="utf-8")
            harness = tmp / "test.cpp"
            binary = tmp / "test"
            harness.write_text(source, encoding="utf-8")
            subprocess.run(
                [compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(tmp),
                 str(harness), "-o", str(binary)],
                check=True,
            )
            subprocess.run([str(binary)], cwd=tmp, check=True, timeout=20)

    def test_number_wrappers_and_both_kernel_dispatchers(self):
        for name in (
            "include/syscall/pxapi.h", "user/xapi/include/libsys.h",
            "OpenXJ380/include/syscall/pxapi.h", "OpenXJ380/user/xapi/include/libsys.h",
        ):
            macros = dict(re.findall(r"^#define\s+(XAPI_\w+)\s+(\d+)\b", (ROOT / name).read_text(), re.M))
            self.assertEqual(macros["XAPI_SET_SECRET"], "7486", name)
            self.assertEqual([key for key, value in macros.items() if value == "7486"], ["XAPI_SET_SECRET"])
            self.assertEqual(macros["XAPI_IME_USER_DATA"], "7485", name)

        wrappers = []
        dispatchers = []
        for prefix in ("", "OpenXJ380/"):
            wrappers.append(section(prefix + "user/xapi/libsys.cpp", 'extern "C" INT64 xapi_SetSecret',
                                    'extern "C" uint64_t __stack_chk_guard'))
            header = (ROOT / (prefix + "user/xapi/include/xtuiapi.h")).read_text()
            self.assertIn("INT64 xapi_SetSecret(void);", header)
            self.assertNotIn("XAPI_SetSecret", header)
            self.assertNotIn("XAPI_SetSecret", (ROOT / (prefix + "user/xapi/libsys.cpp")).read_text())
            syscall = prefix + "kernel/syscall/syscall.cpp" if prefix else "special/syscall.cpp"
            dispatchers.append(section(syscall, "    case XAPI_SET_SECRET:", "    case XAPI_GET_VERSION:"))

        for wrapper in wrappers:
            self.run_harness(r"""
#include <cassert>
#include <cerrno>
#include <cstdint>
using INT64 = int64_t;
#define XAPI_SET_SECRET 7486
static int calls;
static int syscall_result = -EBUSY;
static uint64_t enter_syscall(uint64_t number, uint64_t a, uint64_t b, uint64_t c,
                              uint64_t d, uint64_t e, uint64_t f)
{
    assert(number == XAPI_SET_SECRET && !(a | b | c | d | e | f));
    ++calls;
    return (uint64_t)syscall_result;
}
""" + wrapper + "\nint main() { assert(xapi_SetSecret() == -EBUSY); syscall_result = 0; "
                             "assert(xapi_SetSecret() == 0); assert(calls == 2); }\n")
        for dispatcher in dispatchers:
            self.run_harness(r"""
#include <cassert>
#include <cerrno>
#include <cstdint>
#define XAPI_SET_SECRET 7486
struct Registers { uint64_t rax; };
static int screen_capture_set_secret() { return 0; }
int main()
{
    Registers storage{XAPI_SET_SECRET};
    Registers *regs = &storage;
    switch (regs->rax) {
""" + dispatcher + r"""
    default: assert(false);
    }
    assert((int64_t)regs->rax == 0);
}
""")

    def test_kernel_snapshot_contention_bounds_and_user_copy_failures(self):
        gate = section("graphics/sheet.cpp", "static bool sheet_flush_try_begin()", "static bool g_cursor_separate;")
        checked_mul = section("graphics/sheet.cpp", "static bool checked_size_mul(", "static bool checked_size_add(")
        snapshot = section("graphics/sheet.cpp", "bool copy_screen_snapshot(", "uint32_t get_hor()")
        capture = section("kernel/syscall/xapi/xgui.cpp", "uint64_t do_xapi_CaptureScreen(", "int do_xapi_RefreshWindow(")
        self.run_harness(r"""
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
struct SHEET_BUFFER { uint8_t r, g, b, a; };
struct SHEET_INFO { void *temp_buffer; uint32_t scrx, scry; };
struct page_directory_t {};
static SHEET_INFO *sht_img;
static volatile long g_sheet_flush_busy;
static page_directory_t pagedir;
static int outstanding, gpu_captures;
static bool allocation_failure, g_sheet_cpu_resync_needed;
static int policy_result, notice_result, notices, access_depth;
struct ScreenCaptureAccess {
    int result;
    ScreenCaptureAccess() : result(policy_result) { if (!result) ++access_depth; }
    ~ScreenCaptureAccess() { if (!result) --access_depth; }
};
static int screen_capture_post_notice() { assert(access_depth == 1); ++notices; return notice_result; }
static void *bad_pointer = (void *)1;
static page_directory_t *xapi_current_pagedir() { return &pagedir; }
static bool copy_to_user_pagedir(page_directory_t *pd, void *dst, const void *src, size_t size)
{
    assert(pd == &pagedir);
    // Dimension queries may run while a different thread owns the gate.
    if (size != sizeof(uint32_t)) assert(g_sheet_flush_busy == 0);
    if (dst == bad_pointer || dst == nullptr) return false;
    memcpy(dst, src, size);
    return true;
}
static void *capture_malloc(size_t size)
{
    if (allocation_failure) return nullptr;
    void *ptr = malloc(size);
    if (ptr) ++outstanding;
    return ptr;
}
static void capture_free(void *ptr)
{
    if (ptr) --outstanding;
    free(ptr);
}
""" + gate + checked_mul + r"""
static bool copy_presented_gpu_snapshot(SHEET_INFO *sht, SHEET_BUFFER *pixels)
{
    assert(g_sheet_flush_busy && pixels != sht->temp_buffer);
    sheet_flush_end();
    ++gpu_captures;
    for (uint32_t i = 0; i < sht->scrx * sht->scry; ++i) pixels[i] = {90, 91, 92, 0};
    return true;
}
""" + snapshot + r"""
#define xapi_checked_mul_size checked_size_mul
#define malloc capture_malloc
#define free capture_free
""" + capture + r"""
#undef malloc
#undef free
int main()
{
    SHEET_BUFFER pixels[6] = {{1,2,3,0}, {4,5,6,7}, {8,9,10,11},
                              {12,13,14,15}, {16,17,18,19}, {20,21,22,23}};
    SHEET_INFO screen{pixels, 3, 2};
    uint32_t w = 0, h = 0;
    SHEET_BUFFER result[6]{};
    auto capture = [&](void *buffer, uint64_t capacity) {
        return (int64_t)do_xapi_CaptureScreen((uint64_t)buffer, capacity, (uint64_t)&w, (uint64_t)&h);
    };
    assert(capture(nullptr, 0) == -ENODEV);
    sht_img = &screen;
    assert(capture(nullptr, 0) == 0 && w == 3 && h == 2 && gpu_captures == 0);
    assert(do_xapi_CaptureScreen(0, 0, 0, (uint64_t)&h) == (uint64_t)-EINVAL);
    assert(do_xapi_CaptureScreen(0, 0, (uint64_t)bad_pointer, (uint64_t)&h) == (uint64_t)-EFAULT);
    assert(capture(result, 5) == -ENOSPC && outstanding == 0 && gpu_captures == 0);
    allocation_failure = true;
    assert(capture(result, 6) == -ENOMEM && outstanding == 0);
    allocation_failure = false;
    assert(capture(result, 6) == 0 && outstanding == 0 && gpu_captures == 0);
    for (int i = 0; i < 6; ++i)
        assert(result[i].r == pixels[i].r && result[i].g == pixels[i].g &&
               result[i].b == pixels[i].b && result[i].a == 255);
    assert(pixels[0].a == 0 && pixels[1].a == 7);
    memset(result, 0, sizeof(result));
    assert(sheet_flush_try_begin());
    assert(!copy_screen_snapshot(&screen, result, 6));
    assert(capture(result, 6) == -EAGAIN && outstanding == 0);
    assert(result[0].r == 0);
    sheet_flush_end();
    g_sheet_cpu_resync_needed = true;
    assert(capture(result, 6) == 0 && gpu_captures == 1 && g_sheet_cpu_resync_needed && outstanding == 0);
    assert(result[0].r == 90 && result[0].a == 255 && pixels[0].r == 1);
    g_sheet_cpu_resync_needed = false;
    assert(!copy_screen_snapshot(&screen, result, 5));
    assert(capture(bad_pointer, 6) == -EFAULT && outstanding == 0);
    policy_result = -EACCES;
    int old_notices = notices;
    assert(capture(result, 6) == -EACCES && notices == old_notices && access_depth == 0);
    assert(capture(nullptr, 0) == 0 && notices == old_notices);
    policy_result = 0;
    notice_result = -EAGAIN;
    memset(result, 0, sizeof(result));
    assert(capture(result, 6) == -EAGAIN && result[0].r == 0 && access_depth == 0 && outstanding == 0);
    notice_result = 0;
    screen.scrx = screen.scry = std::numeric_limits<uint32_t>::max();
    assert(capture(result, UINT64_MAX) == -EINVAL && outstanding == 0);
    screen.scrx = 0;
    assert(capture(nullptr, 0) == -EINVAL);
    assert(g_sheet_flush_busy == 0);
}
""")

    def test_tool_retry_fullscreen_and_bmp_pixel_layout(self):
        api = r"""
#pragma once
#include <cstdint>
using UINT8 = uint8_t; using UINT32 = uint32_t; using UINT64 = uint64_t;
using INT64 = int64_t; using HDLE = uint64_t;
struct XCOLORA { uint8_t Red, Green, Blue, Alpha; };
struct UserInfo { char name[64]; };
struct TimeType { int tm_year, tm_mon, tm_mday, tm_hour, tm_min, tm_sec; };
struct XApiNotificationRequest { char *title, *text; int builtin_icon; };
struct XWINDOW { char *title; unsigned sets; };
enum { XNOTIFY_ICON_SUCCESS, XNOTIFY_ICON_ERROR, XWIN_FULL_SCR, MSG_LBUTTON_PRESS,
       MSG_MOVE, MSG_LBUTTON, MSG_KEYDOWN, XKEY_ESC = 128, XKEY_ENTER = 131 };
static int attempts, transient, sleeps, notifications, windows, closes;
static INT64 permanent;
static UINT64 xapi_CaptureScreen(XCOLORA *pixels, UINT64 capacity, UINT32 *w, UINT32 *h)
{
    *w = 3; *h = 2;
    if (!pixels) return 0;
    ++attempts;
    if (permanent) return (UINT64)permanent;
    if (attempts <= transient) return (UINT64)(attempts == 1 ? -EAGAIN : -ENOSPC);
    assert(capacity >= 6);
    for (int i = 0; i < 6; ++i) pixels[i] = {(uint8_t)(i+1), (uint8_t)(i+11), (uint8_t)(i+21), 255};
    return 0;
}
static void xapi_GetCurrentUser(UserInfo *user) { strcpy(user->name, "test"); }
static void xapi_GetTimeX(TimeType *time) { *time = {2026, 10, 23, 12, 34, 56}; }
static void xapi_Mkdir(const char *) {}
static void xapi_CloseWindow(HDLE) { ++closes; }
static void xapi_SendNotification(const XApiNotificationRequest *) { ++notifications; }
static void xapi_WriteBufferA(HDLE, UINT32, UINT32, UINT32, UINT32, XCOLORA *) {}
static UINT64 xapi_CalcTextWidth(char *, int) { return 20; }
static void xapi_DrawRect(HDLE, UINT32, UINT32, UINT32, UINT32, UINT32, bool) {}
static void xapi_DrawSWText(HDLE, UINT32, UINT32, char *, UINT32) {}
static void xapi_DrawMonoTextTop(HDLE, UINT32, UINT32, char *, UINT32) {}
static void xapi_RefreshWindow(HDLE) {}
static void xapi_Sleep(int) { ++sleeps; }
static void xapi_CreateWindow(HDLE *handle, XWINDOW *) { *handle = 1; ++windows; }
static void SetMsgPrcor(HDLE, void (*)(UINT64, UINT64, UINT64)) {}
#include <xclipboard.h>
static int clipboard_copies;
extern "C" XClipResult xapi_ClipboardSetData(const XClipOffer *offer)
{
    assert(offer->count == 1 && offer->entries[0].format == XCLIP_RGBA8);
    const XClipImage *image = (const XClipImage *)offer->entries[0].data;
    assert(image->width && image->height && image->stride == image->width * 4);
    assert(offer->entries[0].bytes == sizeof(*image) + (UINT64)image->stride * image->height);
    const XCOLORA *pixels = (const XCOLORA *)(image + 1);
    assert(pixels[0].Red == 1 && pixels[0].Green == 11 && pixels[0].Blue == 21);
    ++clipboard_copies;
    return 1;
}
"""
        i18n = ('#pragma once\nstatic int xj380_read_language() { return 0; }\n'
                'static const char *xj380_tr_key_lang(int, const char *, const char *fallback) { return fallback; }\n')
        source = r"""
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdlib.h>
#include <unistd.h>
static int write_calls;
static int write_budget = -1;
static ssize_t capture_test_write(int fd, const void *data, size_t size)
{
    // Exercise interrupted and short writes against the actual descriptor.
    if (++write_calls == 1) { errno = EINTR; return -1; }
    if (write_budget == 0) { errno = ENOSPC; return -1; }
    if (size > 7) size = 7;
    if (write_budget > 0 && size > (size_t)write_budget) size = (size_t)write_budget;
    if (write_budget > 0) write_budget -= (int)size;
    return write(fd, data, size);
}
struct CapturedExit { int code; };
[[noreturn]] static void capture_test_exit(int code) { throw CapturedExit{code}; }
#define exit capture_test_exit
#define write capture_test_write
""" + f'#include "{ROOT / "user/snippingtool/snippingtool.cpp"}"\n' + r"""
#undef exit
#undef write
static void reset_capture()
{
    free(g_capture); g_capture = nullptr;
    attempts = sleeps = 0; transient = 0; permanent = 0;
}
int main()
{
    transient = 2;
    assert(capture_screen() && attempts == 3 && sleeps == 2);
    assert(g_screen_width == 3 && g_screen_height == 2);
    assert(write_bmp("screen.bmp", 0, 0, 2, 1));
    assert(!write_bmp("screen.bmp", 0, 0, 2, 1)); // Never overwrite a completed capture.
    unsigned char bmp[78]{};
    FILE *file = fopen("screen.bmp", "rb");
    assert(file && fread(bmp, 1, sizeof(bmp), file) == sizeof(bmp));
    assert(fgetc(file) == EOF); fclose(file);
    assert(bmp[0] == 'B' && bmp[1] == 'M' && bmp[2] == 78);
    assert(bmp[18] == 3 && bmp[22] == 2 && bmp[28] == 24);
    assert(bmp[54] == 24 && bmp[55] == 14 && bmp[56] == 4); // Bottom row, BGR.
    assert(bmp[63] == 0 && bmp[64] == 0 && bmp[65] == 0); // Row padding.
    assert(bmp[66] == 21 && bmp[67] == 11 && bmp[68] == 1); // Top row.
    write_budget = 11;
    assert(!write_bmp("partial.bmp", 0, 0, 2, 1));
    assert(access("partial.bmp", F_OK) == -1); // Remove the incomplete new capture.
    write_budget = -1;
    assert(!write_bmp("bad.bmp", -1, 0, 2, 1));
    assert(!write_bmp("bad.bmp", 0, 0, 3, 1));
    assert(!write_bmp("bad.bmp", 2, 0, 1, 1));
    char path[128];
    TimeType time{2026,10,23,12,34,56};
    assert(make_capture_path(path, sizeof(path), ".", &time));
    file = fopen(path, "wb"); assert(file); fclose(file);
    assert(make_capture_path(path, sizeof(path), ".", &time));
    assert(strstr(path, "-2.bmp"));
    reset_capture(); permanent = -EACCES;
    assert(!capture_screen() && attempts == 1 && sleeps == 0 && !g_capture);
    reset_capture(); transient = 100;
    assert(!capture_screen() && attempts == 8 && !g_capture);
    reset_capture();
    char app[] = "snippingtool", full[] = "--fullscreen";
    char *argv[] = {app, full, nullptr};
    try { snippingtool_main_impl(2, argv, nullptr); assert(false); }
    catch (const CapturedExit &result) { assert(result.code == 1); }
    assert(windows == 0 && closes == 0 && notifications == 1);
    g_window = 1;
    try { snippingtool_MessagePrcor(MSG_KEYDOWN, 0, '\n'); assert(false); }
    catch (const CapturedExit &) {}
    assert(closes == 1 && notifications == 2);
    try { snippingtool_MessagePrcor(MSG_KEYDOWN, 0, XKEY_ENTER); assert(false); }
    catch (const CapturedExit &) {}
    assert(closes == 2 && notifications == 3);
    assert(clipboard_copies == 3);
    reset_capture();
}
"""
        self.run_harness(source, {"x3api.h": api, "xj380_i18n.h": i18n,
                                  "xclipboard.h": (ROOT / "include/xclipboard.h").read_text(),
                                  "xtext_layout.h": '#pragma once\n#include "x3api.h"\n'
                                  'static void xtext_draw_mono_row(HDLE w, int x, int y, int, const char *s, UINT32 c) '
                                  '{ xapi_DrawSWText(w, x, y, (char *)s, c); }\n'})


if __name__ == "__main__":
    unittest.main()
