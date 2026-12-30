#!/bin/sh
set -eu
. tests/node.sh
node_bin=$(find_node) || { echo 'Wave 4.8 requires Node.js' >&2; exit 1; }
work=$(mktemp -d bin/wave48.XXXXXXXX)
trap 'rm -rf "$work"' EXIT
trap 'exit 1' INT TERM HUP

source=tests/wave48_ergonomics.ins
./instar fmt --check "$source"
./instar fmt "$source" > "$work/formatted.ins"
cmp "$source" "$work/formatted.ins"
./instar test "$source"
printf '\nfn main() -> Unit { wave48_fixture() }\n' >> "$work/formatted.ins"
./instar build --target js -o "$work/ergonomics.mjs" "$work/formatted.ins"
"$node_bin" "$work/ergonomics.mjs"

reject() {
    if ./instar check "$work/reject.ins" > "$work/diagnostic" 2>&1; then
        echo "expected failure: $1" >&2
        exit 1
    fi
    grep -Fq "$1" "$work/diagnostic" || { cat "$work/diagnostic" >&2; exit 1; }
}

cat > "$work/reject.ins" <<'INSTAR'
fn main() -> Unit {
  let _ = match (0, 1) { (0, x) | (1, y) => x, _ => 0 }
}
INSTAR
reject 'OR-pattern alternatives must bind the same names'

cat > "$work/reject.ins" <<'INSTAR'
type Choice { Left(Int), Right(String) }
fn f(x: Choice) -> Unit { match x { Left(v) | Right(v) => () } }
INSTAR
reject 'expected Int, found String'

cat > "$work/reject.ins" <<'INSTAR'
type First = Second
type Second = Option<First>
INSTAR
reject 'cyclic type alias'

cat > "$work/reject.ins" <<'INSTAR'
fn main() -> Unit { let _ = 1E+ }
INSTAR
reject 'expected digit in float exponent'
