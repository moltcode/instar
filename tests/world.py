#!/usr/bin/env python3
"""Cross-language 190-case golden suite for Instar (from tests/world_cases.txt)."""
import os
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
INSTAR = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "instar")
CASES_FILE = os.path.join(HERE, "world_cases.txt")

HEAD = (
    "import std::list\n"
    "import std::text\n"
    "import std::option\n"
    "import std::result\n"
    "import std::map\n"
    "import std::math\n"
    "import std::json\n"
    "import std::set\n\n"
)

# Intentional documented differences from Python/Go/Rust.
DESIGN_OUT = {
    "json_duplicate_keys": "ERR",
    "text_trim_unicode_space": "5",
    "text_words_nbsp": "1",
}
DESIGN_NOCOMPILE = {
    "float_int_mix",
    "fn_shadow",
}
# Non-tail and mutually recursive depth cases: must fail cleanly with "stack too deep".
STACK_LIMIT = {
    "rec_depth_100k",
    "rec_deep_non_tail",
    "rec_mutual_100k",
    "rec_mutual_1m",
}
# Tracked unimplemented language/stdlib features: must reject cleanly at compile time.
KNOWN_MISSING = {
    "int_hex_literal",
    "int_bit_and",
    "int_shift",
    "int_pow",
    "float_to_int",
    "float_from_int",
    "float_sqrt",
    "float_round",
    "float_parse",
    "text_upper",
    "text_repeat",
    "text_substring",
    "text_char_at",
    "text_reverse",
    "text_chars",
    "text_pad",
    "list_min_max",
    "list_unique",
    "list_zip",
    "list_index_each",
    "list_flatten",
}


def load_cases():
    cases = []
    cur = None
    with open(CASES_FILE, "r", encoding="utf-8") as fh:
        for line in fh.read().splitlines():
            if line.startswith("# "):
                continue
            if line.startswith("### "):
                name, cat, exp = [x.strip() for x in line[4:].split(" | ", 2)]
                cur = dict(name=name, cat=cat, exp=exp, body=[], extra=[], inextra=False)
                cases.append(cur)
            elif line == "---":
                cur["inextra"] = True
            elif cur is not None and line.strip():
                (cur["extra"] if cur["inextra"] else cur["body"]).append(line)
    return cases


def run_batch(cases, work):
    marker = "__WORLD_CASE__:"
    parts = [HEAD]
    for c in cases:
        parts.append(f"fn case_{c['name']}() -> Unit\n")
        for line in c["body"]:
            parts.append(line + "\n")
        parts.append("\n")
    parts.append("fn main() -> Unit\n")
    for c in cases:
        parts.append(f'  print("{marker}{c["name"]}")\n')
        parts.append(f"  case_{c['name']}()\n")
    path = os.path.join(work, "batch.ins")
    with open(path, "w", encoding="utf-8") as fh:
        fh.write("".join(parts))
    exe = os.path.join(work, "batch_bin")
    b = subprocess.run([INSTAR, "build", path, "--release", "-o", exe], capture_output=True, timeout=120)
    if b.returncode != 0:
        err = b.stderr.decode("utf-8", "replace").strip()
        return [(c["name"], f"batch build failed rc={b.returncode}: {err[:200]}") for c in cases]
    p = subprocess.run([exe], capture_output=True, timeout=120)
    out = p.stdout.decode("utf-8", "replace")
    err = p.stderr.decode("utf-8", "replace").strip()
    if p.returncode != 0:
        return [(c["name"], f"batch failed rc={p.returncode}: {err[:200]}") for c in cases]
    got = {}
    cur_name = None
    buf = []
    for line in out.splitlines():
        if line.startswith(marker):
            if cur_name is not None:
                got[cur_name] = "\n".join(buf).strip()
            cur_name = line[len(marker):]
            buf = []
        else:
            buf.append(line)
    if cur_name is not None:
        got[cur_name] = "\n".join(buf).strip()
    failures = []
    for c in cases:
        want = DESIGN_OUT.get(c["name"], c["exp"])
        actual = got.get(c["name"])
        if actual != want:
            failures.append((c["name"], f"expected {want!r}, got {actual!r}"))
    return failures


def run_single(c, work):
    name = c["name"]
    path = os.path.join(work, f"{name}.ins")
    src = HEAD + "\n".join(c["extra"]) + "\n\nfn main() -> Unit\n" + "\n".join(c["body"]) + "\n"
    with open(path, "w", encoding="utf-8") as fh:
        fh.write(src)

    if c["exp"] == "NOCOMPILE" or name in DESIGN_NOCOMPILE or name in KNOWN_MISSING:
        p = subprocess.run([INSTAR, "check", path], capture_output=True, timeout=60)
        err = p.stderr.decode("utf-8", "replace").strip()
        if p.returncode < 0 or p.returncode >= 128:
            return (name, f"compiler crashed rc={p.returncode}: {err[:200]}")
        if not re.search(r"\.ins:\d+:\d+: L\d+", err):
            return (name, f"expected compile diagnostic, rc={p.returncode} err={err[:200]!r}")
        return None

    exe = os.path.join(work, f"{name}_bin")
    bcmd = [INSTAR, "build", path]
    if c["exp"] != "PANIC" and name not in STACK_LIMIT:
        bcmd.append("--release")
    bcmd.extend(["-o", exe])
    b = subprocess.run(bcmd, capture_output=True, timeout=120)
    if b.returncode != 0:
        err = b.stderr.decode("utf-8", "replace").strip()
        return (name, f"build failed rc={b.returncode} err={err[:200]!r}")
    p = subprocess.run([exe], capture_output=True, timeout=120)
    out = p.stdout.decode("utf-8", "replace").strip()
    err = p.stderr.decode("utf-8", "replace").strip()
    rc = p.returncode

    if rc < 0 or rc >= 128:
        return (name, f"crashed rc={rc} err={err[:200]!r}")
    if name in STACK_LIMIT:
        if rc == 0 or "stack too deep" not in err:
            return (name, f"expected 'stack too deep' panic, rc={rc} err={err[:200]!r}")
        return None
    if c["exp"] == "PANIC":
        if rc == 0:
            return (name, f"expected panic, exited 0 with out={out!r}")
        return None
    want = DESIGN_OUT.get(name, c["exp"])
    if rc != 0:
        return (name, f"failed rc={rc} err={err[:200]!r}")
    if out != want:
        return (name, f"expected {want!r}, got {out!r}")
    return None


def main():
    cases = load_cases()
    assert len(cases) == 190, f"expected 190 cases, got {len(cases)}"
    batchable = []
    singles = []
    for c in cases:
        name = c["name"]
        if (
            not c["extra"]
            and c["exp"] not in ("PANIC", "NOCOMPILE")
            and name not in DESIGN_NOCOMPILE
            and name not in STACK_LIMIT
            and name not in KNOWN_MISSING
        ):
            batchable.append(c)
        else:
            singles.append(c)

    os.makedirs(os.path.join(ROOT, "bin"), exist_ok=True)
    failures = []
    with tempfile.TemporaryDirectory(prefix="world-", dir=os.path.join(ROOT, "bin")) as work:
        failures.extend(run_batch(batchable, work))
        with ThreadPoolExecutor(max_workers=min(8, os.cpu_count() or 4)) as ex:
            for res in ex.map(lambda c: run_single(c, work), singles):
                if res is not None:
                    failures.append(res)

    if failures:
        for name, why in sorted(failures):
            print(f"FAIL {name}: {why}", file=sys.stderr)
        sys.exit(1)

    same = len(cases) - len(DESIGN_OUT) - len(DESIGN_NOCOMPILE) - len(STACK_LIMIT) - len(KNOWN_MISSING)
    design = len(DESIGN_OUT) + len(DESIGN_NOCOMPILE)
    print(
        f"PASS {len(cases)} world cases "
        f"({same} same, {design} by design, {len(STACK_LIMIT)} stack-too-deep, {len(KNOWN_MISSING)} known missing, 0 crashes)"
    )


if __name__ == "__main__":
    main()
