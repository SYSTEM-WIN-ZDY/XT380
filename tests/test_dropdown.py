"""Exercise the public dropdown builder and configuration-to-setting mapping."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class DropdownTests(unittest.TestCase):
    def test_builder_config_values_cancel_and_failed_save(self):
        compiler = shutil.which("g++")
        if not compiler:
            self.skipTest("g++ is required")
        builder = (ROOT / "user/xapi/xdropdown.cpp").read_text()
        builder = builder[builder.index('extern "C" INT64 xapi_SetDropDownItems'):]
        source = r'''
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include "xpaint.h"
#include "language.h"
using UINT32 = uint32_t;
using UINT64 = uint64_t;
using INT32 = int32_t;
using INT64 = int64_t;
struct CmSettingItem { char *fields[5]; };
static bool english, save_failed;
static int language, stored_number, writes, redraws;
static char *cm_text(char *text)
{
    static char buffer[256];
    const char *separator = strchr(text, '^');
    if (!separator) return text;
    if (english) return const_cast<char *>(separator + 1);
    memcpy(buffer, text, separator - text);
    buffer[separator - text] = 0;
    return buffer;
}
static int read_settings_language() { return language; }
static bool read_settings_dynamic_value(const char *key, char *out, size_t size)
{ if (strcmp(key, "sample")) return false; snprintf(out, size, "%d", stored_number); return true; }
static void change_settings_language(int value) { ++writes; if (!save_failed) language = value; }
static bool change_settings_number(const char *key, int value)
{ assert(!strcmp(key, "sample")); ++writes; if (!save_failed) stored_number = value; return !save_failed; }
static void draw_background_body() { ++redraws; }
#include "cm_dropdown.h"
''' + builder + r'''
int main()
{
    XPaintControl control{};
    control.key = 90; control.x = 30; control.width = 200;
    const char *labels[] = {"简体中文", "English", "日本語"};
    assert(xapi_SetDropDownItems(&control, labels, 3, 1) == 0);
    assert(control.type == XPAINT_DROPDOWN && control.extent == 3 && control.value == 1);
    assert(control.key == 90 && control.x == 30 && control.width == 200);
    assert(!strcmp(control.text, "简体中文\nEnglish\n日本語"));
    XPaintControl before = control;
    const char *bad[] = {"valid", "invalid\nlabel"};
    assert(xapi_SetDropDownItems(&control, bad, 2, 0) == -EINVAL);
    assert(!memcmp(&control, &before, sizeof(control)));
    std::string long_label(256, 'a'); const char *large[] = {long_label.c_str()};
    assert(xapi_SetDropDownItems(&control, large, 1, 0) == -ENOSPC);
    assert(xapi_SetDropDownItems(&control, labels, 3, 3) == -EINVAL);
    assert(xapi_SetDropDownItems(&control, labels, 3, -1) == 0 && control.value == -1);

    CmDropdownOptions options;
    assert(cm_parse_dropdown("10=关闭^Off;42=开启^On", &options));
    assert(options.count == 2 && options.values[0] == 10 && options.values[1] == 42);
    assert(!strcmp(options.labels[0], "关闭") && !strcmp(options.labels[1], "开启"));
    english = true;
    assert(cm_parse_dropdown("10=关闭^Off;42=开启^On", &options));
    assert(!strcmp(options.labels[0], "Off") && !strcmp(options.labels[1], "On"));
    for (const char *invalid : {"", "0=", "0=A;", "0=A;0=B", "-1=A", "2147483648=A", "1", "=A"})
        assert(!cm_parse_dropdown(invalid, &options));
    std::string maximum = "1=" + std::string(255, 'a');
    assert(cm_parse_dropdown(maximum.c_str(), &options));
    maximum += 'a'; assert(!cm_parse_dropdown(maximum.c_str(), &options));

    CmSettingItem item{{nullptr, const_cast<char *>("@sample"),
        const_cast<char *>("10=Off;42=On"), const_cast<char *>("number"), nullptr}};
    stored_number = 10;
    assert(cm_parse_dropdown(item.fields[2], &options) && cm_dropdown_selected(&item, options) == 0);
    cm_apply_dropdown(&item, 0); assert(writes == 0 && redraws == 0);
    cm_apply_dropdown(&item, 1); assert(writes == 1 && stored_number == 42 && redraws == 1);
    cm_apply_dropdown(&item, UINT64(-1)); assert(writes == 1);
    save_failed = true;
    cm_apply_dropdown(&item, 0); assert(stored_number == 42 && redraws == 2);
    save_failed = false;
    item.fields[1] = const_cast<char *>("@language");
    item.fields[2] = const_cast<char *>("0=简体中文;1=English;2=微软式中文;3=繁體中文;4=日本語;5=Français;6=Deutsch");
    item.fields[3] = const_cast<char *>("language");
    for (unsigned i = 0; i < XJ380_LANGUAGE_COUNT; ++i) { cm_apply_dropdown(&item, i); assert(language == int(i)); }
    puts("dropdown API/config: values, UTF-8, cancellation, bounds and failed saves passed");
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-dropdown-") as directory:
            work = Path(directory)
            (work / "xpaint.h").write_text((ROOT / "include/xpaint.h").read_text())
            (work / "language.h").write_text((ROOT / "OpenXJ380/include/user/language.h").read_text())
            (work / "cm_dropdown.h").write_text((ROOT / "user/ctrlmenu/cm_dropdown.h").read_text())
            (work / "dropdown.cpp").write_text(source)
            binary = work / "dropdown"
            subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-pie", "-no-pie", "-I", str(work),
                            str(work / "dropdown.cpp"), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0", "UBSAN_OPTIONS": "halt_on_error=1"})

    def test_production_language_menu_order_and_abi(self):
        lines = (ROOT / "resources/ctrlmenu.settings").read_text().splitlines()
        row = next(line for line in lines if line.startswith("dropdown|") and "|@language|" in line)
        fields = row.split("|")
        self.assertEqual([option.split("=", 1)[0] for option in fields[3].split(";")], list(map(str, range(7))))
        self.assertEqual(fields[4], "language")
        self.assertEqual((ROOT / "include/xpaint.h").read_bytes(), (ROOT / "user/xapi/include/xpaint.h").read_bytes())


if __name__ == "__main__":
    unittest.main()
