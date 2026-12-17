"""Validate retained RFB image updates and resize coverage with real sockets."""
import importlib.util
from pathlib import Path
import socket
import struct
import threading
import unittest

spec = importlib.util.spec_from_file_location('vnc_capture', Path(__file__).with_name('vnc_window_capture.py'))
capture = importlib.util.module_from_spec(spec)
spec.loader.exec_module(capture)


class VncCaptureTests(unittest.TestCase):
    def test_observer_reconnects_after_idle_read_timeout(self):
        sessions = []

        class Session:
            def __init__(self, host, port, password, timeout):
                self.closed = False
                self.calls = 0
                sessions.append(self)

            def capture(self):
                self.calls += 1
                if len(sessions) == 1:
                    raise TimeoutError("idle display connection")
                return 2, 2, bytes((len(sessions), 0, 0)) * 4

            def close(self):
                self.closed = True

        old_session = capture.VncSession
        capture.VncSession = Session
        observer = capture.VncObserver("127.0.0.1", 5900, "test", timeout=1)
        try:
            deadline = __import__('time').monotonic() + 2
            frame = None
            while __import__('time').monotonic() < deadline:
                frame = observer.latest()
                if frame:
                    break
                __import__('time').sleep(.01)
            self.assertEqual(frame, (2, 2, bytes((2, 0, 0)) * 4))
            self.assertEqual(len(sessions), 2)
            self.assertTrue(sessions[0].closed)
        finally:
            observer.close()
            capture.VncSession = old_session

    def test_partial_updates_preserve_complete_pixels_and_resize_requires_coverage(self):
        client, server = socket.socketpair()
        client.settimeout(2)
        server.settimeout(2)
        session = capture.VncSession.__new__(capture.VncSession)
        session.stream, session.width, session.height, session.timeout = client, 4, 3, 2
        session.pixels = session.covered = None
        session.send_lock = threading.Lock()
        errors = []

        def rectangle(x, y, width, height, color):
            return struct.pack('>HHHHi', x, y, width, height, 0) + bytes((color[2], color[1], color[0], 0)) * width * height

        def serve():
            try:
                for rows in (
                    [rectangle(0, 0, 4, 3, (10, 20, 30))],
                    [rectangle(1, 1, 2, 1, (91, 27, 3))],
                    [],
                    [struct.pack('>HHHHi', 0, 0, 2, 2, -223), rectangle(0, 0, 2, 1, (1, 2, 3))],
                    [rectangle(0, 1, 2, 1, (4, 5, 6))],
                ):
                    request = capture.receive(server, 10)
                    assert request[:2] == b'\x03\0'
                    server.sendall(struct.pack('>BBH', 0, 0, len(rows)) + b''.join(rows))
            except Exception as error:
                errors.append(error)
            finally:
                server.close()

        thread = threading.Thread(target=serve)
        thread.start()
        try:
            first = session.capture()
            self.assertEqual(first, (4, 3, bytes((10, 20, 30)) * 12))
            expected = bytearray(first[2])
            expected[(4 + 1) * 3:(4 + 3) * 3] = bytes((91, 27, 3)) * 2
            self.assertEqual(session.capture(), (4, 3, bytes(expected)))
            self.assertEqual(session.capture(), (4, 3, bytes(expected)))
            self.assertEqual(session.capture(), (2, 2, bytes((1, 2, 3)) * 2 + bytes((4, 5, 6)) * 2))
            self.assertEqual(first[2], bytes((10, 20, 30)) * 12)  # Published snapshots are immutable.
        finally:
            client.close()
            thread.join(timeout=3)
        self.assertFalse(thread.is_alive())
        self.assertEqual(errors, [])


if __name__ == '__main__':
    unittest.main()
