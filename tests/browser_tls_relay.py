"""Optional test transport through the Windows loopback CONNECT proxy.

This forwards TLS bytes unchanged, and plain HTTP for explicitly opened HTTP
URLs. The guest/browser still negotiates TLS with and verifies the real public
server. No CA injection, HTTPS interception or product networking changes are
involved. Only the public Baidu resources and xingjisoft.com result destination
named in the browser verification scope may be tunneled, to ports 443 and 80
respectively. SNI and HTTP Host must pass the same strict domain allowlist.
"""
import argparse
import base64
import json
import socket
import socketserver
import ssl
import subprocess
import threading
import time


ALLOWED_SUFFIXES = ("baidu.com", "bdstatic.com", "bcebos.com", "xingjisoft.com")
# The real page-2 result selected in LAYOUT1 redirects to this public news host.
# Keep it exact: unrelated hosts under zol.com.cn are not implicitly trusted.
ALLOWED_HOSTS = ("game.zol.com.cn",)


def allowed_host(host):
    if not host or len(host) > 253 or any(ch not in "abcdefghijklmnopqrstuvwxyz0123456789-." for ch in host):
        return False
    if any(not label or len(label) > 63 or label.startswith("-") or label.endswith("-") for label in host.split(".")):
        return False
    return host in ALLOWED_HOSTS or any(host == suffix or host.endswith("." + suffix) for suffix in ALLOWED_SUFFIXES)


def client_hello_sni(connection):
    """Read a bounded, possibly record-fragmented ClientHello and retain bytes."""
    wire = bytearray()
    handshake = bytearray()

    def receive(size):
        result = bytearray()
        while len(result) < size:
            part = connection.recv(size - len(result))
            if not part:
                raise ValueError("truncated ClientHello")
            result.extend(part)
        return result

    for _ in range(16):
        header = receive(5)
        size = int.from_bytes(header[3:5], "big")
        if header[0] != 22 or header[1] != 3 or size > 18432 or len(wire) + size + 5 > 65536:
            raise ValueError("invalid or excessive ClientHello records")
        record = receive(size)
        wire.extend(header)
        wire.extend(record)
        handshake.extend(record)
        if len(handshake) < 4:
            continue
        length = int.from_bytes(handshake[1:4], "big")
        if handshake[0] != 1 or length > 65532:
            raise ValueError("expected ClientHello")
        if len(handshake) < length + 4:
            continue
        hello = handshake[4:length + 4]

        def advance(pos, size):
            if pos + size > len(hello):
                raise ValueError("malformed ClientHello")
            return pos + size

        position = advance(0, 34)
        session_size = hello[position]
        position = advance(position + 1, session_size)
        cipher_size = int.from_bytes(hello[position:advance(position, 2)], "big")
        position = advance(position + 2, cipher_size)
        compression_size = hello[position]
        position = advance(position + 1, compression_size)
        extension_size = int.from_bytes(hello[position:advance(position, 2)], "big")
        position += 2
        end = advance(position, extension_size)
        while position + 4 <= end:
            kind = int.from_bytes(hello[position:position + 2], "big")
            size = int.from_bytes(hello[position + 2:position + 4], "big")
            position += 4
            if position + size > end:
                raise ValueError("malformed TLS extension")
            if kind == 0:
                extension = hello[position:position + size]
                if len(extension) < 5 or int.from_bytes(extension[:2], "big") != len(extension) - 2:
                    raise ValueError("malformed SNI")
                cursor = 2
                while cursor + 3 <= len(extension):
                    name_type = extension[cursor]
                    name_size = int.from_bytes(extension[cursor + 1:cursor + 3], "big")
                    cursor += 3
                    if cursor + name_size > len(extension):
                        raise ValueError("truncated SNI")
                    if name_type == 0:
                        host = extension[cursor:cursor + name_size].decode("ascii").lower()
                        if not allowed_host(host):
                            raise ValueError("SNI is outside the browser verification allowlist")
                        return host, bytes(wire)
                    cursor += name_size
            position += size
        raise ValueError("ClientHello has no allowed hostname SNI")
    raise ValueError("too many fragmented TLS records")


def http_request_host(connection):
    """Read a bounded plain HTTP GET header for an explicitly requested URL."""
    wire = bytearray()
    while not wire.endswith(b"\r\n\r\n"):
        if len(wire) >= 32768:
            raise ValueError("excessive HTTP header")
        byte = connection.recv(1)
        if not byte:
            raise ValueError("truncated HTTP request")
        wire.extend(byte)
    lines = bytes(wire).decode("ascii").split("\r\n")
    if not lines[0].startswith(("GET /", "HEAD /")):
        raise ValueError("only public GET/HEAD requests may be relayed")
    hosts = [line.split(":", 1)[1].strip().lower() for line in lines[1:] if line.lower().startswith("host:")]
    if len(hosts) != 1 or not allowed_host(hosts[0]):
        raise ValueError("HTTP Host is outside the browser verification allowlist")
    return hosts[0], bytes(wire)


def powershell_tunnel(host, proxy_port, remote_port=443):
    # host has passed a strict ASCII hostname allowlist; proxy destination is
    # the existing Windows loopback HTTP CONNECT proxy, never an arbitrary IP.
    script = r"""
$ErrorActionPreference = 'Stop'
$relayClient = New-Object System.Net.Sockets.TcpClient
try {
    $connecting = $relayClient.ConnectAsync('127.0.0.1', PROXY_PORT)
    if (-not $connecting.Wait(10000)) { throw 'Windows loopback proxy connect timed out' }
    $null = $connecting.GetAwaiter().GetResult()
    $relayStream = $relayClient.GetStream()
    $relayStream.ReadTimeout = 15000
    $relayStream.WriteTimeout = 15000
    $connectBytes = [Text.Encoding]::ASCII.GetBytes("CONNECT PUBLIC_HOST:REMOTE_PORT HTTP/1.1`r`nHost: PUBLIC_HOST:REMOTE_PORT`r`n`r`n")
    $relayStream.Write($connectBytes, 0, $connectBytes.Length)
    $relayStream.Flush()
    $responseBytes = New-Object 'System.Collections.Generic.List[byte]'
    while ($responseBytes.Count -lt 16384) {
        $nextByte = $relayStream.ReadByte()
        if ($nextByte -lt 0) { throw 'Proxy closed before CONNECT response' }
        $responseBytes.Add([byte]$nextByte)
        $count = $responseBytes.Count
        if ($count -ge 4 -and $responseBytes[$count-4] -eq 13 -and $responseBytes[$count-3] -eq 10 -and
            $responseBytes[$count-2] -eq 13 -and $responseBytes[$count-1] -eq 10) { break }
    }
    $responseText = [Text.Encoding]::ASCII.GetString($responseBytes.ToArray())
    if ($responseText -notmatch '^HTTP/1\.[01] 200(?: |\r)') { throw 'Proxy rejected CONNECT' }
    $relayStream.ReadTimeout = 120000
    $relayStream.WriteTimeout = 120000
    $binaryIn = [Console]::OpenStandardInput()
    $binaryOut = [Console]::OpenStandardOutput()
    $sending = $binaryIn.CopyToAsync($relayStream)
    $receiving = $relayStream.CopyToAsync($binaryOut)
    $null = [Threading.Tasks.Task]::WaitAny([Threading.Tasks.Task[]]@($sending, $receiving), 120000)
    $binaryOut.Flush()
} finally {
    $relayClient.Close()
}
""".replace("PUBLIC_HOST", host).replace("PROXY_PORT", str(proxy_port)).replace("REMOTE_PORT", str(remote_port))
    encoded = base64.b64encode(script.encode("utf-16-le")).decode("ascii")
    return subprocess.Popen(["powershell.exe", "-NoProfile", "-NonInteractive", "-EncodedCommand", encoded],
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)


class VerifiedTlsRelay:
    def __init__(self, proxy_port=7890):
        if not 1 <= proxy_port <= 65535:
            raise ValueError("invalid loopback proxy port")
        self.proxy_port = proxy_port
        self.events = []
        self.processes = set()
        self.connections = set()
        self.closed = False
        self.lock = threading.Lock()
        owner = self

        class Handler(socketserver.BaseRequestHandler):
            def handle(self):
                process = None
                host = None
                try:
                    with owner.lock:
                        if owner.closed:
                            return
                        owner.connections.add(self.request)
                    self.request.settimeout(15)
                    first = self.request.recv(1, socket.MSG_PEEK)
                    if first == b"\x16":
                        host, initial = client_hello_sni(self.request)
                        remote_port = 443
                    else:
                        host, initial = http_request_host(self.request)
                        remote_port = 80
                    process = powershell_tunnel(host, owner.proxy_port, remote_port)
                    with owner.lock:
                        owner.processes.add(process)
                        closing = owner.closed
                    if closing:
                        return
                    self.request.settimeout(120)
                    process.stdin.write(initial)
                    process.stdin.flush()
                    owner.events.append({"host": host, "port": remote_port, "event": "connect", "time": time.monotonic()})

                    def send():
                        try:
                            while True:
                                data = self.request.recv(65536)
                                if not data:
                                    break
                                process.stdin.write(data)
                                process.stdin.flush()
                        except (OSError, ValueError):
                            pass
                        finally:
                            try:
                                process.stdin.close()
                            except OSError:
                                pass

                    sender = threading.Thread(target=send, daemon=True)
                    sender.start()
                    while True:
                        data = process.stdout.read1(65536)
                        if not data:
                            break
                        self.request.sendall(data)
                    process.wait(timeout=3)
                    error = process.stderr.read(4096)
                    if process.returncode:
                        owner.events.append({"host": host, "event": "proxy-error",
                                             "detail": error.decode("utf-8", errors="replace")})
                except Exception as error:
                    owner.events.append({"host": host, "event": "error", "detail": str(error)})
                finally:
                    with owner.lock:
                        owner.connections.discard(self.request)
                    if process is not None:
                        if process.poll() is None:
                            process.terminate()
                            try:
                                process.wait(timeout=3)
                            except subprocess.TimeoutExpired:
                                process.kill()
                                process.wait(timeout=3)
                        with owner.lock:
                            owner.processes.discard(process)
                    try:
                        self.request.shutdown(socket.SHUT_RDWR)
                    except OSError:
                        pass

        class Server(socketserver.ThreadingTCPServer):
            daemon_threads = True
            block_on_close = False

        self.server = Server(("127.0.0.1", 0), Handler)
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def close(self):
        with self.lock:
            if self.closed:
                return
            self.closed = True
            connections = list(self.connections)
        for connection in connections:
            try:
                connection.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            connection.close()
        self.server.shutdown()
        self.server.server_close()
        with self.lock:
            processes = list(self.processes)
        for process in processes:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=3)
        self.thread.join(timeout=3)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", default="www.baidu.com", help="allowlisted SNI hostname to verify")
    args = parser.parse_args()
    if not allowed_host(args.probe):
        parser.error("probe host is outside the browser verification allowlist")
    with VerifiedTlsRelay() as relay:
        context = ssl.create_default_context()
        with socket.create_connection(("127.0.0.1", relay.port), timeout=20) as raw:
            with context.wrap_socket(raw, server_hostname=args.probe) as secure:
                secure.sendall((f"GET / HTTP/1.1\r\nHost: {args.probe}\r\nConnection: close\r\n"
                                "User-Agent: XJ380Browser/0.2\r\nAccept-Encoding: identity\r\n\r\n").encode("ascii"))
                status = secure.recv(4096).split(b"\r\n", 1)[0].decode("ascii", errors="replace")
                print(json.dumps({"result": "PASS", "tls": secure.version(), "verified_hostname": args.probe,
                                  "http_status": status, "relay_port": relay.port}), flush=True)
        print(json.dumps({"relay_events": relay.events}), flush=True)


if __name__ == "__main__":
    main()
