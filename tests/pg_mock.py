#!/usr/bin/env python3
"""Exercise the Instar client against an independent PostgreSQL 3.0 wire peer."""

import base64
import contextlib
import hashlib
import hmac
import os
from pathlib import Path
import socketserver
import ssl
import struct
import subprocess
import sys
import tempfile
import threading

from https_fixture import issue_certificates


def u32(value):
    return struct.pack("!I", value)


def u16(value):
    return struct.pack("!H", value)


def frame(kind, data=b""):
    return kind + u32(len(data) + 4) + data


def recv_exact(sock, count):
    data = bytearray()
    while len(data) < count:
        part = sock.recv(count - len(data))
        if not part:
            raise EOFError
        data.extend(part)
    return bytes(data)


def packet(sock):
    size = struct.unpack("!I", recv_exact(sock, 4))[0]
    assert 4 <= size <= 4 * 1024 * 1024
    return recv_exact(sock, size - 4)


def recv_frame(sock):
    return recv_exact(sock, 1), packet(sock)


def scram_attributes(data):
    return dict(part.split(b"=", 1) for part in data.split(b","))


def mac(key, message):
    return hmac.digest(key, message, "sha256")


def authenticate(conn, user):
    password = b"p+a:ss@word"
    if user == b"clear":
        conn.sendall(frame(b"R", u32(3)))
        assert recv_frame(conn) == (b"p", password + b"\0")
    else:
        conn.sendall(frame(b"R", u32(10) + b"SCRAM-SHA-256\0\0"))
        kind, initial = recv_frame(conn)
        mechanism, initial = initial.split(b"\0", 1)
        assert kind == b"p" and mechanism == b"SCRAM-SHA-256"
        assert initial[:4] == u32(len(initial) - 4) and initial[4:7] == b"n,,"
        bare = initial[7:]
        nonce = scram_attributes(bare)[b"r"]
        assert len(nonce) >= 20
        combined = nonce + b"fixture-nonce"
        salt = b"fixture-salt"
        challenge = b"r=" + combined + b",s=" + base64.b64encode(salt) + b",i=4096"
        conn.sendall(frame(b"R", u32(11) + challenge))
        kind, final = recv_frame(conn)
        assert kind == b"p"
        without_proof, proof = final.split(b",p=", 1)
        assert without_proof == b"c=biws,r=" + combined
        transcript = b",".join((bare, challenge, without_proof))
        salted = hashlib.pbkdf2_hmac("sha256", password, salt, 4096)
        key = mac(salted, b"Client Key")
        signature = mac(hashlib.sha256(key).digest(), transcript)
        assert hmac.compare_digest(base64.b64decode(proof), bytes(a ^ b for a, b in zip(key, signature)))
        server_signature = mac(mac(salted, b"Server Key"), transcript)
        if user == b"bad":
            server_signature = bytes(32)
        conn.sendall(frame(b"R", u32(12) + b"v=" + base64.b64encode(server_signature)))
        if user == b"bad":
            assert conn.recv(1) == b""
            return False
    conn.sendall(
        frame(b"R", u32(0))
        + frame(b"S", b"client_encoding\0UTF8\0")
        + frame(b"K", u32(271) + u32(8129))
        + frame(b"Z", b"I")
    )
    return True


def read_codes(data, offset, width):
    count = struct.unpack_from("!H", data, offset)[0]
    offset += 2
    codes = struct.unpack_from("!" + ("H" if width == 2 else "I") * count, data, offset)
    return codes, offset + width * count


def parse_statement(data):
    name, query, remaining = data.split(b"\0", 2)
    oids, end = read_codes(remaining, 0, 4)
    assert end == len(remaining)
    return name, query, oids


def parse_bind(conn, data):
    portal, name, data = data.split(b"\0", 2)
    assert portal == b""
    formats, offset = read_codes(data, 0, 2)
    count = struct.unpack_from("!H", data, offset)[0]
    offset += 2
    params = []
    for _ in range(count):
        size = struct.unpack_from("!i", data, offset)[0]
        offset += 4
        assert size >= -1
        if size == -1:
            params.append(None)
        else:
            assert offset + size <= len(data)
            params.append(data[offset:offset + size])
            offset += size
    results, end = read_codes(data, offset, 2)
    assert end == len(data)
    assert recv_frame(conn) == (b"D", b"P\0")
    assert recv_frame(conn) == (b"E", bytes(5))
    assert recv_frame(conn) == (b"S", b"")
    return name, params, formats, results


def row_description(columns):
    fields = [col[0] + b"\0" + struct.pack("!IHIhih", 0, 0, col[1], col[2], -1, col[3] if len(col) == 4 else 0)
              for col in columns]
    return frame(b"T", u16(len(fields)) + b"".join(fields))


def data_row(values):
    return frame(b"D", u16(len(values)) + b"".join(
        u32(0xFFFFFFFF) if value is None else u32(len(value)) + value for value in values
    ))


def rows(columns, values):
    return row_description(columns) + b"".join(data_row(row) for row in values)


class Session:
    def __init__(self, overlapping):
        self.overlapping = overlapping
        self.state = b"I"
        self.tx_rows = []
        self.savepoint = None
        self.migrations = {}
        self.channel = None
        self.prepared = {}
        self.clean_stage = None
        self.marker = False

    def query(self, sql, params, input_formats=(), output_formats=()):
        if sql == b"SELECT $1::bytea AS data, $2::text AS label":
            assert input_formats == (1, 0)
            assert output_formats == (1, 0)
            return rows([(b"data", 17, -1, 1), (b"label", 25, -1)], [params]), b"SELECT 1"
        if sql == b"SELECT $1::bytea AS data":
            assert params == [b"\x00\xff\\"] and input_formats == (1,) and not output_formats
            return rows([(b"data", 17, -1)], [[b"\\x00ff5c"], [b"\\000\\377\\\\"], [None]]), b"SELECT 3"
        if sql == b"SELECT 101":
            assert self.clean_stage is None
            self.clean_stage = "read"
            return b"", b"SELECT 1"
        if sql == b"UPDATE clean_items SET n = 102":
            assert self.clean_stage == "read"
            self.clean_stage = "write"
            return b"", b"UPDATE 1"
        if sql == b"SET application_name = 'pool-test'":
            assert self.clean_stage == "write" and not self.marker
            self.clean_stage = "dirty"
            self.marker = True
            return b"", b"SET"
        if sql == b"SELECT 103":
            assert self.clean_stage == "reset" and not self.marker
            self.clean_stage = "verified"
            return b"", b"SELECT 1"
        if sql == b"SELECT bad_idle":
            assert self.clean_stage == "verified"
            self.clean_stage = "failed"
            return frame(b"E", b"SERROR\0C42703\0Mmissing\0\0"), None
        if sql == b"SELECT 104":
            assert self.clean_stage == "reset failure"
            self.clean_stage = "verified after failure"
            return b"", b"SELECT 1"
        if sql == b"BEGIN":
            assert self.state == b"I"
            self.state = b"T"
            self.savepoint = list(self.tx_rows), dict(self.migrations)
            return b"", b"BEGIN"
        if sql == b"COMMIT":
            assert self.state == b"T"
            self.state = b"I"
            return b"", b"COMMIT"
        if sql == b"ROLLBACK":
            assert self.state in (b"T", b"E")
            self.tx_rows, self.migrations = self.savepoint
            self.state = b"I"
            return b"", b"ROLLBACK"
        if sql == b"SELECT nonexistent_column":
            assert self.state == b"T"
            self.state = b"E"
            return frame(b"E", b"SERROR\0C42703\0Mcolumn does not exist\0\0"), None
        if sql == b"INSERT INTO tx_rows VALUES ($1)":
            assert self.state == b"T"
            self.tx_rows.append(int(params[0]))
            return b"", b"INSERT 0 1"
        if sql == b"SELECT sum(n)::bigint AS total FROM tx_rows":
            total = str(sum(self.tx_rows)).encode()
            return rows([(b"total", 20, 8)], [[total]]), b"SELECT 1"
        if sql == b"SELECT $1::bigint AS n, $2::text AS label, $3::boolean AS ok":
            assert len(params) == 3 and params[2] == b"true"
            if params[1] == b"parallel":
                self.overlapping.wait(5)
            cols = [(b"n", 20, 8), (b"label", 25, -1), (b"ok", 16, 1)]
            return rows(cols, [[params[0], params[1], b"t"]]), b"SELECT 1"
        if sql == b'LISTEN "events""quoted"':
            self.channel = b'events"quoted'
            return b"", b"LISTEN"
        if sql == b"SELECT pg_notify($1, $2)":
            assert params == [self.channel, b"payload"]
            return frame(b"A", u32(271) + b"\0".join(params) + b"\0"), b"SELECT 1"
        if sql == b"SELECT name FROM _instar_migrations WHERE version = $1":
            version = int(params[0])
            matches = [[self.migrations[version]]] if version in self.migrations else []
            return rows([(b"name", 25, -1)], matches), b"SELECT " + str(len(matches)).encode()
        if sql == b"INSERT INTO _instar_migrations (version, name) VALUES ($1, $2)":
            assert self.state == b"T"
            version = int(params[0])
            assert version == len(self.migrations) + 1
            self.migrations[version] = params[1]
            return b"", b"INSERT 0 1"
        if sql.startswith(b"CREATE "):
            return b"", b"CREATE TABLE"
        if sql == b"SET TRANSACTION ISOLATION LEVEL READ COMMITTED":
            assert self.state == b"T"
            return b"", b"SET"
        if sql == b"SELECT pg_advisory_xact_lock(7593412130455901228)":
            assert self.state == b"T"
            return b"", b"SELECT 1"
        if sql == b"DROP TABLE pg_items, _instar_migrations":
            assert self.migrations == {1: b"create", 2: b"seed"}
            return b"", b"DROP TABLE"
        if sql == b"DISCARD ALL":
            assert self.state == b"I"
            if self.clean_stage is not None:
                assert self.clean_stage in ("dirty", "failed")
                self.clean_stage = "reset" if self.clean_stage == "dirty" else "reset failure"
            self.marker = False
            self.prepared.clear()
            return b"", b"DISCARD ALL"
        if sql == b"SELECT 1":
            return rows([(b"?column?", 23, 4)], [[b"1"]]), b"SELECT 1"
        raise AssertionError(f"unexpected SQL {sql!r} with parameters {params!r}")

    def run(self, conn):
        while True:
            try:
                kind, body = recv_frame(conn)
            except (EOFError, ConnectionResetError):
                return
            if kind == b"X":
                assert body == b""
                return
            if kind == b"Q":
                assert self.state == b"T"
                scripts = {
                    b"CREATE TABLE pg_items (n BIGINT NOT NULL);\0": [b"CREATE TABLE"],
                    b"INSERT INTO pg_items VALUES (7); INSERT INTO pg_items VALUES (8);\0": [b"INSERT 0 1", b"INSERT 0 1"],
                }
                output = b"".join(frame(b"C", tag + b"\0") for tag in scripts[body])
            elif kind == b"C":
                assert body.startswith(b"S") and body.endswith(b"\0")
                del self.prepared[body[1:-1]]
                assert recv_frame(conn) == (b"S", b"")
                output = frame(b"3")
            else:
                parsed = b""
                if kind == b"P":
                    name, sql, oids = parse_statement(body)
                    parsed = frame(b"1")
                    if name:
                        assert name not in self.prepared and oids == ()
                        self.prepared[name] = sql
                        assert recv_frame(conn) == (b"D", b"S" + name + b"\0")
                        assert recv_frame(conn) == (b"S", b"")
                        assert sql == b"SELECT $1::bytea AS data, $2::text AS label"
                        parameters = frame(b"t", u16(2) + u32(17) + u32(25))
                        cols = row_description([(b"data", 17, -1), (b"label", 25, -1)])
                        conn.sendall(parsed + parameters + cols + frame(b"Z", self.state))
                        continue
                    assert oids == ((17,) if sql == b"SELECT $1::bytea AS data" else ())
                    kind, body = recv_frame(conn)
                assert kind == b"B"
                bound, params, input_formats, output_formats = parse_bind(conn, body)
                if bound:
                    assert not parsed
                    sql = self.prepared[bound]
                else:
                    assert parsed
                output, command = self.query(sql, params, input_formats, output_formats)
                output = parsed + frame(b"2") + output
                if command is not None:
                    output += frame(b"C", command + b"\0")
            conn.sendall(output + frame(b"Z", self.state))


class Peer(socketserver.BaseRequestHandler):
    def handle(self):
        conn = self.request
        conn.settimeout(10)
        try:
            startup = packet(conn)
            if startup == u32(80877103):
                if self.server.tls is None:
                    conn.sendall(b"N")
                else:
                    conn.sendall(b"S")
                    try:
                        conn = self.server.tls.wrap_socket(conn, server_side=True)
                    except ssl.SSLError:
                        # The client tests reject a valid certificate for a different host.
                        return
                try:
                    startup = packet(conn)
                except EOFError:
                    return  # sslmode=require rejected a plaintext server
            assert startup[:4] == u32(196608)
            entries = startup[4:-1].split(b"\0")[:-1]
            settings = dict(zip(entries[::2], entries[1::2]))
            assert settings[b"database"] == b"instar" and settings[b"client_encoding"] == b"UTF8"
            if authenticate(conn, settings[b"user"]):
                Session(self.server.overlapping).run(conn)
        finally:
            if conn is not self.request:
                conn.close()


class Server(socketserver.ThreadingTCPServer):
    def handle_error(self, request, client):
        self.error = True
        super().handle_error(request, client)


@contextlib.contextmanager
def serve(tls=None):
    with Server(("127.0.0.1", 0), Peer) as server:
        server.tls = tls
        server.overlapping = threading.Barrier(2)
        server.error = False
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            yield server
        finally:
            server.shutdown()
            thread.join()


def main(command):
    with tempfile.TemporaryDirectory(prefix="instar-pg-") as folder:
        directory = Path(folder)
        issue_certificates(directory)
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.minimum_version = tls.maximum_version = ssl.TLSVersion.TLSv1_2
        tls.load_cert_chain(directory / "server.pem", directory / "server.key")
        with serve() as plain, serve(tls) as encrypted:
            plain_port = plain.server_address[1]
            tls_port = encrypted.server_address[1]
            clear_credentials = "p+a%3Ass%40word"
            # U+00AD disappears under SASLprep, so the server uses the same
            # verifier for the spelling with and without this character.
            credentials = clear_credentials + "%C2%AD"
            env = dict(
                os.environ,
                SSL_CERT_FILE=str(directory / "ca.pem"),
                INSTAR_TEST_PG_URL=f"postgres://scram:{credentials}@127.0.0.1:{plain_port}/instar?sslmode=prefer",
                INSTAR_TEST_PG_CLEAR=f"postgres://clear:{clear_credentials}@127.0.0.1:{plain_port}/instar?sslmode=disable",
                INSTAR_TEST_PG_TLS=f"postgresql://scram:{credentials}@localhost:{tls_port}/instar?sslmode=require",
                INSTAR_TEST_PG_BAD_HOST=f"postgres://scram:{credentials}@127.0.0.1:{tls_port}/instar?sslmode=require",
                INSTAR_TEST_PG_BAD_SIG=f"postgres://bad:{credentials}@127.0.0.1:{plain_port}/instar?sslmode=disable",
                INSTAR_TEST_PG_REQUIRE_FAILURE=f"postgres://scram:{credentials}@127.0.0.1:{plain_port}/instar?sslmode=require",
            )
            code = subprocess.run(command, env=env, timeout=180).returncode
        return code or int(plain.error or encrypted.error)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
