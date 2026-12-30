#!/bin/sh
set -eu
. tests/node.sh
node_bin=$(find_node) || { echo 'Full-stack tests require a working Node.js runtime' >&2; exit 1; }
work=$(mktemp -d bin/fullstack.XXXXXXXX)
trap 'rm -rf "$work"' EXIT
trap 'exit 1' INT TERM HUP
mkdir "$work/public"

limit=$(ulimit -n)
if [ "$limit" != unlimited ] && [ "$limit" -lt 2048 ]; then
    ulimit -Sn 2048 2>/dev/null || [ "$limit" -ge 1100 ] || {
        echo 'Full-stack test needs at least 1100 file descriptors per process' >&2
        exit 1
    }
fi
./instar build --target js examples/fullstack_app/apps/client -o "$work/public/app.mjs"
"$node_bin" --check "$work/public/app.mjs"
runtime_bytes=$(awk '/^\/\/ Instar program$/ { exit } { n += length($0) + 1 } END { print n }' "$work/public/app.mjs")
[ "$runtime_bytes" -lt 14336 ] || { echo "Full-stack JS runtime exceeds budget ($runtime_bytes bytes)" >&2; exit 1; }
./instar build --release examples/fullstack_app/apps/server -o "$work/server"
python3 - "$work" "$node_bin" <<'PY'
import asyncio
import base64
from hashlib import sha1
from http.client import HTTPConnection
import json
import os
from pathlib import Path
import re
import shutil
import socket
import struct
import subprocess
import sys
import time

work = Path(sys.argv[1]).resolve()
assets = work / "public"
database = work / "tasks.sqlite3"
address = "127.0.0.1"


def request(port, method, path, status, data=None):
    conn = HTTPConnection(address, port, timeout=10)
    try:
        body = None if data is None else json.dumps(data)
        conn.request(method, path, body, {"Content-Type": "application/json"} if body else {})
        response = conn.getresponse()
        result = response.read()
        assert response.status == status, (method, path, response.status, result)
        return result, response.headers
    finally:
        conn.close()


class Live:
    def __init__(self, port):
        self.socket = socket.create_connection((address, port), timeout=10)
        self.reader = self.socket.makefile("rb")
        key = base64.b64encode(os.urandom(16)).decode()
        host = f"{address}:{port}"
        self.socket.sendall((f"GET /live HTTP/1.1\r\nHost: {host}\r\nOrigin: http://{host}\r\n"
                             "Connection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\n"
                             f"Sec-WebSocket-Key: {key}\r\n\r\n").encode())
        status = self.reader.readline()
        assert status.startswith(b"HTTP/1.1 101 "), status
        headers = {}
        while (line := self.reader.readline()) != b"\r\n":
            assert line
            name, value = line.split(b":", 1)
            headers[name.lower()] = value.strip()
        expected = base64.b64encode(sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest())
        assert headers[b"sec-websocket-accept"] == expected, headers
        self.markup = None

    def send(self, opcode, payload):
        assert len(payload) < 126
        mask = os.urandom(4)
        encoded = bytes(byte ^ mask[index % 4] for index, byte in enumerate(payload))
        self.socket.sendall(bytes([0x80 | opcode, 0x80 | len(payload)]) + mask + encoded)

    def html(self):
        flags, length = self.reader.read(2)
        assert flags == 0x81 and length < 128, (flags, length)
        if length == 126:
            length, = struct.unpack("!H", self.reader.read(2))
        elif length == 127:
            length, = struct.unpack("!Q", self.reader.read(8))
        message = json.loads(self.reader.read(length))
        if self.markup is None:
            assert list(message) == ["html"], message
            self.markup = message["html"].encode()
        else:
            assert list(message) == ["patch"], message
            start, removed, inserted = message["patch"]
            assert 0 <= start <= start + removed <= len(self.markup), message
            self.markup = self.markup[:start] + inserted.encode() + self.markup[start + removed:]
        return self.markup.decode()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        try:
            self.send(8, struct.pack("!H", 1000))
        finally:
            self.reader.close()
            self.socket.close()


async def load(port, count):
    sockets = []
    payload = f"GET /health HTTP/1.1\r\nHost: {address}:{port}\r\n\r\n".encode()

    async def round_trip(reader, writer):
        writer.write(payload)
        await writer.drain()
        headers = await reader.readuntil(b"\r\n\r\n")
        assert headers.startswith(b"HTTP/1.1 200 "), headers
        assert b"\r\ncontent-length: 2\r\n" in headers.lower(), headers
        assert b"\r\nconnection: close" not in headers.lower(), headers
        assert await reader.readexactly(2) == b"ok"

    async def connect():
        pair = await asyncio.open_connection(address, port)
        sockets.append(pair)
        await round_trip(*pair)

    try:
        # Open at a rate the listen backlog can drain. Each socket stays open
        # after its first response, then every socket gets a second request.
        for start in range(0, count, 32):
            await asyncio.gather(*(connect() for _ in range(min(32, count - start))))
        assert len({writer.get_extra_info("sockname") for _, writer in sockets}) == count
        await asyncio.gather(*(round_trip(reader, writer) for reader, writer in sockets))
    finally:
        for _, writer in sockets:
            writer.close()
        await asyncio.gather(*(writer.wait_closed() for _, writer in sockets), return_exceptions=True)


log = work / "server.log"
with log.open("wb") as output:
    server = subprocess.Popen([str(work / "server"), str(database), str(assets), "0"],
                              stdout=output, stderr=subprocess.STDOUT)
    try:
        deadline = time.monotonic() + 10
        while True:
            contents = log.read_text()
            match = re.search(r"^Listening on (\d+)$", contents, re.MULTILINE)
            if match:
                port = int(match[1])
                break
            assert server.poll() is None and time.monotonic() < deadline, contents
            time.sleep(0.02)

        def get(path):
            return request(port, "GET", path, 200)[0]

        assert b"<h1>Task board</h1>" in get("/")
        assert b'src="/assets/app.mjs"' in get("/")
        module, headers = request(port, "GET", "/assets/app.mjs", 200)
        assert module == (assets / "app.mjs").read_bytes()
        assert headers["Content-Type"].startswith("text/javascript"), headers
        assert json.loads(get("/api/tasks")) == []
        request(port, "POST", "/api/tasks", 400, {"title": ""})
        body, _ = request(port, "POST", "/api/tasks", 201, {"title": "<first> & task"})
        task = json.loads(body)
        assert task["title"] == "<first> & task", task
        item = f"/api/tasks/{task['id']}"
        assert json.loads(get(item)) == task
        assert b"&lt;first&gt; &amp; task" in get("/")
        assert b'data-ws="/live"' in get("/board")
        assert b"&lt;first&gt; &amp; task" in get("/board")

        with Live(port) as tab:
            assert "&lt;first&gt; &amp; task" in tab.html()
            updated = {"id": task["id"], "title": "Updated from the API"}
            body, _ = request(port, "PUT", item, 200, {"title": updated["title"]})
            assert json.loads(body) == updated
            assert "Updated from the API" in tab.html()
            tab.send(1, b'{"event":"refresh","payload":null}')
            # An unchanged refresh emits no patch. The following delete still reaches the same tab.
            assert json.loads(get("/api/tasks")) == [updated]
            request(port, "DELETE", item, 204)
            assert "Updated from the API" not in tab.html()
        request(port, "GET", item, 404)
        assert json.loads(get("/api/tasks")) == []

        chrome = os.environ.get("INSTAR_TEST_CHROME") or shutil.which("google-chrome") or shutil.which("chromium")
        if chrome:
            subprocess.run([sys.argv[2], "tests/fullstack_browser.mjs", chrome, str(work / "chrome"),
                            f"http://{address}:{port}"], check=True, timeout=35)
            assert json.loads(get("/api/tasks")) == []

        started = time.monotonic()
        count = 1024
        asyncio.run(asyncio.wait_for(load(port, count), timeout=45))
        elapsed = time.monotonic() - started
    except BaseException:
        print(log.read_text(), file=sys.stderr)
        raise
    finally:
        if server.poll() is None:
            server.terminate()
        try:
            server.wait(timeout=10)
        except subprocess.TimeoutExpired:
            server.kill()
            server.wait()
            raise

contents = log.read_text()
assert server.returncode == 0, (server.returncode, contents)
assert "dirty pool overloaded" not in contents, contents
print(f"PASS full-stack SSR, SQLite CRUD, Live WebSocket and {count:,} concurrent keep-alive connections "
      f"({2 * count:,} HTTP responses in {elapsed:.2f}s, zero dirty pool overloads)")
PY
