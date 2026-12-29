#!/bin/sh
set -eu

python3 - <<'PY'
import json
from pathlib import Path
import signal
import subprocess
import tempfile

signal.alarm(60)
with tempfile.TemporaryDirectory(prefix="instar lsp # ") as temp:
    root = Path(temp).resolve()
    app = root / "apps/editor/src"
    app.mkdir(parents=True)
    dep = root / "packages/tools/src"
    dep.mkdir(parents=True)
    library = dep / "answer.ins"
    library.write_text("pub fn answer() -> Int { 42 }\n")
    new_file = app / "scratch.ins"
    file = app / "main.ins"
    file.write_text("fn main() -> Unit {}\n")
    uri = file.as_uri()
    document = {"uri": uri}
    server = subprocess.Popen(["./instar", "lsp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE)

    def send(message):
        if isinstance(message, dict):
            message = json.dumps({"jsonrpc": "2.0", **message}).encode()
        server.stdin.write(f"Content-Length: {len(message)}\r\n".encode()
                           + b"Content-Type: application/vscode-jsonrpc; charset=utf-8\r\n\r\n"
                           + message)
        server.stdin.flush()

    def receive():
        headers = {}
        while (line := server.stdout.readline()) != b"\r\n":
            assert line, server.poll()
            key, value = line.lower().split(b":", 1)
            headers[key] = value.strip()
        return json.loads(server.stdout.read(int(headers[b"content-length"])))

    def request(method, params=None, identifier="request-🌟"):
        send({"id": identifier, "method": method, "params": params})
        reply = receive()
        assert reply["id"] == identifier, reply
        assert reply["jsonrpc"] == "2.0", reply
        return reply

    def notice(method, params=None):
        send({"method": method, "params": params})

    def diagnostics():
        message = receive()
        assert message["method"] == "textDocument/publishDiagnostics", message
        return message["params"]

    def edit(text, version):
        notice("textDocument/didChange", {"textDocument": {**document, "version": version},
                                          "contentChanges": [{"text": text}]})
        data = diagnostics()
        assert data["uri"] == uri and data["version"] == version, data
        return data["diagnostics"]

    try:
        send(b"{")
        assert receive()["error"]["code"] == -32700
        assert request("textDocument/hover")["error"]["code"] == -32002
        caps = request("initialize", {"rootUri": root.as_uri()}, 1)["result"]["capabilities"]
        assert caps["positionEncoding"] == "utf-16" and caps["textDocumentSync"]["change"] == 1, caps
        notice("initialized", {})
        invalid = '''import tools
fn helper() -> Int { tools::answer() }
fn main() -> Unit {
  let subtotal = 3;
  let _ = "🌟"; print(subtotl);
  print(text::trim("x"));
}
'''
        notice("textDocument/didOpen", {"textDocument": {
            **document, "text": invalid, "version": 1, "languageId": "instar",
        }})
        data = diagnostics()
        rows = data["diagnostics"]
        assert data["uri"] == uri and data["version"] == 1 and len(rows) == 2, data
        typo = next(row for row in rows if "subtotl" in row["message"])
        prefix = invalid.splitlines()[4].split("subtotl", 1)[0]
        start = len(prefix.encode("utf-16-le")) // 2
        span = {"start": {"line": 4, "character": start}, "end": {"line": 4, "character": start + 7}}
        assert typo["range"] == span, typo
        fixes = request("textDocument/codeAction", {
            "textDocument": document, "range": span, "context": {"diagnostics": [typo]},
        })["result"]
        assert len(fixes) == 1 and fixes[0]["kind"] == "quickfix", fixes
        assert fixes[0]["edit"]["changes"][uri] == [{"range": span, "newText": "subtotal"}], fixes
        insertion = request("textDocument/codeAction", {
            "textDocument": document,
            "range": {"start": {"line": 5, "character": 0}, "end": {"line": 5, "character": 24}},
            "context": {"diagnostics": rows},
        })["result"]
        assert insertion[0]["edit"]["changes"][uri][0]["newText"] == "import std::text\n", insertion

        query = {"textDocument": document, "position": {"line": 1, "character": 33}}
        definition = request("textDocument/definition", query)["result"]
        assert definition == {"uri": library.as_uri(), "range": {
            "start": {"line": 0, "character": 7}, "end": {"line": 0, "character": 13},
        }}, definition
        hover = request("textDocument/hover", query)["result"]
        assert "pub fn answer() -> Int" in hover["contents"]["value"], hover

        clean = "import tools\nfn main( )->Unit{let _=tools::answer();}\n"
        assert edit(clean, 2) == []
        formatted, = request("textDocument/formatting", {
            "textDocument": document, "options": {"tabSize": 2, "insertSpaces": True},
        })["result"]
        cli = subprocess.check_output(["./instar", "fmt", "--stdin"], input=clean.encode()).decode()
        assert formatted["newText"] == cli and formatted["range"]["end"] == {"line": 2, "character": 0}
        assert file.read_text() == "fn main() -> Unit {}\n"

        scratch = new_file.as_uri()
        notice("textDocument/didOpen", {"textDocument": {"uri": scratch, "version": 1,
               "text": "fn temporary() -> Int { false }\n", "languageId": "instar"}})
        batch = {item["uri"]: item for item in (diagnostics(), diagnostics())}
        assert len(batch[scratch]["diagnostics"]) == 1, batch
        assert batch[uri]["diagnostics"] == [], batch
        assert not new_file.exists()
        notice("textDocument/didClose", {"textDocument": {"uri": scratch}})
        assert diagnostics()["diagnostics"] == []
        assert diagnostics()["uri"] == uri
        notice("textDocument/didClose", {"textDocument": document})
        assert diagnostics()["diagnostics"] == []

        assert request("unknown")["error"]["code"] == -32601
        assert request("shutdown")["result"] is None
        assert request("textDocument/hover")["error"]["code"] == -32600
        notice("exit")
        assert server.wait(timeout=5) == 0
    finally:
        if server.poll() is None:
            server.kill()
            server.wait()
    early_exit = b'{"jsonrpc":"2.0","method":"exit"}'
    early = subprocess.run(["./instar", "lsp"],
                           input=f"Content-Length: {len(early_exit)}\r\n\r\n".encode() + early_exit,
                           capture_output=True, timeout=5)
    assert early.returncode == 1 and not early.stdout, early
print("PASS LSP framing, lifecycle, unsaved diagnostics, UTF-16, fixes, formatting and symbols")
PY
