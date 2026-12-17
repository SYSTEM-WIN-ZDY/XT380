"""Exercise concurrent real sockets and error propagation for the QEMU HTTP client."""
import concurrent.futures
import http.server
import socket
import threading
import unittest

from qemu_http_client import SourcePorts, connection


class SourcePortTests(unittest.TestCase):
    def test_parallel_connections_across_batches_keep_distinct_tuples(self):
        received = []
        lock = threading.Lock()

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                with lock:
                    received.append((self.client_address[1], self.path))
                self.send_response(200)
                self.send_header('Content-Length', '2')
                self.send_header('Connection', 'close')
                self.end_headers()
                self.wfile.write(b'ok')

            def log_message(self, *_):
                pass

        server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        ports = SourcePorts()

        def request(index):
            peer = connection(server.server_port, 5, ports)
            try:
                peer.request('GET', '/' + str(index))
                response = peer.getresponse()
                self.assertEqual((response.status, response.read()), (200, b'ok'))
            finally:
                peer.close()

        try:
            for start in (0, 24):
                with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
                    list(pool.map(request, range(start, start + 24)))
        finally:
            server.shutdown()
            server.server_close()
            thread.join(timeout=5)
        self.assertEqual(len(received), 48)
        self.assertEqual(len(set(port for port, _ in received)), 48)
        self.assertEqual(set(path for _, path in received), {'/' + str(i) for i in range(48)})
        self.assertEqual(ports.snapshot(), sorted(port for port, _ in received))

    def test_real_connect_failure_is_not_retried(self):
        with socket.socket() as unused:
            unused.bind(('127.0.0.1', 0))
            ports = SourcePorts()
            peer = connection(unused.getsockname()[1], 2, ports)
            try:
                with self.assertRaises(ConnectionRefusedError):
                    peer.request('GET', '/')
            finally:
                peer.close()
            self.assertEqual(len(ports.snapshot()), 1)


if __name__ == '__main__':
    unittest.main()
