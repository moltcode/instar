#!/bin/sh
set -eu
. tests/node.sh
node_bin=$(find_node) || { echo 'Wave 5.1 requires Node.js' >&2; exit 1; }
work=$(mktemp -d bin/wave51.XXXXXXXX)
trap 'rm -rf "$work"' EXIT
trap 'exit 1' INT TERM HUP

source=tests/wave51_traits_ref.ins
./instar fmt --check "$source"
./instar fmt "$source" > "$work/formatted.ins"
cmp "$source" "$work/formatted.ins"
printf '\nfn main() -> Unit { wave51_fixture() }\n' >> "$work/formatted.ins"
./instar test "$source" > "$work/native"
grep -qx 'PASS traits_ref_and_actor_isolation' "$work/native"
./instar build --target js -o "$work/browser.mjs" "$work/formatted.ins"
[ "$("$node_bin" "$work/browser.mjs")" = 'wave51 ok' ]

reject() {
    if ./instar check "$work/reject.ins" > "$work/diagnostic" 2>&1; then
        echo "expected failure: $1" >&2
        exit 1
    fi
    grep -Fq "$1" "$work/diagnostic" || { cat "$work/diagnostic" >&2; exit 1; }
}

cat > "$work/reject.ins" <<'INSTAR'
trait Draw { fn draw(self) -> Int; }
impl Draw for Int {}
INSTAR
reject 'missing trait method draw'

cat > "$work/reject.ins" <<'INSTAR'
trait Draw { fn draw(self) -> Int; }
impl Draw for Int { fn draw(self) -> Bool { true } }
INSTAR
reject 'signature of draw does not match its trait'

cat > "$work/reject.ins" <<'INSTAR'
trait Draw { fn draw(self) -> Int; }
fn accept<T: Draw>(unused: T) -> Unit {}
fn main() -> Unit { accept(7); }
INSTAR
reject 'Int does not implement Draw'

cat > "$work/reject.ins" <<'INSTAR'
trait Factory { fn create(self) -> Self; }
fn invalid(value: dyn Factory) -> Unit {}
INSTAR
reject 'Factory cannot be boxed because of method create'

cat > "$work/reject.ins" <<'INSTAR'
trait Draw { fn draw(self) -> Int { self.missing() } }
INSTAR
reject 'unknown method missing on Self'

cat > "$work/reject.ins" <<'INSTAR'
fn main() -> Unit { Ref::new(0).set("wrong"); }
INSTAR
reject 'expected Int, found String'

cat > "$work/reject.ins" <<'INSTAR'
trait First {}
trait Second {}
fn invalid(value: dyn First) -> Unit { let _ = value as dyn Second; }
INSTAR
reject 'expected Second, found First'

# One long import chain crosses the old graph, nesting, file, byte and token
# limits together. Most of the generated code is intentionally unreachable.
python3 - "$work" <<'PY'
from pathlib import Path
import sys

root = Path(sys.argv[1])
modules = 520
app = root / "apps" / "stress" / "src"
app.mkdir(parents=True)
(app / "main.ins").write_text(
    "import components::m000\nfn main() -> Unit\n"
    "  assert(components::m519::answer() == 42)\n"
)
for index in range(3700):
    (app / f"data{index:04}.ins").touch()

package = root / "packages" / "components"
package.mkdir(parents=True)
padding = ("//" + " " * 32768 + "\n") * 2
list_body = "[" + "0," * 500 + "]"
for index in range(modules):
    if index + 1 < modules:
        header = f"import components::m{index + 1:03}\n"
    else:
        header = "pub fn answer() -> Int { 42 }\n"
    source = (
        f"{header}{padding}"
        f"pub fn first() -> List<Int> {{ {list_body} }}\n"
        f"pub fn second() -> List<Int> {{ {list_body} }}\n"
    )
    (package / f"m{index:03}.ins").write_text(source)
PY
./instar deps "$work/apps/stress" > "$work/graph"
[ "$(wc -l < "$work/graph")" -eq 520 ]
grep -qx 'components::m518 -> components::m519' "$work/graph"
./instar emit "$work/apps/stress" > "$work/generated.c"
grep -Fq 'm519_answer' "$work/generated.c"
echo 'PASS Wave 5.1 traits, Ref isolation, formatter, JS and compiler scale'
