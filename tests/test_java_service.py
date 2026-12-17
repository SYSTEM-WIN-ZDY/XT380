"""Reject incomplete service/JIT evidence and validate the actual host protocol fixtures."""
import http.client
import socket
import ssl
import struct
import tempfile
from pathlib import Path
import unittest

import java_service


class JavaServiceTests(unittest.TestCase):
    def test_missing_failed_duplicate_and_unordered_cases_are_rejected(self):
        token = "test-token"
        complete = "\n".join(line for name in java_service.CASES
                             for line in ("CASE_START " + name, "CASE_PASS " + name))
        complete += "\nJAVA_SERVICE_PASS " + token + " cases=8\n"
        self.assertEqual(java_service.check_output(complete, token), list(java_service.CASES))
        for broken in (complete.replace("CASE_PASS dns_tcp\n", ""),
                       complete.replace("CASE_PASS tls_validation", "CASE_FAIL tls_validation"),
                       complete + "CASE_PASS http_server\n",
                       complete.replace("CASE_START dns_tcp\nCASE_PASS dns_tcp",
                                        "CASE_PASS dns_tcp\nCASE_START dns_tcp"),
                       complete.replace("test-token", "other-token")):
            with self.subTest(output=broken), self.assertRaises(AssertionError):
                java_service.check_output(broken, token)

    def test_both_application_entries_need_installed_c1_and_c2_code(self):
        def record(method, compiler):
            return f'<nmethod method="{method}" compiler="{compiler}" entry="0x40001000" size="128"/>'
        contents = "".join(record(method, compiler) for method in (java_service.MAIN, java_service.SERVER_MAIN)
                           for compiler in ("c1", "c2"))
        self.assertEqual(len(java_service.compiled_methods("<hotspot_log>" + contents + "</hotspot_log>")), 4)
        for broken in (contents.replace('compiler="c2"', 'compiler="unknown"'),
                       contents.replace('entry="0x40001000"', 'entry="0"'),
                       contents.replace('size="128"', 'size="0"'),
                       contents.replace(java_service.SERVER_MAIN, "xj380.service.Other main ()V")):
            with self.subTest(log=broken), self.assertRaises(AssertionError):
                java_service.compiled_methods("<hotspot_log>" + broken + "</hotspot_log>")

    def test_timeout_peer_sends_no_response_and_observes_cancellation(self):
        with tempfile.TemporaryDirectory(prefix="xj380-java-cancel-") as folder:
            with java_service.Fixture(folder, "cancel-token") as fixture:
                with socket.create_connection(("127.0.0.1", fixture.ports["http"]), 3) as peer:
                    peer.sendall(b"GET /slow HTTP/1.1\r\nHost: localhost\r\nX-Probe: cancel-token\r\n\r\n")
                    peer.settimeout(.15)
                    with self.assertRaises(socket.timeout):
                        peer.recv(1)
                self.assertTrue(fixture.http_timeout_cancelled.wait(3))
                self.assertIn({"protocol": "http_timeout", "token_valid": True, "client_cancelled": True},
                              fixture.records)

    def test_fixtures_provide_real_dns_tcp_and_authenticated_https(self):
        with tempfile.TemporaryDirectory(prefix="xj380-java-peers-") as folder:
            with java_service.Fixture(folder, "fixture-token") as fixture:
                question = b"".join(bytes([len(label)]) + label.encode()
                                    for label in "fixture-token.java.test".split(".")) + b"\0"
                message = struct.pack("!HHHHHH", 321, 0x100, 1, 0, 0, 0) + question + struct.pack("!HH", 1, 1)
                with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
                    udp.settimeout(3)
                    udp.sendto(message, ("127.0.0.1", fixture.ports["dns"]))
                    reply, _ = udp.recvfrom(1024)
                self.assertEqual(reply[:2], message[:2])
                self.assertEqual(reply[-4:], socket.inet_aton("10.0.2.2"))
                self.assertEqual(struct.unpack_from("!H", reply, 6)[0], 1)
                with socket.create_connection(("127.0.0.1", fixture.ports["tcp"]), 3) as tcp:
                    tcp.sendall(b"tcp-fixture")
                    tcp.shutdown(socket.SHUT_WR)
                    self.assertEqual(tcp.recv(100), b"tcp-fixture")
                context = ssl.create_default_context(cafile=str(Path(folder) / "ca.pem"))
                with socket.create_connection(("127.0.0.1", fixture.ports["https"]), 3) as raw:
                    with context.wrap_socket(raw, server_hostname="127.0.0.1") as authenticated:
                        self.assertTrue(authenticated.getpeercert())
                with self.assertRaises(ssl.SSLCertVerificationError):
                    with socket.create_connection(("127.0.0.1", fixture.ports["https"]), 3) as raw:
                        context.wrap_socket(raw, server_hostname="wrong.java.test")
                with self.assertRaises(ssl.SSLCertVerificationError):
                    with socket.create_connection(("127.0.0.1", fixture.ports["https"]), 3) as raw:
                        ssl.create_default_context().wrap_socket(raw, server_hostname="127.0.0.1")


if __name__ == "__main__":
    unittest.main()
