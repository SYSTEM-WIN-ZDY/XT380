"""Run the viewer's actual geometry, sampler, navigation and input code on the host."""
import os
import re
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from i18n_test_support import prepare_i18n
from native_text_test_support import prepare_native_text_headers

ROOT = Path(__file__).resolve().parents[1]


class PicturerTests(unittest.TestCase):
    def run_cpp(self, directory, source, name, includes=()):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        binary = directory / name
        subprocess.run(
            [compiler, "-std=c++11", "-O1", "-Wall", "-Wextra", "-Werror", "-pthread",
             "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
             *[flag for include in includes for flag in ("-I", str(include))],
             str(source), "-o", str(binary)], check=True)
        subprocess.run([str(binary), str(directory)], check=True, timeout=30,
                       env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})

    def test_geometry_sorting_and_rgba_sampling(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-picturer-") as directory:
            binary = Path(directory) / "view-test"
            subprocess.run(
                [compiler, "-std=c++11", "-O1", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                 str(ROOT / "tests/picturer_view_harness.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"})

    def test_application_navigation_loading_and_message_queue(self):
        with tempfile.TemporaryDirectory(prefix="xj380-picturer-app-") as directory:
            tmp = Path(directory)
            prepare_native_text_headers(tmp)
            prepare_i18n(tmp)
            for name in ("1.png", "2.JPG", "10.jpg", "bad.jpg", "照片.png", "notes.txt"):
                (tmp / name).write_bytes(b"mock image")
            (tmp / "sub.png").mkdir()
            (tmp / "many").mkdir()
            for i in range(300):
                (tmp / "many" / f"{i:03}.png").write_bytes(b"mock image")
            (tmp / "file_access.h").write_bytes((ROOT / "user/xapi/include/file_access.h").read_bytes())
            (tmp / "xpermissions.h").write_bytes((ROOT / "user/xapi/include/xpermissions.h").read_bytes())
            (tmp / "xpointer.h").write_bytes((ROOT / "user/xapi/include/xpointer.h").read_bytes())
            messages = (ROOT / "user/xapi/include/libsys.h").read_text()
            gui = (ROOT / "user/xapi/include/xguiapi.h").read_text()
            keys = gui[gui.index("enum XAPI_SPECIAL_KEY"):gui.index("// 4-5")]
            (tmp / "x3api.h").write_text(r'''
#pragma once
#include <cstdint>
#include "xpermissions.h"
#include "xpointer.h"
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <cerrno>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
using UINT32 = uint32_t;
using UINT64 = uint64_t;
using INT64 = int64_t;
using HDLE = uint64_t;
#include "native_text_host_api.h"
using MsgPrcor = void (*)(UINT64, UINT64, UINT64);
struct XWINDOW { UINT32 width, height; char *title; unsigned char sets; };
struct XCOLORA { unsigned char Red, Green, Blue, Alpha; };
struct XapiSystemStats { UINT64 memory_free_bytes; };
#define XWIN_NORMAL 0
#define XWIN_SUPPORT_RESIZEABLE 0x80
#define XAPI_FILE_DIALOG_OPEN 0
void xapi_CreateWindow(HDLE *, XWINDOW *);
void xapi_SetIcon(HDLE, char *);
void SetMsgPrcor(HDLE, MsgPrcor);
int SetTimedMsgPrcor(HDLE, MsgPrcor);
void xapi_SetWindowTitle(HDLE, char *);
void xapi_DrawText(HDLE, UINT32, UINT32, char *, UINT32, UINT32);
void xapi_DrawRect(HDLE, UINT32, UINT32, UINT32, UINT32, UINT32, bool);
void xapi_DrawLine(HDLE, UINT32, UINT32, UINT32, UINT32, UINT32);
UINT64 xapi_CalcTextWidth(char *, UINT32);
void xapi_WriteBufferA(HDLE, UINT32, UINT32, UINT32, UINT32, XCOLORA *);
void xapi_RefreshWindow(HDLE);
UINT64 xapi_GetTimeNano();
void xapi_Sleep(UINT64);
void xapi_GetPicSize(UINT32 *, UINT32 *, char *);
bool xapi_LoadPicture(XCOLORA *, UINT32, UINT32, char *);
UINT64 xapi_GetSystemStats(XapiSystemStats *);
UINT64 xapi_FileDialog(UINT64, char *, char *, char *, UINT64);
''' + "\n".join(re.findall(r"^#define\s+MSG_\w+\s+\d+.*$", messages, re.M)) + "\n" + keys)
            (tmp / "xj380_i18n.h").write_text(r'''
#pragma once
#define XJ380_MOUSE_DOUBLE_CLICK_DEFAULT_MS 500
#define XJ380_MOUSE_DOUBLE_CLICK_MIN_MS 100
#define XJ380_MOUSE_DOUBLE_CLICK_MAX_MS 1000
#include "host_i18n.h"
inline int xj380_read_language() { return 1; }
inline char *xj380_tr_lang(int, const char *, const char *en) { return const_cast<char *>(en); }
inline UINT64 xj380_read_setting_number(const char *, UINT64 fallback) { return fallback; }
''')
            self.run_cpp(tmp, ROOT / "tests/picturer_app_harness.cpp", "app-test", (tmp, ROOT / "user/include"))

    def test_mouse_release_outside_client_and_closed_owner(self):
        text = (ROOT / "driver/ps2/mouse.cpp").read_text()
        helper = text[text.index("static void send_window_left_release("):text.index("void process_mouse_button()")]
        mouse_header = (ROOT / "include/ps2/mouse.h").read_text()
        state = mouse_header[mouse_header.index("typedef struct"):mouse_header.index("} mouse_dec;") + 12]
        source = r'''
#include <cassert>
#include <cstdint>
#include <cstddef>
struct Sheet { int bx, by; };
struct Window { Sheet *w_sheet; int type; void *WinMPf, *w_task; };
using WINDOWLSP = Window *;
using SHEET = Sheet;
''' + state + r'''
static Sheet sheet{100, 200};
static Window window{&sheet, 0, nullptr, nullptr};
static mouse_dec ms_dec = {};
static void *xwmii;
static bool alive = true;
static int calls;
static uint64_t last_type, last_x, last_y;
#define XWIN_NORMAL 0
#define MSG_LBUTTONUP 12
static bool window_contains(void *, Window *target) { return alive && target == &window; }
static void graphics_clipboard_pointer(unsigned, int, int) {}
static void do_message(uint64_t type, uint64_t x, uint64_t y, void *, void *)
{
    ++calls;
    last_type = type; last_x = x; last_y = y;
}
static inline bool window_has_server_frame(Window *w) { return w->type == XWIN_NORMAL; }
static void send_pointer_message(Window *w, uint64_t type, int x, int y)
{ do_message(type, (uint64_t)(int64_t)x, (uint64_t)(int64_t)y, w->WinMPf, w->w_task); }
''' + helper + r'''
int main()
{
    static_assert(offsetof(mouse_dec, left_press_window) > offsetof(mouse_dec, scroll),
                  "Mouse extensions must preserve all existing field offsets");
    ms_dec.left_press_window = &window;
    send_window_left_release(20, 800);
    assert(calls == 1 && last_type == MSG_LBUTTONUP && (int64_t)last_x == -92 && last_y == 573);
    assert(ms_dec.left_press_window == nullptr);
    window.type = 1;
    ms_dec.left_press_window = &window;
    send_window_left_release(20, 800);
    assert(calls == 2 && (int64_t)last_x == -80 && last_y == 600);
    send_window_left_release(20, 800);
    assert(calls == 2);
    alive = false;
    ms_dec.left_press_window = &window;
    send_window_left_release(20, 800);
    assert(calls == 2 && ms_dec.left_press_window == nullptr);
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-picturer-mouse-") as directory:
            tmp = Path(directory)
            path = tmp / "mouse.cpp"
            path.write_text(source)
            self.run_cpp(tmp, path, "mouse-test")

    def test_image_header_query_and_failure_dimensions(self):
        text = (ROOT / "graphics/image/image.cpp").read_text()
        query = text[text.index("void GetPictureSize("):]
        source = r'''
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <climits>
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_BMP
#include "graphics/image/stbi.h"
struct image_decode_guard { bool locked = true; };
struct Node { size_t size; };
using vfs_node_t = Node *;
static Node node;
static std::vector<unsigned char> contents;
static bool missing, fail_read;
static int closed;
static vfs_node_t vfs_open(char *) { return missing ? nullptr : &node; }
static void vfs_close(vfs_node_t) { ++closed; }
static size_t vfs_read(vfs_node_t, uint8_t *out, size_t, size_t count)
{
    if (fail_read) return 0;
    assert(count == contents.size());
    memcpy(out, contents.data(), count);
    return count;
}
static bool try_write_serial_fmt(const char *, ...) { return true; }
''' + query + r'''
int main()
{
    // This BMP has a complete header and no pixel data. A size query should
    // succeed without asking the decoder to decompress the missing pixels.
    contents.resize(54);
    contents[0] = 'B'; contents[1] = 'M';
    contents[10] = 54; contents[14] = 40;
    contents[18] = 2; contents[22] = 3;
    contents[26] = 1; contents[28] = 24;
    node.size = contents.size();
    char path[] = "/test.bmp";
    int width = -1, height = -1;
    GetPictureSize(&width, &height, path);
    assert(width == 2 && height == 3 && closed == 1);
    contents[0] = 0;
    GetPictureSize(&width, &height, path);
    assert(width == 0 && height == 0 && closed == 2);
    width = height = 100;
    fail_read = true;
    GetPictureSize(&width, &height, path);
    assert(width == 0 && height == 0 && closed == 3);
    width = height = 100;
    missing = true;
    GetPictureSize(&width, &height, path);
    assert(width == 0 && height == 0 && closed == 3);
    missing = false;
    node.size = 0x80000000ULL;
    GetPictureSize(&width, &height, path);
    assert(width == 0 && height == 0 && closed == 4);
    width = height = 100;
    GetPictureSize(&width, &height, nullptr);
    assert(width == 0 && height == 0);
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-picturer-header-") as directory:
            tmp = Path(directory)
            path = tmp / "header.cpp"
            path.write_text(source)
            (tmp / "math.hpp").write_text("#pragma once\n#include <cmath>\n")
            self.run_cpp(tmp, path, "header-test", (tmp, ROOT))


if __name__ == "__main__":
    unittest.main()
