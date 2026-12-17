#!/usr/bin/env python3
"""Local TCP peer for the XJ380 netperf demo."""

import argparse
import socket
import struct
import time

REQUEST = struct.Struct("!4scI")
MAX_BYTES = 256 * 1024 * 1024
BLOCK = bytes(64 * 1024)


def receive_exact(connection, buffer):
    remaining = memoryview(buffer)
    while remaining:
        count = connection.recv_into(remaining)
        if not count:
            raise ConnectionError("peer closed before the full transfer")
        remaining = remaining[count:]


def transfer(connection):
    connection.settimeout(30)
    connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    request = bytearray(REQUEST.size)
    receive_exact(connection, request)
    magic, direction, size = REQUEST.unpack(request)
    if magic != b"XNP1" or direction not in (b"U", b"D") or not 0 < size <= MAX_BYTES:
        raise ValueError("invalid netperf request")
    start = time.monotonic_ns()
    connection.sendall(b"R")

    if direction == b"U":
        buffer = memoryview(bytearray(len(BLOCK)))
        for offset in range(0, size, len(buffer)):
            receive_exact(connection, buffer[:min(len(buffer), size - offset)])
    else:
        buffer = memoryview(BLOCK)
        for offset in range(0, size, len(buffer)):
            connection.sendall(buffer[:min(len(buffer), size - offset)])
        if connection.recv(1) != b"K":
            raise ConnectionError("guest did not confirm the full download")

    elapsed_ns = time.monotonic_ns() - start
    connection.sendall(b"K")
    return ("upload" if direction == b"U" else "download"), size, elapsed_ns


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bind", default="127.0.0.1", help="listen address (default: %(default)s)")
    parser.add_argument("--port", type=int, default=5209, help="listen port (default: %(default)s)")
    args = parser.parse_args()
    if not 0 <= args.port <= 65535:
        parser.error("--port must be between 0 and 65535")

    family = socket.AF_INET6 if ":" in args.bind else socket.AF_INET
    with socket.create_server((args.bind, args.port), family=family) as server:
        print(f"Netperf listening on {args.bind} port {server.getsockname()[1]}", flush=True)
        try:
            while True:
                connection, address = server.accept()
                with connection:
                    try:
                        direction, size, elapsed_ns = transfer(connection)
                        mbps = size * 8000 / elapsed_ns
                        print(f"netperf-peer direction={direction} bytes={size} elapsed_ns={elapsed_ns} "
                              f"mbps={mbps:.2f}", flush=True)
                    except (OSError, ValueError) as error:
                        print(f"netperf-peer {address[0]} error={error}", flush=True)
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()
