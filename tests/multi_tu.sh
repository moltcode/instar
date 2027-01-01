#!/bin/sh
set -eu
cd "$(dirname "$0")/.."

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT HUP INT TERM

# 1. Small program (<128 functions) stays single-TU.
cat > "$work/small.ins" <<'INS'
fn add(a: Int, b: Int) -> Int { a + b }
fn main() -> Unit { assert(add(20, 22) == 42); }
INS
mkdir -p "$work/dump_small"
INSTAR_DUMP_TU="$work/dump_small" ./instar build --jobs 4 --release "$work/small.ins" -o "$work/small"
"$work/small"
if [ -e "$work/dump_small/program_decls.h" ]; then
    echo "FAIL: small program should not emit sharded TUs" >&2
    exit 1
fi
echo "PASS small program stays single-TU"

# 2. Large program (>150 functions) with closures, records, JSON schema, trait vtable, actor receive selector, and cross-shard calls.
cat > "$work/large.ins" <<'INS'
import std::json

struct Item
  id: Int
  label: String

trait Score
  fn score(self) -> Int

impl Score for Item
  fn score(self) -> Int
    self.id * 3 + len(self.label)

fn eval_score<T: Score>(x: T) -> Int
  x.score()

fn eval_dyn_score(x: dyn Score) -> Int
  x.score()

type CounterMsg
  Add(Int)
  Get(Reply<Int>)
  Stop

actor counter(total: Int) receives CounterMsg
  receive
    Add(n) if n > 0 => counter(total + n)
    Add(_) => counter(total)
    Get(r) =>
      reply(r, total)
      counter(total)
    Stop => stop

INS

python3 - "$work/large.ins" <<'PY'
from pathlib import Path
import sys

p = Path(sys.argv[1])
lines = []
# 160 distinct functions, each with a closure and string literal, calling neighbors.
for i in range(160):
    if i == 0:
        lines.append(
            "fn fn_000(x: Int) -> Int\n"
            "  let f: fn(Int) -> Int = |v| v + 1\n"
            '  let s = "item_000"\n'
            "  f(x) + len(s)\n"
        )
    else:
        prev = f"fn_{i - 1:03d}"
        lines.append(
            f"fn fn_{i:03d}(x: Int) -> Int\n"
            f"  let f: fn(Int) -> Int = |v| v + {i % 7}\n"
            f'  let s = "item_{i:03d}"\n'
            f"  {prev}(x) + f(0) + (len(s) - 8)\n"
        )

lines.append(
    "fn main() -> Unit\n"
    "  let total = fn_159(0)\n"
    '  let raw = "{\\"id\\":7,\\"label\\":\\"abc\\"}"\n'
    "  let parsed = json::parse<Item>(raw)\n"
    "  match parsed\n"
    "    Ok(item) =>\n"
    "      assert(eval_score(item) == 24)\n"
    "      assert(eval_dyn_score(item) == 24)\n"
    "    Err(err) => panic(err)\n"
    "  let c = spawn counter(0)\n"
    "  let _ = send(c, Add(10))\n"
    "  let _ = send(c, Add(0 - 5))\n"
    "  let _ = send(c, Add(5))\n"
    "  match call(c, Get, 1s)\n"
    "    Ok(n) => assert(n == 15)\n"
    "    Err(_) => panic(\"counter call failed\")\n"
    "  let _ = send(c, Stop)\n"
    "  print(text(total))\n"
)
with p.open("a") as f:
    f.write("\n".join(lines) + "\n")
PY

# Single-TU reference build (--jobs 1)
mkdir -p "$work/dump_single"
INSTAR_DUMP_TU="$work/dump_single" ./instar build --jobs 1 --release "$work/large.ins" -o "$work/large_single"
out_single=$("$work/large_single")
if [ -e "$work/dump_single/program_decls.h" ]; then
    echo "FAIL: --jobs 1 should not shard" >&2
    exit 1
fi
echo "PASS --jobs 1 stays single-TU (output=$out_single)"

# Multi-TU deterministic build #1 (--jobs 4)
mkdir -p "$work/dump_a" "$work/dump_b"
INSTAR_DUMP_TU="$work/dump_a" ./instar build --jobs 4 --release "$work/large.ins" -o "$work/large_a"
out_a=$("$work/large_a")
test "$out_a" = "$out_single"
test -f "$work/dump_a/program_decls.h"
test -f "$work/dump_a/tu_00.c"
test -f "$work/dump_a/tu_01.c"
test -f "$work/dump_a/tu_02.c"
test -f "$work/dump_a/tu_03.c"
if [ -e "$work/dump_a/tu_04.c" ]; then
    echo "FAIL: expected exactly 4 TUs for --jobs 4" >&2
    exit 1
fi

# Multi-TU deterministic build #2 (--jobs 4) must match byte-for-byte.
INSTAR_DUMP_TU="$work/dump_b" ./instar build --jobs 4 --release "$work/large.ins" -o "$work/large_b"
out_b=$("$work/large_b")
test "$out_b" = "$out_single"
diff -ru "$work/dump_a" "$work/dump_b"
echo "PASS multi-TU --jobs 4 emits identical deterministic shards and matches single-TU output"

# Default auto jobs build
./instar build --release "$work/large.ins" -o "$work/large_auto"
out_auto=$("$work/large_auto")
test "$out_auto" = "$out_single"
echo "PASS default auto multi-TU build matches single-TU output"

# Verify no leftover tu.* temp directories after successful builds.
leftover=$(find bin -maxdepth 2 -name 'tu.*' 2>/dev/null || true)
if [ -n "$leftover" ]; then
    echo "FAIL: leftover TU temp dir: $leftover" >&2
    exit 1
fi

# 3. Verify failed parallel compile cleans up TU temp dirs cleanly.
cat > "$work/fail_cc.sh" <<'SH'
#!/bin/sh
exit 1
SH
chmod +x "$work/fail_cc.sh"
if CC="$work/fail_cc.sh" ./instar build --jobs 4 --release "$work/large.ins" -o "$work/large_fail" 2>/dev/null; then
    echo "FAIL: expected build failure with failing CC" >&2
    exit 1
fi
leftover=$(find bin -maxdepth 2 -name 'tu.*' 2>/dev/null || true)
if [ -n "$leftover" ]; then
    echo "FAIL: leftover TU temp dir after failed compile: $leftover" >&2
    exit 1
fi
echo "PASS failed parallel compile cleans up TU temp dirs"
