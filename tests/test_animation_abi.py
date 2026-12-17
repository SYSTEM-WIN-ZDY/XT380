"""Compile the animation ABI in C/C++ and execute the production XAPI wrappers."""

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


class AnimationAbiTests(unittest.TestCase):
    def test_public_and_kernel_contracts_match_and_syscalls_do_not_collide(self):
        self.assertEqual(
            (ROOT / "include/xanimation.h").read_bytes(),
            (ROOT / "user/xapi/include/xanimation.h").read_bytes(),
        )
        expected = {
            "XAPI_ANIMATION_START": "7487",
            "XAPI_ANIMATION_CONTROL": "7488",
            "XAPI_ANIMATION_QUERY": "7489",
            "XAPI_ANIMATION_RELEASE": "7490",
        }
        for name in (
            "include/syscall/pxapi.h", "user/xapi/include/libsys.h",
            "include/xanimation.h", "user/xapi/include/xanimation.h",
        ):
            definitions = re.findall(
                r"^#define\s+(XAPI_\w+)\s+(\d+)\b", (ROOT / name).read_text(), re.M
            )
            macros = dict(definitions)
            for key, number in expected.items():
                self.assertEqual(macros[key], number, name)
                self.assertEqual([other for other, value in definitions if value == number], [key], name)
            if not name.endswith("xanimation.h"):
                self.assertEqual(macros["XAPI_SET_SECRET"], "7486", name)

    def test_window_message_ids_are_unique_and_match_rust_consumers(self):
        rust = dict(re.findall(
            r"^const (MSG_\w+): u64 = (\d+);", (ROOT / "user/busyterm.rs").read_text(), re.M
        ))
        for base, core in (("include", "syscall/pxapi.h"), ("user/xapi/include", "libsys.h")):
            with self.subTest(headers=base):
                definitions = []
                for name in (core, "xanimation.h", "xclipboard.h"):
                    definitions.extend(re.findall(
                        r"^#define\s+(MSG_\w+)\s+(\d+)(?:U)?\b", (ROOT / base / name).read_text(), re.M
                    ))
                messages = dict(definitions)
                self.assertTrue({"MSG_ANIMATION", "MSG_PASTE", "MSG_EDIT"} <= messages.keys())
                occupied = {}
                for name, number in definitions:
                    self.assertNotIn(number, occupied, f"{name} collides with {occupied.get(number)} at {number}")
                    occupied[number] = name
                for name, number in rust.items():
                    self.assertEqual(number, messages[name], f"busyterm {name} differs from {base}")

    def test_layout_is_standalone_and_identical_in_c_and_cpp(self):
        declarations = r"""
#include <stddef.h>
#include "xanimation.h"
ASSERT(sizeof(XAnimU32) == 4);
ASSERT(sizeof(XAnimU64) == 8);
ASSERT(sizeof(XAnimI32) == 4);
ASSERT(sizeof(XAnimHandle) == 8);
ASSERT(sizeof(XAnimResult) == 8);
ASSERT(sizeof(XAnimCurve) == 24);
ASSERT(sizeof(XAnimDesc) == 128);
ASSERT(offsetof(XAnimDesc, window) == 16);
ASSERT(offsetof(XAnimDesc, duration_ms) == 32);
ASSERT(offsetof(XAnimDesc, curve) == 48);
ASSERT(offsetof(XAnimDesc, value_count) == 72);
ASSERT(offsetof(XAnimDesc, from) == 80);
ASSERT(offsetof(XAnimDesc, to) == 96);
ASSERT(offsetof(XAnimDesc, reserved64) == 112);
ASSERT(sizeof(XAnimSnapshot) == 80);
ASSERT(offsetof(XAnimSnapshot, handle) == 16);
ASSERT(offsetof(XAnimSnapshot, elapsed_ms) == 32);
ASSERT(offsetof(XAnimSnapshot, progress) == 40);
ASSERT(offsetof(XAnimSnapshot, values) == 48);
ASSERT(offsetof(XAnimSnapshot, sequence) == 64);
ASSERT(XANIM_ABI_VERSION == 1U);
ASSERT(XANIM_PROGRESS_ONE == 65536U);
ASSERT(MSG_ANIMATION == 17U);
"""
        cases = (
            ("cc", "c11", "c", '#define ASSERT(test) _Static_assert(test, #test)\n'),
            ("c++", "c++17", "cpp", '#include <cstdint>\n#define ASSERT(test) static_assert(test, #test)\n'),
        )
        with tempfile.TemporaryDirectory(prefix="xj380-animation-abi-") as directory:
            tmp = Path(directory)
            shutil.copyfile(ROOT / "user/xapi/include/xanimation.h", tmp / "xanimation.h")
            for tool, standard, suffix, prefix in cases:
                compiler = shutil.which(tool)
                if compiler is None:
                    self.skipTest(f"A host {tool} compiler is required")
                source = tmp / ("layout." + suffix)
                source.write_text(prefix + declarations)
                subprocess.run(
                    [compiler, "-std=" + standard, "-Wall", "-Wextra", "-Werror", "-fsyntax-only",
                     "-I", str(tmp), str(source)],
                    check=True,
                    timeout=20,
                )

    def test_production_wrappers_forward_all_arguments_and_signed_errors(self):
        compiler = shutil.which("c++")
        if compiler is None:
            self.skipTest("A host C++ compiler is required")
        with tempfile.TemporaryDirectory(prefix="xj380-animation-wrappers-") as directory:
            tmp = Path(directory)
            (tmp / "include").mkdir()
            shutil.copyfile(ROOT / "user/xapi/xanimation.cpp", tmp / "xanimation.cpp")
            shutil.copyfile(ROOT / "user/xapi/include/xanimation.h", tmp / "include/xanimation.h")
            (tmp / "include/libsys.h").write_text(r"""
#pragma once
#include <cstdint>
#define XAPI_ANIMATION_START   7487
#define XAPI_ANIMATION_CONTROL 7488
#define XAPI_ANIMATION_QUERY   7489
#define XAPI_ANIMATION_RELEASE 7490
extern "C" uint64_t enter_syscall(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
""")
            (tmp / "test.cpp").write_text(r"""
#include <cassert>
#include <cerrno>
#include <cstdint>
#include "include/xanimation.h"
static uint64_t expected_number, expected_first, expected_second;
static unsigned calls;
extern "C" uint64_t enter_syscall(uint64_t number, uint64_t a, uint64_t b,
                                   uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
    assert(number == expected_number);
    assert(a == expected_first && b == expected_second);
    assert(!(c | d | e | f));
    ++calls;
    return (uint64_t)-EAGAIN;
}
int main()
{
    XAnimDesc desc = {};
    XAnimHandle handle = 0xfedcba9876543210ULL;
    XAnimSnapshot snapshot = {};
    expected_number = 7487;
    expected_first = (uintptr_t)&desc;
    expected_second = (uintptr_t)&handle;
    assert(xapi_AnimationStart(&desc, &handle) == -EAGAIN);
    expected_number = 7488;
    expected_first = handle;
    expected_second = XANIM_FINISH;
    assert(xapi_AnimationControl(handle, XANIM_FINISH) == -EAGAIN);
    expected_number = 7489;
    expected_second = (uintptr_t)&snapshot;
    assert(xapi_AnimationQuery(handle, &snapshot) == -EAGAIN);
    expected_number = 7490;
    expected_second = 0;
    assert(xapi_AnimationRelease(handle) == -EAGAIN);
    assert(calls == 4);
}
""")
            binary = tmp / "test"
            subprocess.run(
                [compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror",
                 str(tmp / "xanimation.cpp"), str(tmp / "test.cpp"), "-o", str(binary)],
                check=True,
                timeout=20,
            )
            subprocess.run([str(binary)], check=True, timeout=20)


if __name__ == "__main__":
    unittest.main()
