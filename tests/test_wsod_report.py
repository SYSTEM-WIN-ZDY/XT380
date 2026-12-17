"""Exercise the production bounded report/commit format with sanitizers."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
ROOT = Path(__file__).resolve().parents[1]
class WsodReportTests(unittest.TestCase):
    def test_bounds_commit_and_truncation(self):
        with tempfile.TemporaryDirectory(prefix="xj380-wsod-report-") as temp:
            work = Path(temp)
            source = work / "test.cpp"
            source.write_text(r'''#include "kernel/wsod/report.h"
#include <cassert>
#include <cstring>
int main() {
    char guarded[128]; memset(guarded, '!', sizeof(guarded));
    wsod_report::Writer writer{guarded + 8, 64};
    writer.text("rax="); writer.hex(0xfedcba9876543210ULL); writer.text("\n"); writer.number(UINT64_MAX);
    assert(std::string(guarded + 8, writer.size) == "rax=0xfedcba9876543210\n18446744073709551615");
    for (unsigned i = 0; i < 1000; ++i) writer.byte('x');
    writer.finish(); assert(writer.truncated && writer.size == 64);
    assert(std::string(guarded + 8, 64).find("report truncated") != std::string::npos);
    for (unsigned i = 0; i < 8; ++i) assert(guarded[i] == '!');
    for (unsigned i = 72; i < 128; ++i) assert(guarded[i] == '!');
    wsod_report::Envelope header{};
    memcpy(header.magic, "XJ380-WSOD-v1", 14); header.version=1; header.length=64;
    memcpy(header.stamp, "20261116153000", 15);
    header.checksum=wsod_report::checksum(guarded+8, 64);
    assert(wsod_report::valid(header, guarded+8));
    guarded[8] ^= 1; assert(!wsod_report::valid(header, guarded+8)); guarded[8] ^= 1;
    header.length=wsod_report::capacity+1; assert(!wsod_report::valid(header, guarded+8));
    header.length=64; header.stamp[0]='/'; assert(!wsod_report::valid(header, guarded+8));
    header={}; assert(!wsod_report::valid(header, guarded+8));
    char empty='!'; wsod_report::Writer zero{&empty, 0}; zero.text("x"); zero.finish();
    assert(zero.size==0 && zero.truncated && empty=='!');
}
'''.replace('#include <cassert>', '#include <cassert>\n#include <string>'))
            exe = work / "report-test"
            subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-pie", "-no-pie", "-I", str(ROOT), str(source), "-o", str(exe)],
                           check=True, timeout=30)
            subprocess.run([str(exe)], check=True, timeout=10)
if __name__ == "__main__": unittest.main()
