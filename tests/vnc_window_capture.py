"""Read-only RFB capture for a disposable VM's authenticated loopback console.

No keyboard, pointer or clipboard data is sent. Only raw true-color frames are
requested, with full coverage required before returning an observation.
"""
import socket
import struct
import time
import threading


def receive(stream, count):
    data = bytearray()
    while len(data) < count:
        block = stream.recv(count - len(data))
        if not block:
            raise RuntimeError("VNC console closed during capture")
        data.extend(block)
    return bytes(data)


class VncSession:
    def __init__(self, host, port, password, timeout=15):
        from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
        stream = socket.create_connection((host, port), timeout=timeout)
        stream.settimeout(timeout)
        version = receive(stream, 12)
        assert version.startswith(b"RFB 003."), version
        minor = int(version[8:11])
        stream.sendall(b"RFB 003.008\n" if minor >= 8 else b"RFB 003.003\n")
        if minor >= 8:
            count = receive(stream, 1)[0]
            methods = receive(stream, count)
            assert 2 in methods, "The disposable console did not offer password authentication"
            stream.sendall(b"\x02")
        else:
            assert struct.unpack(">I", receive(stream, 4))[0] == 2
        challenge = receive(stream, 16)
        # RFB VNC authentication reverses the bits of each password octet before DES.
        key = bytes(int(f"{value:08b}"[::-1], 2) for value in password.encode("ascii")[:8].ljust(8, b"\0"))
        encryptor = Cipher(algorithms.TripleDES(key), modes.ECB()).encryptor()
        stream.sendall(encryptor.update(challenge) + encryptor.finalize())
        assert struct.unpack(">I", receive(stream, 4))[0] == 0, "VNC authentication failed"
        stream.sendall(b"\x01")
        initial = receive(stream, 24)
        width, height = struct.unpack_from(">HH", initial)
        name_length = struct.unpack_from(">I", initial, 20)[0]
        assert name_length < 65536
        receive(stream, name_length)
        assert 0 < width <= 16384 and 0 < height <= 16384
        pixel_format = struct.pack(">BBBBHHHBBBxxx", 32, 24, 0, 1, 255, 255, 255, 16, 8, 0)
        stream.sendall(b"\0\0\0\0" + pixel_format)
        stream.sendall(struct.pack(">BBHiii", 2, 0, 3, 0, -223, -224))
        self.stream, self.width, self.height, self.timeout = stream, width, height, timeout
        self.pixels = self.covered = None
        # A desktop acceptance controller can explicitly share this one owned
        # connection. Serialize its complete messages with capture requests.
        self.send_lock = threading.Lock()

    def send(self, message):
        with self.send_lock:
            self.stream.sendall(message)

    def capture(self):
        stream, width, height, timeout = self.stream, self.width, self.height, self.timeout
        # RFB is a retained framebuffer protocol: partial later updates replace
        # rectangles in the last complete image. Some Workstation screen-target
        # updates remain partial even after a nonincremental request. Discarding
        # known unchanged pixels on every call would strand a valid observer.
        pixels = self.pixels if self.pixels is not None else bytearray(width * height * 3)
        covered = self.covered if self.covered is not None else bytearray(width * height)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            self.send(struct.pack(">BBHHHH", 3, 0, 0, 0, width, height))
            while True:
                message = receive(stream, 1)[0]
                if message == 2:  # Bell; no payload and no input action.
                    continue
                if message == 3:  # Discard server clipboard notifications without storing/logging them.
                    length = struct.unpack_from(">I", receive(stream, 7), 3)[0]
                    assert length <= 1024 * 1024
                    receive(stream, length)
                    continue
                assert message == 0, f"Unsupported RFB server message {message}"
                break
            rectangles = struct.unpack_from(">H", receive(stream, 3), 1)[0]
            for _ in range(rectangles):
                x, y, w, h, encoding = struct.unpack(">HHHHi", receive(stream, 12))
                if encoding == -224:
                    break
                if encoding == -223:
                    assert x == y == 0 and 0 < w <= 16384 and 0 < h <= 16384
                    width, height = w, h
                    pixels = bytearray(width * height * 3)
                    covered = bytearray(width * height)
                    continue
                assert encoding == 0 and x + w <= width and y + h <= height
                raw = receive(stream, w * h * 4)
                for row in range(h):
                    block = raw[row * w * 4:(row + 1) * w * 4]
                    rgb = bytearray(w * 3)
                    rgb[0::3], rgb[1::3], rgb[2::3] = block[2::4], block[1::4], block[0::4]
                    off = ((y + row) * width + x) * 3
                    pixels[off:off + w * 3] = rgb
                    off = (y + row) * width + x
                    covered[off:off + w] = b"\x01" * w
            if all(covered):
                self.width, self.height = width, height
                self.pixels, self.covered = pixels, covered
                return width, height, bytes(pixels)
        raise TimeoutError("VNC did not return a complete framebuffer")

    def close(self):
        try:
            self.stream.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.stream.close()


class VncObserver:
    """Keep a real display client attached before the GPU updates its scanout."""
    def __init__(self, host, port, password, timeout=15):
        self.host, self.port, self.password, self.timeout = host, port, password, timeout
        self.session = VncSession(host, port, password, timeout)
        self.done = threading.Event()
        self.lock = threading.Lock()
        self.frame = None
        self.error = None
        self.worker = threading.Thread(target=self._run, daemon=True)
        self.worker.start()

    def _run(self):
        try:
            while not self.done.is_set():
                try:
                    frame = self.session.capture()
                except TimeoutError:
                    # Workstation can leave a quiet retained display connection
                    # idle through long guest retry backoffs. Reconnect and request
                    # a fresh full frame instead of turning a read timeout into a
                    # permanent observation failure.
                    self.session.close()
                    session = VncSession(self.host, self.port, self.password, self.timeout)
                    with self.lock:
                        self.session = session
                        self.frame = None
                    continue
                with self.lock:
                    self.frame = frame
                self.done.wait(.1)
        except Exception as exc:
            if not self.done.is_set():
                with self.lock:
                    self.error = exc

    def latest(self):
        with self.lock:
            if self.error:
                raise self.error
            return self.frame

    def close(self):
        self.done.set()
        self.session.close()
        self.worker.join(timeout=5)
        assert not self.worker.is_alive(), "VNC observer did not stop"


def capture_vnc(host, port, password, timeout=15):
    session = VncSession(host, port, password, timeout)
    try:
        return session.capture()
    finally:
        session.close()
