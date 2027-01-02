#!/bin/sh
set -eu

python3 - <<'PY'
import json
from pathlib import Path
import subprocess
import tempfile

COMPILER = "./instar"
KEYS = {"file", "line", "column", "start", "end", "code", "message"}


def run(*args):
    return subprocess.run([COMPILER, *map(str, args)], capture_output=True)


def diagnostics(*files):
    result = run("check", "--json", *files)
    assert result.returncode == 1 and result.stdout == b"", result
    rows = [json.loads(line) for line in result.stderr.splitlines()]
    for row in rows:
        assert KEYS <= row.keys(), row
        source = Path(row["file"]).read_bytes()
        assert 0 <= row["start"] <= row["end"] <= len(source), row
        assert row["line"] == source[:row["start"]].count(b"\n") + 1, row
    return rows


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    (root / "a.ins").write_text("// First file has a multibyte character: é\n", encoding="utf-8")
    source = root / "b.ins"
    source.write_text(
        '''struct Counter { quantity: Int }
fn increment(x: Int) -> Int { x + 1 }
fn Counter::advance(self) -> Int { self.quantity + 1 }
type Event { Quit }
actor worker() receives Event { stop; }
fn main()
  let subtotal = 3
  subtotal = 4
  print("é {" abc".len()}")
  print(subtotl)
  print(incremnt(1))
  let c = Counter { quantty: 1 }
  let good = Counter { quantity: 2 }
  print(good.advnce())
  print(good.quantty)
  print(text::trim(" ok "))
''', encoding="utf-8"
    )
    before = source.read_bytes()
    rows = diagnostics(root)
    expected = {
        (b";", b""),
        (b"let", b"var"),
        (b'" abc"', rb'\" abc\"'),
        (b"subtotl", b"subtotal"),
        (b"incremnt", b"increment"),
        (b"advnce", b"advance"),
        (b"quantty", b"quantity"),
        (b"", b"import std::text\n"),
    }
    edits = []
    actual = set()
    for row in rows:
        assert Path(row["file"]) == source, row
        assert row["hint"], row
        edit = row["fix"]
        assert edit.keys() == {"start", "end", "replacement", "description"}, edit
        assert edit["description"] and 0 <= edit["start"] <= edit["end"] <= len(before), edit
        start, end = edit["start"], edit["end"]
        replacement = edit["replacement"].encode()
        before[:start].decode()
        before[:end].decode()
        actual.add((before[start:end], replacement))
        edits.append((start, end, replacement))
    assert len(rows) == 9 and actual == expected, rows
    assert edits.count((0, 0, b"import std::text\n")) == 1, rows

    for command in ("emit", "build"):
        target = root / "should-not-exist"
        args = ["-o", target] if command == "build" else []
        result = run(command, "--json", root, *args)
        assert result.returncode == 1 and not result.stdout and not target.exists(), result

    fixed = before
    previous = len(before)
    for start, end, replacement in sorted(edits, reverse=True):
        assert end <= previous, edits
        fixed = fixed[:start] + replacement + fixed[end:]
        previous = start
    source.write_bytes(fixed)
    for flags in ((), ("--json",)):
        result = run("check", *flags, root)
        assert result.returncode == 0, result
        if flags:
            warning, = map(json.loads, result.stderr.splitlines())
            assert warning["severity"] == "warning" and warning["message"] == "unused binding c"
        else:
            assert not result.stderr, result

    poisoned = root / "poisoned.ins"
    poisoned.write_text(
        """struct Bad { item: Missing }
fn malformed(x Int) -> Unit {}
fn first() -> Int {
  let value: Int = false;
  print(value + 1);
  let other: Int = "independent";
  print(other.len());
  value
}
fn equal<T>(x: T) -> Bool { x == x }
fn check1() -> Bool { equal(first) }
fn check2() -> Bool { equal(first) }
fn check3() -> Unit { let b = Bad { item: 1 }; print(b); }
""", encoding="utf-8"
    )
    rows = diagnostics(poisoned)
    assert sorted(row["line"] for row in rows) == [1, 2, 4, 6, 11, 12], rows
    assert sum(row["code"] == "L100" for row in rows) == 2, rows

    literals = root / "literals.ins"
    literals.write_bytes(
        b'fn main() -> Unit {\n'
        b'  print(9223372036854775808);\n'
        b'  print("{1}\\ud800");\n'
        b'  let n: Int = false;\n'
        b'}\n'
    )
    rows = diagnostics(literals)
    assert [(row["line"], row["code"]) for row in rows] == [(2, "L002"), (3, "L002"), (4, "L100")], rows

    unclosed = root / "unclosed.ins"
    unclosed.write_text("fn main() -> Unit {\n", encoding="utf-8")
    rows = diagnostics(unclosed, literals)
    assert [Path(row["file"]) for row in rows] == [unclosed, literals, literals, literals], rows

    inferred = root / "inferred.ins"
    inferred.write_text(
        "fn identity(x)\n  x\n"
        "fn main\n  print(identity(1))\n  print(identity(false))\n",
        encoding="utf-8",
    )
    mismatch, = diagnostics(inferred)
    assert mismatch["code"] == "L100" and mismatch["line"] == 5, mismatch
    inferred.write_text("fn unknown(x)\n  x\n", encoding="utf-8")
    unresolved, = diagnostics(inferred)
    assert unresolved["code"] == "L105" and "unknown" in unresolved["message"], unresolved
    inferred.write_text("pub fn exposed(x)\n  x\n", encoding="utf-8")
    rejected, = diagnostics(inferred)
    assert rejected["code"] == "L003", rejected

    capped = root / "capped.ins"
    capped.write_text("fn main() -> Unit {\n" + "  invalid();\n" * 40 + "}\n", encoding="utf-8")
    rows = diagnostics(capped)
    assert len(rows) == 32 and rows[-1]["line"] == 33, rows
    rows = diagnostics(poisoned, capped)
    assert len(rows) == 32 and Path(rows[-1]["file"]) == capped, rows

print("PASS multi-error JSON diagnostics and fix-its")
PY

python3 - <<'PY'
import json
from pathlib import Path
import subprocess
import tempfile

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    source = root / "invalid.ins"
    source.write_text("fn main() -> Unit {\n" + "  invalid();\n" * 40 + "}\n")
    for command, options in (
        ("check", ["--json"]),
        ("build", ["--json", "-o", str(root / "native")]),
        ("build", ["--json", "--target", "js", "-o", str(root / "out.mjs")]),
    ):
        for limit, count in ((1, 1), (3, 3), (0, 40)):
            run = subprocess.run(
                ["./instar", command, *options, str(source), "--max-errors", str(limit)],
                capture_output=True,
            )
            assert run.returncode == 1 and not run.stdout, run
            rows = [json.loads(line) for line in run.stderr.splitlines()]
            assert [row["line"] for row in rows] == list(range(2, count + 2)), rows
    assert list(root.iterdir()) == [source]
    plain = subprocess.run(["./instar", "check", "--max-errors", "2", source], capture_output=True)
    assert plain.returncode == 1 and len(plain.stderr.splitlines()) == 2, plain
    for value in ("-1", "none", "9999999999999999999999999999999999"):
        bad = subprocess.run(["./instar", "check", "--max-errors", value, source], capture_output=True)
        assert bad.returncode == 2 and b"--max-errors" in bad.stderr, bad
PY
echo 'PASS configurable check and build diagnostic limits'
