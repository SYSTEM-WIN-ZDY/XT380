"""Loopback QEMU HTTP clients with distinct TCP tuples across a single boot."""
import http.client
import socket
import threading


class SourcePorts:
    def __init__(self):
        self._lock = threading.Lock()
        self._used = set()

    def connect(self, address, timeout):
        # A hostfwd accepts the host connection before its guest handshake.
        # Reusing a recently closed host source port can hit the guest's
        # two-MSL TIME_WAIT tuple. Allocate a fresh tuple before sending SYN;
        # an actual connect/HTTP failure is propagated without retrying it.
        for _ in range(1024):
            peer = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            try:
                peer.settimeout(timeout)
                peer.bind(('127.0.0.1', 0))
                port = peer.getsockname()[1]
                with self._lock:
                    fresh = port not in self._used
                    if fresh:
                        self._used.add(port)
                if not fresh:
                    peer.close()
                    continue
                peer.connect(address)
                peer.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                return peer
            except BaseException:
                peer.close()
                raise
        raise RuntimeError('could not allocate a fresh local TCP source port')

    def snapshot(self):
        with self._lock:
            return sorted(self._used)


class LoopbackHTTPConnection(http.client.HTTPConnection):
    def __init__(self, port, timeout, source_ports):
        super().__init__('127.0.0.1', port, timeout=timeout)
        self.source_ports = source_ports

    def connect(self):
        self.sock = self.source_ports.connect((self.host, self.port), self.timeout)


def connection(port, timeout, source_ports=None):
    if source_ports is None:
        return http.client.HTTPConnection('127.0.0.1', port, timeout=timeout)
    return LoopbackHTTPConnection(port, timeout, source_ports)
