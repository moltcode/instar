#!/usr/bin/env python3
"""Run tests with temporary certificates and HTTPS listeners on loopback."""

import contextlib
import os
from pathlib import Path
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
    sys.exit(main(sys.argv[1:]))
