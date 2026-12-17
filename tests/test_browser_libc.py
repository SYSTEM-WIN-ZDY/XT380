"""Check the production XAPI string primitive used by Gumbo allocations."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class BrowserLibcTests(unittest.TestCase):
    def test_strcpy_terminates_at_first_nul(self):
        with tempfile.TemporaryDirectory(prefix="xj380-browser-libc-") as directory:
            work = Path(directory)
            flags = ["-O1", "-g", "-fno-pie", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                     "-ffunction-sections", "-fdata-sections", "-fvisibility=hidden", "-fno-builtin"]
            # Compile the actual runtime TU with its freestanding header/ABI
            # profile. Hide unused libc symbols so host libc/ASan keep theirs.
            runtime = work / "krlibc.o"
            subprocess.run(["g++", "-std=c++11", *flags, "-ffreestanding", "-fshort-wchar", "-nostdinc",
                            "-I", str(ROOT / "user/xapi/include"), "-I", str(ROOT / "user/include"),
                            "-I", str(ROOT / "include"), "-Dstrcpy=xapi_test_strcpy", "-c",
                            str(ROOT / "user/xapi/krlibc.cpp"), "-o", str(runtime)], check=True, timeout=60)
            harness = work / "probe.cpp"
            harness.write_text(r'''
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
extern "C" char *xapi_test_strcpy(char *, const char *);
int main()
{
    for (const char *text : {"", "x", "ordinary string", "中文 UTF-8"})
    {
        const auto size = std::strlen(text) + 1;
        char *source = static_cast<char *>(std::malloc(size));
        char *destination = static_cast<char *>(std::malloc(size));
        std::memcpy(source, text, size);
        assert(xapi_test_strcpy(destination, source) == destination);
        assert(std::memcmp(destination, source, size) == 0);
        std::free(source);
        std::free(destination);
    }
    const char source[] = {0, 'A', 'B', 0};
    char destination[] = {'L', 'x', 'R', 'R'};
    assert(xapi_test_strcpy(destination + 1, source) == destination + 1);
    assert(destination[0] == 'L' && destination[1] == 0 && destination[2] == 'R' && destination[3] == 'R');
}
''')
            binary = work / "probe"
            subprocess.run(["g++", "-std=c++17", *flags, "-no-pie", str(harness), str(runtime),
                            "-Wl,--gc-sections", "-o", str(binary)], check=True, timeout=60)
            subprocess.run([str(binary)], check=True, timeout=10,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})


if __name__ == "__main__":
    unittest.main()
