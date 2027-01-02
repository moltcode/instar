#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
python3 - <<'PY'
import json
from pathlib import Path
import subprocess
import tempfile


def run(*args, status=0):
    result = subprocess.run(["./instar", *map(str, args)], capture_output=True)
    assert result.returncode == status, result
    return result


def diagnostics(result):
    return [json.loads(line) for line in result.stderr.splitlines()]


with tempfile.TemporaryDirectory() as temporary:
    root = Path(temporary)
    first = root / "a.ins"
    first.write_text('fn increment(n: Int) -> Int { n + 1 }\n'
                     'fn first() -> Int { incremnt(2) }\n')
    second = root / "b.ins"
    second.write_text('// byte offset: é\n'
                      'fn second() -> String { text::trim(" hi ") }\n')
    before = [p.read_bytes() for p in (first, second)]
    errors = diagnostics(run("check", root, "--json", status=1))
    assert [row["candidates"] for row in errors] == [["increment"], ["std::text"]], errors
    for row in errors:
        expected = {"severity", "col", "end_line", "end_col", "expected_type",
                    "found_type", "candidates", "fix_its"}
        assert expected <= row.keys() and row["severity"] == "error", row
        assert row["fix_its"][0]["safe"] is True, row

    plan = json.loads(run("check", root, "--fix", "--dry-run", "--json").stdout)
    assert plan["status"] == "verified" and len(plan["fix_its"]) == 2, plan
    assert before == [p.read_bytes() for p in (first, second)]
    fixed = json.loads(run("check", "--json", "--fix", root).stdout)
    assert fixed["status"] == "applied" and fixed["fix_its"] == plan["fix_its"]
    assert "increment(2)" in first.read_text()
    assert second.read_text().startswith("import std::text\n")
    assert json.loads(run("check", "--fix", "--json", root).stdout)["status"] == "clean"

    first.write_text('fn increment(n: Int) -> Int { n + 1 }\n'
                     'fn first() -> Int { incremnt(2) }\n')
    second.write_text("fn second() -> Int { false }\n")
    before = [p.read_bytes() for p in (first, second)]
    failed = run("check", "--fix", "--json", root, status=1)
    assert json.loads(failed.stdout)["status"] == "validation_failed", failed
    mismatch = next(row for row in diagnostics(failed) if row["code"] == "L100")
    assert (mismatch["expected_type"], mismatch["found_type"]) == ("Int", "Bool"), mismatch
    assert before == [p.read_bytes() for p in (first, second)]

    first.write_text("fn total() -> Int { 1 }\n"
                     "fn totals() -> Int { 2 }\n"
                     "fn first() -> Int { totalx() }\n")
    ambiguous, = diagnostics(run("check", "--json", first, status=1))
    assert set(ambiguous["candidates"][:2]) == {"total", "totals"}, ambiguous
    assert ambiguous["fix_its"] == [], ambiguous
    assert json.loads(run("check", "--fix", "--json", first, status=1).stdout)["status"] == "no_safe_edits"

    first.write_text("fn once() -> Unit { let spare = 1; let used = 2; print(used); }\n")
    assert not run("check", first).stderr
    warning, = diagnostics(run("check", "--json", first))
    assert warning["code"] == "L110" and warning["severity"] == "warning", warning
    assert first.read_bytes()[warning["start"]:warning["end"]] == b"spare"
    assert json.loads(run("check", "--fix", "--json", first).stdout)["status"] == "applied"
    assert "let _ = 1" in first.read_text()

    first.write_text("struct Counter { count: Int }\n"
                     "extern fn tick() -> Int;\n"
                     "fn Counter::get(self) -> Int { tick() + self.count }\n"
                     "fn read(c: Counter) -> Int { c.get() }\n"
                     "fn entry(c: Counter) -> Int { read(c) }\n")
    second.unlink()

    def query(kind, symbol=None):
        args = ["query", kind, "--input", root, "--json"]
        if symbol is not None:
            args.append(symbol)
        return json.loads(run(*args).stdout)

    assert {row["name"] for row in query("outline")} == {
        "Counter", "Counter.count", "tick", "Counter::get", "read", "entry"
    }
    definition, = query("defs", "Counter::get")
    assert Path(definition["file"]) == first
    assert first.read_bytes()[definition["start_byte"]:definition["end_byte"]] == b"get"
    assert query("types", "read")[0]["type"] == "fn<Counter,Int>"
    assert query("refs", "Counter.count")[0]["owner"] == "Counter::get"
    assert {row["owner"] for row in query("refs", "Counter")} == {"read", "entry"}
    assert {row["owner"] for row in query("callers", "tick")} == {"Counter::get"}
    assert {row["name"] for row in query("callees", "entry")} == {"read"}
    assert {row["owner"] for row in query("impact", "tick")} == {"Counter::get", "read", "entry"}
    assert any(row["name"] == "native call" for row in query("effects", "entry"))
    assert query("outline") == query("outline")

    args = ("query", "context", first, "--symbol", "entry", "--dense")
    dense = run(*args).stdout.decode()
    assert dense.splitlines() == [
        "fn entry(c: Counter) -> Int { read(c) }",
        "! native call",
        "struct Counter{count:Int}",
        "fn read(c:Counter)->Int ! native call",
    ], dense
    assert run(*args).stdout.decode() == dense
    run("query", "context", first, "--symbol", "missing", "--dense", status=2)

    second.write_text('import std::text\n// UTF-8 before span: é\n'
                      'fn trim_name(value: String) -> String\n'
                      '  text::trim(value)\n'
                      'fn spare() -> Int { 0 }\n')
    dense = run("query", "context", second, "--symbol", "trim_name", "--dense").stdout.decode()
    assert dense.startswith("fn trim_name(value: String) -> String\n  text::trim(value)\n"), dense
    assert "fn text::trim(" in dense and "spare" not in dense, dense

    first.write_text(first.read_text().replace("fn entry", "fn start"))
    assert query("defs", "entry") == [] and query("defs", "start")
    run(*args, status=2)

    source = root / "package" / "src"
    source.mkdir(parents=True)
    main = source / "main.ins"
    main.write_text("fn answer() = twice(21)\n")
    (source / "helpers.ins").write_text("fn twice(n: Int) = n * 2\n")
    dense = run("query", "context", main, "--symbol", "answer", "--dense").stdout.decode()
    assert dense.splitlines() == ["fn answer() = twice(21)", "fn twice(n:Int)->Int"], dense

    main.write_text("struct Point { x: Int }\n"
                    "impl Point { pub fn value(self) -> Int { self.x } }\n"
                    "fn read(point: Point) = point.value()\n")
    dense = run("query", "context", main, "--symbol", "read", "--dense").stdout.decode()
    assert "fn Point::value(self:Point)->Int" in dense, dense
    dense = run("query", "context", main, "--symbol", "Point::value", "--dense").stdout.decode()
    assert dense.splitlines() == ["pub fn value(self) -> Int { self.x }", "struct Point{x:Int}"], dense

print("PASS structured diagnostics, verified batch fixes and compiler semantic queries")
PY
