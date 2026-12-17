# SPDX-License-Identifier: Apache-2.0
"""Netty requires the actual default TCP capacities on accepted sockets."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from test_elf_loader import function

ROOT = Path(__file__).resolve().parents[1]


class MinecraftSocketBufferTests(unittest.TestCase):
    def test_capacities_do_not_shrink_with_current_tcp_window_or_queued_data(self):
        source = Path(os.environ.get("NETSERVER_SOURCE", str(ROOT / "OpenXJ380/kmod/netserver/netserver.cpp")))
        getter = function(source.read_text(), "static int xj380_provider_getsockopt(")
        with tempfile.TemporaryDirectory(prefix="xj380-minecraft-socket-") as temporary:
            work = Path(temporary)
            (work / "production.inc").write_text(getter + "\n")
            (work / "buffers.cpp").write_text('''
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
constexpr int TCP_KEEPALIVE = 4;
constexpr int NETCONN_TCP = 0x10, NETCONN_UDP = 0x20;
constexpr int SOF_KEEPALIVE = 8, SOF_BROADCAST = 16, SOF_REUSEADDR = 4;
constexpr int TCP_SND_BUF = 8192, TCP_WND = 16 * 1460;
using err_t = int;
struct Pcb { int options = 0, keep_idle = 1000; bool nodelay = false; int snd_buf = TCP_SND_BUF; };
struct Conn {
    int type = NETCONN_TCP, state = 0, pending_err = 0;
    struct { Pcb *ip; Pcb *tcp; } pcb;
};
struct xj380_lwip_socket_t { Conn *conn; };
#define NETCONNTYPE_GROUP(t) ((t) & 0xf0)
static int netconn_type(Conn *conn) { return conn->type; }
static int netconn_err(Conn *conn) { return conn->pending_err; }
static int err_to_errno(int error) { return error < 0 ? -error : error; }
static int ip_get_option(Pcb *pcb, int option) { return pcb->options & option; }
static bool tcp_nagle_disabled(Pcb *pcb) { return pcb->nodelay; }
static bool netserver_trace_allowed() { return false; }
static void netserver_log(const char *, ...) {}
#include "production.inc"
int main()
{
    Pcb pcb;
    Conn conn;
    conn.pcb = {&pcb, &pcb};
    xj380_lwip_socket_t socket{&conn};
    for (int free_send_bytes : {TCP_SND_BUF, 73, 0})
    {
        pcb.snd_buf = free_send_bytes;
        int value = -1;
        socklen_t length = sizeof(value);
        assert(xj380_provider_getsockopt(&socket, SOL_SOCKET, SO_SNDBUF, &value, &length) == 0);
        assert(value == TCP_SND_BUF && length == sizeof(value));
        assert(xj380_provider_getsockopt(&socket, SOL_SOCKET, SO_RCVBUF, &value, &length) == 0);
        assert(value == TCP_WND && length == sizeof(value));
    }
    int untouched = 123;
    socklen_t length = 1;
    assert(xj380_provider_getsockopt(&socket, SOL_SOCKET, SO_SNDBUF, &untouched, &length) == -EINVAL);
    assert(untouched == 123 && length == 1);
    length = sizeof(int);
    assert(xj380_provider_getsockopt(&socket, SOL_SOCKET, 9999, &untouched, &length) == -ENOPROTOOPT);
    assert(untouched == 123);
    conn.type = NETCONN_UDP;
    assert(xj380_provider_getsockopt(&socket, SOL_SOCKET, SO_SNDBUF, &untouched, &length) == -ENOPROTOOPT);
    assert(untouched == 123);
}
''')
            binary = work / "buffers"
            subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-O1", "-g", "-Wall", "-Wextra",
                            "-Werror", "-fsanitize=address,undefined", str(work / "buffers.cpp"), "-o", str(binary)],
                           check=True, timeout=30)
            subprocess.run([str(binary)], check=True, timeout=10,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1"})


if __name__ == "__main__":
    unittest.main()
