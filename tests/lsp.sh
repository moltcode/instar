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
    library_text = "pub fn answer() -> Int { 42 }\nfn hidden() -> Int { 7 }\n"
    library.write_text(library_text)
    closed = root / "apps/other/src/main.ins"
    closed.parent.mkdir(parents=True)
    closed_text = 'import tools\nfn main() -> Unit { let _ = "🌟"; print(tools::answer()); }\n'
    closed.write_text(closed_text)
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

    def where(text, index):
        prefix = text[:index]
        return {"line": prefix.count("\n"),
                "character": len(prefix.rsplit("\n", 1)[-1].encode("utf-16-le")) // 2}

    def location(path, text, index, width):
        return {"uri": path.as_uri(), "range": {
            "start": where(text, index), "end": where(text, index + width),
        }}

    def at(method, source, index, **extra):
        return request(f"textDocument/{method}", {
            "textDocument": document, "position": where(source, index), **extra,
        })["result"]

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
        assert caps["referencesProvider"] and "." in caps["completionProvider"]["triggerCharacters"], caps
        assert "(" in caps["signatureHelpProvider"]["triggerCharacters"], caps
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

        completions = at("completion", invalid, invalid.index("subtotl") + 3)
        assert "subtotal" in {item["label"] for item in completions["items"]}, completions

        sample = """import tools
import std::text
import std::web
struct Ticket { title: String, count: Int }
fn Ticket::rename(self, title: String, count: Int) -> Ticket
  Ticket { title, count }
fn grouped<A>(first: A, second: Int, third: Int) -> Int { second + third }
fn demo(ticket: Ticket) -> Unit {
  let subtotal = 1;
  if true { let subtotal = 2; print(subtotal); };
  let _ = "🌟"; print(subtotal);
  print("{subtotal}");
  // subtotal tools::answer
  print("subtotal tools::answer");
  print(tools::answer());
  let _ = web::WebMethod::WebPost;
  print(ticket.title);
  let _ = ticket.rename("a,b", grouped<Int>(2, 3, 4));
  let _ = grouped<Int>(2, (3 + 4), 5);
}
fn main() -> Unit {}
"""
        edit(sample, 2)
        def complete_at(prefix):
            start = sample.index(prefix) + len(prefix)
            return {item["label"] for item in at("completion", sample, start)["items"]}

        assert {"title", "count", "rename"} <= complete_at("print(ticket."), sample
        assert complete_at("print(ticket.ti") == {"title"}
        assert complete_at("print(tools::") == {"answer"}
        assert "text" in complete_at("import std::te")
        assert complete_at("web::WebMethod::WebP") >= {"WebPost", "WebPut", "WebPatch"}

        query = sample.index("tools::answer());") + len("tools::an")
        actual = at("references", sample, query, context={"includeDeclaration": True})
        actual = sorted(actual, key=lambda row: row["uri"])
        expected = [
            location(library, library_text, library_text.index("answer"), 6),
            location(closed, closed_text, closed_text.index("answer"), 6),
            location(file, sample, sample.index("tools::answer());") + len("tools::"), 6),
        ]
        assert actual == sorted(expected, key=lambda row: row["uri"]), actual
        # The open buffer replaces the disk content for the same URI.
        overlay = 'import tools\nfn main() -> Unit { print(0); }\n'
        notice("textDocument/didOpen", {"textDocument": {"uri": closed.as_uri(), "version": 1,
               "text": overlay, "languageId": "instar"}})
        diagnostics()
        diagnostics()
        actual = at("references", sample, query, context={"includeDeclaration": False})
        assert actual == [expected[-1]], actual
        notice("textDocument/didClose", {"textDocument": {"uri": closed.as_uri()}})
        diagnostics()
        diagnostics()
        assert closed.read_text() == closed_text

        use = sample.index('print(subtotal);', sample.index('"🌟"')) + len("print(")
        actual = at("references", sample, use + 2, context={"includeDeclaration": False})
        assert actual == [
            location(file, sample, use, 8),
            location(file, sample, sample.index("{subtotal}") + 1, 8),
        ], actual

        method_call = sample.index('ticket.rename("a,b",') + len('ticket.rename("a,b",')
        sig = at("signatureHelp", sample, method_call)
        assert sig["signatures"] == [{
            "label": "rename(title: String, count: Int) -> Ticket",
            "parameters": [{"label": "title: String"}, {"label": "count: Int"}],
        }] and sig["activeParameter"] == 1, sig
        nested = sample.index("grouped<Int>(2, 3,") + len("grouped<Int>(2, 3,")
        sig = at("signatureHelp", sample, nested)
        assert sig["activeParameter"] == 2 and len(sig["signatures"][0]["parameters"]) == 3, sig
        outer = sample.index("grouped<Int>(2, (3 + 4),") + len("grouped<Int>(2, (3 + 4),")
        sig = at("signatureHelp", sample, outer)
        assert sig["activeParameter"] == 2, sig

        incomplete = sample.replace('print(ticket.title);', 'print(ticket.);').replace(
            'ticket.rename("a,b", grouped<Int>(2, 3, 4));', 'ticket.rename("a,b",')
        assert edit(incomplete, 3)
        assert {"title", "count", "rename"} <= {item["label"] for item in at(
            "completion", incomplete, incomplete.index("ticket.") + len("ticket."))["items"]}
        sig = at("signatureHelp", incomplete, incomplete.index('ticket.rename("a,b",') + len('ticket.rename("a,b",'))
        assert sig["activeParameter"] == 1, sig

        many = 'fn main() -> Unit {\n' + ''.join(f'  let candidate_{i} = 1;\n' for i in range(110)) + '  candidate_\n}\n'
        assert edit(many, 4)
        limited = at("completion", many, many.rindex("candidate_") + len("candidate_"))
        assert len(limited["items"]) == 100 and limited["isIncomplete"], limited

        clean = "import tools\nfn main( )->Unit{let _=tools::answer();}\n"
        assert edit(clean, 5) == []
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
    panic_source = root / "panic.ins"
    panic_source.write_text('fn inner() -> Unit { assert(false); }\ntest named_failure { inner(); }\n')
    failure = subprocess.run(["./instar", "test", panic_source], capture_output=True, timeout=15)
    assert failure.returncode == 1, failure
    assert b"instar: panic: assertion failed at line 1" in failure.stderr, failure
    assert b"named_failure" in failure.stderr and b"frame: inner" in failure.stderr, failure

    panic_source.write_text('import std::time\ntype Message { Ping }\n'
                           'actor broken() receives Message { panic("' + ("x" * 5000) +
                           '") }\nfn main() -> Unit { let _ = spawn_link broken(); time::sleep_ms(100); }\n')
    failure = subprocess.run(["./instar", "run", panic_source], capture_output=True, timeout=15)
    assert failure.returncode == 1, failure
    assert b"[truncated]" in failure.stderr and len(failure.stderr) < 2500, len(failure.stderr)
    assert b"actor: broken" in failure.stderr and b"frame: broken" in failure.stderr, failure

    early_exit = b'{"jsonrpc":"2.0","method":"exit"}'
    early = subprocess.run(["./instar", "lsp"],
                           input=f"Content-Length: {len(early_exit)}\r\n\r\n".encode() + early_exit,
                           capture_output=True, timeout=5)
    assert early.returncode == 1 and not early.stdout, early
print("PASS LSP framing, lifecycle, unsaved diagnostics, UTF-16, fixes, formatting, symbols and panic context")
PY
