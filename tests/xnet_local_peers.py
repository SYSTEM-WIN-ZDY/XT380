# SPDX-License-Identifier: Apache-2.0
"""Disposable loopback HTTP/TLS peers; no internet or system trust-store changes."""
from datetime import datetime, timedelta, timezone
import ipaddress
import socket
import ssl
import threading
import time

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import rsa
from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID


class LocalPeers:
    def __init__(self, work, ipv6=False, connection_timeout=3):
        self.work = work
        self.ipv6 = ipv6
        self.connection_timeout = connection_timeout
        self.disconnects = []
        self.stop = threading.Event()
        self.requests = []
        self.errors = []
        self.listeners = []
        self.threads = []
        self.ports = {}
        now = datetime.now(timezone.utc)
        ca_key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
        ca_name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "XNet disposable test CA")])
        ca = (x509.CertificateBuilder().subject_name(ca_name).issuer_name(ca_name)
              .public_key(ca_key.public_key()).serial_number(x509.random_serial_number())
              .not_valid_before(now - timedelta(days=2)).not_valid_after(now + timedelta(days=30))
              .add_extension(x509.BasicConstraints(ca=True, path_length=0), critical=True)
              .add_extension(x509.KeyUsage(True, False, False, False, False, True, True, False, False), critical=True)
              .sign(ca_key, hashes.SHA256()))
        self.ca = ca.public_bytes(serialization.Encoding.PEM)
        (work / "ca.pem").write_bytes(self.ca)
        key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
        (work / "key.pem").write_bytes(key.private_bytes(serialization.Encoding.PEM,
                                                       serialization.PrivateFormat.PKCS8,
                                                       serialization.NoEncryption()))
        for kind in ("trusted", "tls12", "expired", "future", "untrusted"):
            start, end = now - timedelta(days=1), now + timedelta(days=7)
            if kind == "expired": start, end = now - timedelta(days=7), now - timedelta(days=1)
            if kind == "future": start, end = now + timedelta(days=1), now + timedelta(days=7)
            signer, issuer = ca_key, ca_name
            if kind == "untrusted": signer = key
            cert = (x509.CertificateBuilder()
                    .subject_name(x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "localhost")]))
                    .issuer_name(issuer).public_key(key.public_key()).serial_number(x509.random_serial_number())
                    .not_valid_before(start).not_valid_after(end)
                    .add_extension(x509.BasicConstraints(ca=False, path_length=None), critical=True)
                    .add_extension(x509.ExtendedKeyUsage([ExtendedKeyUsageOID.SERVER_AUTH]), critical=False)
                    .add_extension(x509.SubjectAlternativeName([x509.DNSName("localhost"),
                                  x509.IPAddress(ipaddress.ip_address("127.0.0.1")),
                                  x509.IPAddress(ipaddress.ip_address("10.0.2.2")),
                                  x509.IPAddress(ipaddress.ip_address("::1")),
                                  x509.IPAddress(ipaddress.ip_address("fd58:4a38::2")),
                                  x509.DNSName("v6.test"), x509.DNSName("fallback.test")]), critical=False)
                    .sign(signer, hashes.SHA256()))
            pem = work / (kind + ".pem")
            pem.write_bytes(cert.public_bytes(serialization.Encoding.PEM))
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            context.minimum_version = ssl.TLSVersion.TLSv1_2
            context.maximum_version = ssl.TLSVersion.TLSv1_2 if kind == "tls12" else ssl.TLSVersion.TLSv1_3
            context.load_cert_chain(pem, work / "key.pem")
            self._listen(kind, context)
        self._listen("plain", None)
        self._listen("drop", None)

    def _listen(self, kind, context):
        listener = socket.socket(socket.AF_INET6 if self.ipv6 else socket.AF_INET)
        listener.bind(("::1" if self.ipv6 else "127.0.0.1", 0))
        listener.listen(32)
        listener.settimeout(0.2)
        self.listeners.append(listener)
        self.ports[kind] = listener.getsockname()[1]

        def accept():
            while not self.stop.is_set():
                try:
                    connection, _ = listener.accept()
                except socket.timeout:
                    continue
                except OSError:
                    return
                thread = threading.Thread(target=self._serve, args=(kind, context, connection), daemon=True)
                self.threads.append(thread)
                thread.start()
        thread = threading.Thread(target=accept, daemon=True)
        self.threads.append(thread)
        thread.start()

    def _serve(self, kind, context, connection):
        started = time.monotonic()
        try:
            connection.settimeout(self.connection_timeout)
            if kind == "drop":
                connection.recv(4096)
                return
            if context:
                connection = context.wrap_socket(connection, server_side=True)
            received = b""
            while b"\r\n\r\n" not in received:
                part = connection.recv(4096)
                if not part: return
                received += part
                if len(received) > 65536: raise AssertionError("request header limit")
            head, body = received.split(b"\r\n\r\n", 1)
            fields = {}
            for line in head.split(b"\r\n")[1:]:
                name, value = line.split(b":", 1)
                fields[name.lower()] = value.strip()
            length = int(fields.get(b"content-length", b"0"))
            while len(body) < length:
                part = connection.recv(4096)
                if not part: raise AssertionError("request body truncated")
                body += part
            path = head.split(b" ", 2)[1]
            self.requests.append((kind, head, body))
            if path.startswith(b"/keepalive"):
                self._persistent(kind, connection, path)
                return
            if path == b"/slow":
                time.sleep(0.3)
            if path == b"/chunked":
                reply = (b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nX-Test: secure\r\n\r\n"
                         b"3;x=y\r\na\x00b\r\n2\r\n\xffz\r\n0\r\nX-End: yes\r\n\r\n")
            elif path == b"/redirect":
                reply = b"HTTP/1.1 302 Found\r\nLocation: ./binary\r\nContent-Length: 0\r\n\r\n"
            elif path == b"/truncated":
                reply = b"HTTP/1.1 200 OK\r\nContent-Length: 20\r\n\r\nshort"
            elif path == b"/raw-close":
                reply = b"HTTP/1.0 200 OK\r\n\r\nshort"
            else:
                payload = body if path == b"/echo" else b"a\x00b\xffz"
                reply = (b"HTTP/1.1 200 OK\r\nX-Test: secure\r\nContent-Length: " +
                         str(len(payload)).encode() + b"\r\n\r\n" + payload)
            for start in range(0, len(reply), 7):
                connection.sendall(reply[start:start + 7])
            if context and path not in (b"/raw-close", b"/truncated"):
                connection.unwrap().close()
        except (ssl.SSLError, ConnectionError, TimeoutError, OSError) as error:
            # Cert rejection, cancellation, Close and HTTP message completion
            # intentionally terminate some peers before their reciprocal alert.
            self.disconnects.append({"kind": kind, "error": repr(error),
                                     "seconds": time.monotonic() - started})
        except Exception as error:
            self.errors.append(repr(error))
        finally:
            connection.close()

    def _persistent(self, kind, connection, path):
        while True:
            if path == b"/keepalive/slow":
                time.sleep(0.3)
            if path == b"/keepalive/chunked":
                reply = (b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                         b"3\r\na\x00b\r\n2\r\n\xffz\r\n0\r\nX-End: yes\r\n\r\n")
            elif path == b"/keepalive/close":
                reply = b"HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 5\r\n\r\na\x00b\xffz"
            elif path == b"/keepalive/truncated":
                connection.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 20\r\n\r\nshort")
                return
            else:
                reply = b"HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\na\x00b\xffz"
            for start in range(0, len(reply), 7):
                connection.sendall(reply[start:start + 7])
            if path == b"/keepalive/close":
                return
            received = b""
            while b"\r\n\r\n" not in received:
                part = connection.recv(4096)
                if not part:
                    return
                received += part
                if len(received) > 65536:
                    raise AssertionError("persistent request header limit")
            head, body = received.split(b"\r\n\r\n", 1)
            path = head.split(b" ", 2)[1]
            self.requests.append((kind, head, body))

    def close(self):
        self.stop.set()
        for listener in self.listeners:
            listener.close()
        for thread in list(self.threads):
            thread.join(timeout=0.4)
