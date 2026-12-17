"""Exercise actual first-party netserver logging policy with tracing on and off."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class NetserverLoggingTests(unittest.TestCase):
    def test_defaults_errors_retry_totals_and_concurrent_limit(self):
        source = (ROOT / "OpenXJ380/kmod/netserver/netserver.cpp").read_text()
        policy = source[source.index("static NetserverLogLimiter g_error_log_limit"):
                        source.index("static int native_dns_start(")]
        harness = r'''
#include <atomic>
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include "log_policy.h"
static uint64_t fake_time;
static unsigned clock_reads;
static std::vector<std::string> records;
static uint64_t nanoTime() { ++clock_reads; return fake_time; }
static bool try_vprintk(const char *format, va_list args)
{
    char text[1024];
    std::vsnprintf(text, sizeof(text), format, args);
    records.emplace_back(text);
    return true;
}
''' + policy + r'''
int main()
{
    for (unsigned i = 0; i < 5000; ++i)
        netserver_lwip_diag("netserver: netconn_alloc memp begin type=%d\n", 16);
    if (CONFIG_NETSERVER_DEBUG_TRACE) assert(records.size() == 1);
    else assert(records.empty() && clock_reads == 0);
    fake_time = 1000000000ULL;
    netserver_lwip_diag("netserver: netconn_new api enter type=%d\n", 16);
    if (CONFIG_NETSERVER_DEBUG_TRACE)
        assert(records.size() == 3 && records[1].find("4999 trace events") != std::string::npos);
    else assert(records.empty());

    records.clear();
    for (unsigned i = 0; i < 1000; ++i) netserver_note_wouldblock();
    if (CONFIG_NETSERVER_DEBUG_TRACE) assert(records.size() == 1);
    else assert(records.empty() && g_nonblocking_retries == 1000);
    fake_time += 1000000000ULL;
    netserver_note_wouldblock();
    if (CONFIG_NETSERVER_DEBUG_TRACE)
        assert(records.size() == 2 && records.back().find("retries=1000") != std::string::npos);
    else assert(records.empty() && g_nonblocking_retries == 1001);

    records.clear();
    for (unsigned i = 0; i < 20; ++i)
        netserver_lwip_diag("netserver: netconn_alloc recvmbox failed\n");
    assert(records.size() == 1 && records.front().find("failed") != std::string::npos);
    fake_time += 1000000000ULL;
    netserver_lwip_diag("lwIP: actual failure %d\n", -12);
    assert(records.size() == 3 && records[1].find("19 repeated diagnostics") != std::string::npos);
    assert(records.back().find("actual failure -12") != std::string::npos);

    NetserverLogLimiter concurrent = {};
    std::atomic<unsigned> accepted{};
    std::atomic<uint64_t> reported{};
    std::vector<std::thread> threads;
    for (unsigned i = 0; i < 8; ++i)
        threads.emplace_back([&] {
            for (unsigned j = 0; j < 1000; ++j)
            {
                uint64_t suppressed;
                if (netserver_log_admit(&concurrent, 55, &suppressed))
                {
                    ++accepted;
                    reported += suppressed;
                }
            }
        });
    for (auto &thread : threads) thread.join();
    assert(accepted == 1);
    uint64_t suppressed;
    assert(netserver_log_admit(&concurrent, 1000000055ULL, &suppressed));
    assert(reported + suppressed == 7999);
    NetserverLogLimiter saturated = {};
    assert(netserver_log_admit(&saturated, UINT64_MAX, &suppressed));
    assert(!netserver_log_admit(&saturated, UINT64_MAX, &suppressed));
    std::puts("Netserver trace switch, error retention, retry totals and concurrent rate limit PASS");
}
'''
        with tempfile.TemporaryDirectory(prefix="xj380-netserver-log-") as directory:
            work = Path(directory)
            (work / "log_policy.h").write_bytes((ROOT / "OpenXJ380/kmod/netserver/log_policy.h").read_bytes())
            (work / "logging.cpp").write_text(harness)
            for trace in (0, 1):
                binary = work / ("logging-" + str(trace))
                subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                                "-g", "-O1", "-pthread", "-fsanitize=address,undefined", "-fno-pie", "-no-pie",
                                "-DCONFIG_NETSERVER_DEBUG_TRACE=" + str(trace), str(work / "logging.cpp"),
                                "-o", str(binary)], check=True, timeout=60)
                subprocess.run([str(binary)], check=True, timeout=20,
                               env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                    "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
