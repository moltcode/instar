#!/usr/bin/env python3
"""Run tests with temporary certificates and HTTPS listeners on loopback."""

import base64
import contextlib
import hashlib
import os
from pathlib import Path
import select
import signal
import socket
import socketserver
import ssl
import subprocess
import sys
import tempfile
import threading


def issue_certificates(directory):
    def openssl(*args):
        result = subprocess.run(
            ["openssl", *args], cwd=directory, stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE, text=True,
        )
        if result.returncode:
            raise RuntimeError(result.stderr)

    config = directory / "cert.cnf"
    config.write_text(
        "[req]\ndistinguished_name=dn\n[dn]\n"
        "[ca]\nbasicConstraints=critical,CA:true\nkeyUsage=critical,keyCertSign\n"
        "[server]\nbasicConstraints=critical,CA:false\nextendedKeyUsage=serverAuth\n"
        "subjectAltName=DNS:localhost\n"
        "[server_ip]\nbasicConstraints=critical,CA:false\nextendedKeyUsage=serverAuth\n"
        "subjectAltName=IP:127.0.0.1\n"
    )
    # Fresh keys and a chain trusted only by this test process.
    key = ["-newkey", "rsa:2048", "-nodes", "-config", config.name]
    openssl("req", "-x509", *key, "-days", "1", "-subj", "/CN=Instar test CA",
            "-extensions", "ca", "-keyout", "ca.key", "-out", "ca.pem")
    openssl("req", "-new", *key, "-subj", "/CN=localhost", "-keyout", "server.key",
            "-out", "server.csr")
    for serial, cert in enumerate(("server", "server_ip"), start=1):
        openssl("x509", "-req", "-in", "server.csr", "-CA", "ca.pem", "-CAkey", "ca.key",
                "-set_serial", str(serial), "-days", "1", "-extfile", config.name,
                "-extensions", cert, "-out", f"{cert}.pem")
    openssl("req", "-x509", *key, "-days", "1", "-subj", "/CN=localhost",
            "-extensions", "server", "-keyout", "untrusted.key", "-out", "untrusted.pem")


class HttpsPeer(socketserver.BaseRequestHandler):
    def handle(self):
        self.request.settimeout(5)
        try:
            context = self.server.tls
            if context is None:
                # Receive the ClientHello and never answer it.
                while self.request.recv(4096):
                    pass
                return
            with context.wrap_socket(self.request, server_side=True) as conn:
                self.respond(conn)
        except (ssl.SSLError, ConnectionError, TimeoutError):
            # Certificate rejections and timeouts are deliberately exercised.
            return

    def respond(self, conn):
        with conn.makefile("rb") as stream:
            request_line = stream.readline().split()
            if len(request_line) != 3:
                return
            _, path, _ = request_line
            headers = {}
            for line in iter(stream.readline, b"\r\n"):
                if not line:
                    return
                name, value = line.split(b":", 1)
                headers[name.lower()] = value.strip()
            payload = stream.read(int(headers.get(b"content-length", b"0")))
            if path == b"/ws":
                self.upgrade(conn, stream, headers)
                return
        body = payload if path == b"/echo" else b'{"ok":true}'
        response = (b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                    b"X-Test-SNI: " + conn.server_name.encode("ascii") + b"\r\n"
                    b"X-Test-TLS: " + conn.version().encode("ascii") + b"\r\n")
        if path in (b"/close", b"/truncated"):
            conn.sendall(response + b"Connection: close\r\n\r\n" + body)
            if path == b"/close":
                conn.unwrap().close()
            return
        conn.sendall(response + b"Transfer-Encoding: chunked\r\n\r\n")
        for chunk in (body[:3], body[3:]):
            if chunk:
                conn.sendall(f"{len(chunk):x}\r\n".encode() + chunk + b"\r\n")
        if path == b"/stall":
            conn.recv(1)
        else:
            conn.sendall(b"0\r\n\r\n")


    @staticmethod
    def upgrade(conn, stream, headers):
        key = headers[b"sec-websocket-key"] + b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
        accept = base64.b64encode(hashlib.sha1(key).digest())
        conn.sendall(
            b"HTTP/1.1 101 Switching Protocols\r\n"
            b"Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: "
            + accept + b"\r\n\r\n\x81\x05ready"
        )
        while True:
            head = stream.read(2)
            if not head:
                return
            assert len(head) == 2 and head[0] in (0x81, 0x82, 0x88) and head[1] & 0x80
            mask = stream.read(4)
            payload = stream.read(head[1] & 0x7F)
            assert len(mask) == 4 and len(payload) == head[1] & 0x7F
            if head[0] == 0x88:
                return
            clear = bytes(value ^ mask[i % 4] for i, value in enumerate(payload))
            conn.sendall(bytes((head[0], len(clear))) + clear)


def verify_signal_drain(command):
    with subprocess.Popen(command, stdout=subprocess.PIPE) as process:
        try:
            assert select.select([process.stdout], [], [], 5)[0], "server readiness timed out"
            port = int(process.stdout.readline())
            with (socket.create_connection(("127.0.0.1", port), timeout=3) as idle,
                  socket.create_connection(("127.0.0.1", port), timeout=3) as live,
                  live.makefile("rb") as stream):
                live.sendall(b"GET /slow HTTP/1.1\r\nHost: localhost\r\n\r\n")
                assert stream.readline() == b"HTTP/1.1 103 Early Hints\r\n"
                assert stream.readline() == b"\r\n"
                process.send_signal(signal.SIGTERM)
                assert idle.recv(1) == b"", "an idle socket remained open during drain"
                try:
                    with socket.create_connection(("127.0.0.1", port), timeout=1) as newcomer:
                        newcomer.sendall(b"GET /new HTTP/1.1\r\nHost: localhost\r\n\r\n")
                        assert newcomer.recv(1) == b"", "the draining server handled a new request"
                except (ConnectionRefusedError, ConnectionResetError):
                    pass
                assert stream.readline() == b"HTTP/1.1 200 OK\r\n"
                headers = {}
                for line in iter(stream.readline, b"\r\n"):
                    assert line, "connection closed before the response head finished"
                    name, value = line.split(b":", 1)
                    headers[name.lower()] = value.strip()
                assert headers[b"connection"] == b"close"
                assert stream.read(int(headers[b"content-length"])) == b"drained /slow"
                assert stream.read() == b""
            assert process.wait(timeout=5) == 0, "server exited unsuccessfully after SIGTERM"
        finally:
            if process.poll() is None:
                process.kill()
    print("PASS SIGTERM stopped accepting and drained the active HTTP request")


@contextlib.contextmanager
def serve(directory, certificate=None):
    tls = None
    if certificate is not None:
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        key = "untrusted.key" if certificate == "untrusted" else "server.key"
        tls.load_cert_chain(directory / f"{certificate}.pem", directory / key)
        if certificate == "server":
            tls.minimum_version = ssl.TLSVersion.TLSv1_3 if ssl.HAS_TLSv1_3 else ssl.TLSVersion.TLSv1_2
        elif certificate == "server_ip":
            tls.maximum_version = ssl.TLSVersion.TLSv1_2

        def remember_sni(conn, name, _context):
            conn.server_name = name or ""

        tls.sni_callback = remember_sni
    with socketserver.ThreadingTCPServer(("127.0.0.1", 0), HttpsPeer) as server:
        server.tls = tls
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            yield str(server.server_address[1])
        finally:
            server.shutdown()
            thread.join()


def main(command):
    with tempfile.TemporaryDirectory(prefix="instar-https-") as temp, contextlib.ExitStack() as stack:
        directory = Path(temp)
        issue_certificates(directory)
        empty_ca_dir = directory / "empty"
        empty_ca_dir.mkdir()
        env = dict(
            os.environ,
            SSL_CERT_FILE=str(directory / "ca.pem"),
            SSL_CERT_DIR=str(empty_ca_dir),
            INSTAR_TEST_HTTPS_PORT=stack.enter_context(serve(directory, "server")),
            INSTAR_TEST_HTTPS_TLS="TLSv1.3" if ssl.HAS_TLSv1_3 else "TLSv1.2",
            INSTAR_TEST_HTTPS_IP_PORT=stack.enter_context(serve(directory, "server_ip")),
            INSTAR_TEST_HTTPS_UNTRUSTED_PORT=stack.enter_context(serve(directory, "untrusted")),
            INSTAR_TEST_HTTPS_STALL_PORT=stack.enter_context(serve(directory)),
        )
        return subprocess.call(command, env=env)


if __name__ == "__main__":
    if sys.argv[1:2] == ["--drain"]:
        verify_signal_drain(sys.argv[2:])
    else:
        sys.exit(main(sys.argv[1:]))
