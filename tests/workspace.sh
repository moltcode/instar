#!/bin/sh
set -eu
tool="$PWD/instar"
work=$(mktemp -d bin/workspace.XXXXXXXX)
trap 'rm -rf "$work"' EXIT
trap 'exit 1' INT TERM HUP

reject() {
    message=$1
    shift
    if "$tool" "$@" >"$work/out" 2>"$work/err"; then
        echo "unexpected success: $*" >&2
        exit 1
    fi
    grep -Fq "$message" "$work/err" || { cat "$work/err" >&2; exit 1; }
}
bad() {
    printf '%s\n' "$2" > "$work/reject.ins"
    reject "$1" check --json "$work/reject.ins"
}
bad 'invalid package' 'import ../secrets;'
bad 'invalid import' 'import 8bad;'
bad 'missing package' 'import does_not_exist;'
bad 'expected' 'import std::json extra'
bad 'expected Int' 'extern fn external(v: Int) -> Int; fn app() -> Int { external(true) }'
bad 'expected identifier' 'fn bad(type: Int) -> Int { 42 }'
bad 'duplicate field' 'struct Bad { type: String, type: Int }'
cat > "$work/field.ins" <<'INSTAR'
struct Envelope { type: Option<Int> }
fn value(e: Envelope) -> Int { match e.type { Some(v) => v, None => 0 } }
INSTAR
"$tool" find --json --kind match Some "$work/field.ins" | grep -Fq '"kind":"match"'
bad 'duplicate native symbol' 'extern fn a::b() -> Int; extern fn a_b() -> Int;'
bad 'expected Int' 'service bad(x: Int) { call get() -> Int { false } }'
bad 'duplicate or reserved' 'service bad(x: Int) { cast set(x: Int) { x = x; } }'
bad 'duplicate service method' 'service bad(x: Int) { cast clear() {} call clear() -> Int { x } }'
bad 'never closed' 'service bad(x: Int) { cast inc() { x = x + 1; }'
bad 'missing field Row.id' 'struct Row { id: Int, label: Option<String> } fn f() -> Row { Row {} }'
bad 'unknown name unknown, write {{ and }}' 'fn f() -> String { "hi {unknown}" }'
bad 'matching Option' 'fn f(x: Option<Int>) -> Int { x? }'
bad 'JSON maps need String keys' 'import std::json; fn f(j: Json) -> Unit { let _ = json::into<Map<Int,Int>>(j); }'
bad 'missing Ok arm' 'fn f(x: Result<Option<Int>,Int>) -> Int { match x { Ok(None) => 0, Err(e) => e } }'
bad 'missing Ok arm' 'fn f(x: Result<Option<Int>,Int>) -> Int { match x { Ok(Some(y)) if y > 0 => y, Ok(None) => 0, Err(e) => e } }'
bad 'unterminated' 'fn f() -> String { "oops }'
bad 'expected Int' 'fn f(x: Bool) -> Bool { x |> f_int() } fn f_int(x: Int) -> Bool { true }'
# `import` and `test` are ordinary names inside a declaration.
cat > "$work/words.ins" <<'INSTAR'
import std::list

struct Words
  import: String
  test: Int

fn words() -> Words
  Words { import: "x", test: 2 }

fn after_a_brace(import: Int) -> Int
  let _ = { "a": 1 }
  import

fn after_a_semicolon(import: Int) -> Int
  let _ = 1;
  import

test words_are_fields
  assert(words().import == "x" and words().test == 2)
  assert(after_a_brace(7) == 7 and after_a_semicolon(8) == 8)
INSTAR
[ "$("$tool" test "$work/words.ins")" = 'PASS words_are_fields' ]
# Imports may share a line and follow either kind of body.
cat > "$work/margins.ins" <<'INSTAR'
import std::list; import std::text;
fn f() -> Int {
  1
}
import std::math;
fn g() -> Int
  2
import std::path; fn h() -> Int { 3 } import std::json;
INSTAR
"$tool" check "$work/margins.ins"
"$tool" deps "$work/margins.ins" > "$work/out"
for module in list text math path json; do grep -q "^workspace.* -> std::$module\$" "$work/out"; done
echo 'PASS import, service, callback and codec diagnostics'

cat > "$work/native.c" <<'C'
#include "value.h"
V external_add(int n, V *args) { return vi(args[0].i + args[1].i + n); }
C
cat > "$work/native.ins" <<'INSTAR'
extern fn external::add(a: Int, b: Int) -> Int;
fn main() -> Unit { print(external::add(30, 10)); }
test adapter { assert((10 |> external::add(1)) == 13); }
INSTAR
[ "$("$tool" run "$work/native.ins" --link "$work/native.c")" = 42 ]
[ "$("$tool" test "$work/native.ins" --link "$work/native.c")" = 'PASS adapter' ]
reject 'refusing to replace source' build "$work/native.ins" --link "$work/native.c" -o "$work/native.c"
reject 'expects a .c' run "$work/native.ins" --link "$work/native.ins"
[ "$("$tool" run examples/service.ins)" = "Ok(7)" ]
echo 'PASS explicit native linkage and source protection'

root="$work/two apps"
app="$root/apps/dashboard"
catalog="$root/packages/catalog"
shared="$root/packages/shared"
mkdir -p "$app/src" "$app/tests" "$catalog/src" "$shared"
cat > "$app/src/main.ins" <<'INSTAR'
import catalog;
import shared::num;
fn main() -> Unit { print(catalog::fetch()); }
INSTAR
cat > "$catalog/src/value.ins" <<'INSTAR'
import shared;
import std::math;
fn catalog::fetch() -> Int { math::max(shared::answer(), 0) }
INSTAR
echo 'fn shared::answer() -> Int { 42 }' > "$shared/num.ins"
echo 'test answer { assert(catalog::fetch() == 42); }' > "$app/tests/read.ins"
"$tool" check "$root" "$app" "$app/src/main.ins"
"$tool" deps "$app" > "$work/graph"
grep -Fq 'dashboard -> catalog' "$work/graph"
grep -Fq 'catalog -> shared' "$work/graph"
grep -Fq 'catalog -> std::math' "$work/graph"
(cd "$root" && "$tool" api catalog) | grep -Fq 'fn catalog::fetch() -> Int'
"$tool" api | grep -Fxq 'std::router'
"$tool" api std::sql > "$work/sql"
grep -Fq 'fn sql::query_as<T>' "$work/sql"
if grep -Fq 'extern fn' "$work/sql"; then exit 1; fi
"$tool" find --kind fn 'catalog::fetch' "$root" | grep -Fq 'fn catalog::fetch'
"$tool" api std::json | grep -Fq 'fn json::parse<T>'
"$tool" api tests/language.ins | grep -Fq 'fn counter::child(count: Int) -> ChildSpec'
"$tool" find --json --kind fn fetch "$root" | grep -Fq '"name":"fetch"'
"$tool" build "$root" -o "$work/app"
[ "$("$work/app")" = 42 ]
[ "$("$tool" run "$app")" = 42 ]
reject 'refusing to replace source' build "$app" -o "$shared/num.ins"
ln "$shared/num.ins" "$work/source-hardlink"
reject 'refusing to replace source' build "$app" -o "$work/source-hardlink"
[ "$shared/num.ins" -ef "$work/source-hardlink" ]
# A second output for the same packaged build can be published from cache.
CC=cc "$tool" build "$app" -o "$work/first build"
CC=cc "$tool" build "$app" -o "$work/second build"
cmp "$work/first build" "$work/second build"
[ "$("$work/second build")" = 42 ]
reject 'unsupported --target' build "$app" --target invalid
mkdir "$root/apps/admin"
echo 'fn main() -> Unit {} test second { assert(true); }' > "$root/apps/admin/admin.ins"
reject 'select an app' run "$root"
(cd "$root" && "$tool" check)
[ "$("$tool" test "$root")" = "$(printf 'PASS second\nPASS answer')" ]
[ "$("$tool" test "$root" --filter ans)" = 'PASS answer' ]
reject 'no matching tests' test "$root" --filter absent
echo 'fn shared::answer() -> Int { 43 }' > "$shared/num.ins"
[ "$("$tool" run "$app")" = 43 ]
reject 'assertion failed' test "$root" --filter answer
echo 'fn shared::answer() -> Int { false }' > "$shared/num.ins"
reject 'num.ins' check --json "$app"
echo 'import catalog;' > "$shared/num.ins"
reject 'import cycle' deps "$root"
mkdir "$root/apps/catalog"
reject 'multiple directories' check "$app"
echo 'PASS directory packages, transitive invalidation, graph, API, search and filtered suites'

mkdir "$work/flat" "$work/flat/calc" "$work/flat/helper"
echo 'import helper; fn f() -> Int { helper::value() }' > "$work/flat/calc/src.ins"
echo 'fn helper::value() -> Int { 7 }' > "$work/flat/helper/value.ins"
i=0
while [ "$i" -lt 300 ]; do
    echo "struct Row$i { id: Int }" > "$work/flat/calc/$i.ins"
    i=$((i+1))
done
"$tool" check "$work/flat/calc"
ln -s helper "$work/flat/linked"
echo 'import linked; fn g() -> Int { helper::value() }' > "$work/flat/calc/linked.ins"
"$tool" check "$work/flat/calc"
echo 'PASS flat sibling import, symlink deduplication and 302 source files'

root="$work/visibility"
app="$root/apps/use_api"
alpha="$root/packages/alpha"
beta="$root/packages/beta"
mkdir -p "$app" "$alpha/src/extra" "$beta"
cat > "$alpha/src/api.ins" <<'INSTAR'
pub struct Score<T>
  pub: T
  spare: Int

pub fn Score<T>::value(self) -> T { self.pub }
fn Score<T>::bonus(self) -> Int { self.spare }
pub fn make(pub: Int) -> Score<Int> {
  var result = Score { pub: pub, spare: 2 };
  result
}
pub fn alpha::answer() -> Int {
  let pub = helper() + make(0).bonus();
  match Err::HiddenErr(pub) { HiddenErr(n) => n }
}
pub type Signal { Done }
pub actor worker() receives Signal { stop }
actor internal() receives Signal { stop }
pub service counter(pub: Int)
  call read() -> Int
    pub

pub extern fn native_sum() -> Int
INSTAR
cat > "$alpha/src/private.ins" <<'INSTAR'
struct State { value: Int }
type Err { HiddenErr(Int) }
fn State::get(self) -> Int { self.value }
extern fn delta() -> Int
fn helper() -> Int { State { value: delta() }.get() }
INSTAR
cat > "$beta/lib.ins" <<'INSTAR'
struct State { value: Int }
type Err { HiddenErr(Int) }
fn State::get(self) -> Int { self.value }
extern fn delta() -> Int
fn helper() -> Int { State { value: delta() }.get() }
pub fn answer() -> Int { match HiddenErr(helper()) { HiddenErr(n) => n } }
INSTAR
cat > "$alpha/src/extra/api.ins" <<'INSTAR'
fn helper() -> Int { 6 }
pub struct Row<T> { value: T }
pub fn Row<T>::get(self) -> T { self.value }
pub fn extra::get() -> Int { Row { value: helper() }.get() }
pub fn alpha::extra::id(x: alpha::extra::Row<Int>) -> Int { x.get() }
INSTAR
cat > "$app/main.ins" <<'INSTAR'
import alpha
import alpha::extra
import beta
fn main() -> Unit {
  let x: alpha::Score<Int> = alpha::make(1);
  let row: extra::Row<Int> = alpha::extra::Row { value: 3 };
  let f: fn() -> Int = alpha::answer;
  let _ = spawn alpha::worker();
  let p = alpha::counter::start(4);
  assert(alpha::counter::read(p) == Ok(4));
  print(x.value() + f() + beta::answer() + alpha::extra::get() + extra::id(row) + alpha::native_sum())
}
INSTAR
cat > "$work/scoped_native.c" <<'C'
#include "value.h"
V alpha_delta(int n, V *args) { (void)n; (void)args; return vi(7); }
V beta_delta(int n, V *args) { (void)n; (void)args; return vi(8); }
V alpha_native_sum(int n, V *args) { (void)n; (void)args; return vi(9); }
C
"$tool" check "$root"
[ "$("$tool" run "$app" --link "$work/scoped_native.c")" = 36 ]

(cd "$root" && "$tool" api alpha) > "$work/api"
grep -Fq 'fn alpha::answer() -> Int' "$work/api"
grep -Fq 'struct alpha::Score<T>' "$work/api"
grep -Fq 'fn alpha::Score<T>::value' "$work/api"
grep -Fq 'actor alpha::worker() receives Signal' "$work/api"
grep -Fq 'fn alpha::counter::read' "$work/api"
grep -Fq 'extern fn alpha::native_sum() -> Int' "$work/api"
if grep -Eq '(helper|State|bonus|HiddenErr|delta)' "$work/api"; then exit 1; fi
(cd "$root" && "$tool" api alpha::extra) > "$work/api"
grep -Fq 'fn alpha::extra::get() -> Int' "$work/api"
grep -Fq 'fn alpha::extra::id(' "$work/api"
"$tool" find --kind fn alpha::make "$alpha" | grep -Fq 'fn alpha::make'
"$tool" find --kind struct alpha::extra::Row "$alpha" | grep -Fq 'struct alpha::extra::Row'
"$tool" find --kind fn helper "$alpha" | grep -Fq 'fn helper'
"$tool" fmt --write "$alpha" "$app"
"$tool" fmt --check "$alpha" "$app"
"$tool" check "$root"
[ "$("$tool" run "$app" --link "$work/scoped_native.c")" = 36 ]

probe="$app/probe.ins"
private() {
    printf '%s\n' 'import alpha' 'import alpha::extra' "$1" > "$probe"
    reject '"code":"L201"' check --json "$probe"
}
private 'fn f() -> Int { alpha::helper() }'
private 'fn f() -> Int { helper() }'
private 'fn f() -> fn() -> Int { alpha::helper }'
private 'fn f() -> alpha::State { alpha::State { value: 0 } }'
private 'fn f() -> Unit { let _ = alpha::Err::HiddenErr(0); }'
private 'fn f() -> Int { alpha::make(0).bonus() }'
private 'fn f() -> Int { alpha::Score::bonus(alpha::make(0)) }'
private 'fn f() -> Int { extra::helper() }'
private 'fn f() -> Int { alpha::delta() }'
private 'fn f() -> Unit { let _ = spawn alpha::internal(); }'
rm "$probe"
cat > "$work/root-private.ins" <<'INSTAR'
pub fn visible() -> Int { pub(1) }
fn pub(n: Int) -> Int {
  var pub = n;
  pub = pub + 1;
  pub
}
fn main() -> Unit { print(visible()); }
INSTAR
[ "$("$tool" run "$work/root-private.ins")" = 2 ]
[ "$("$tool" api "$work/root-private.ins")" = 'fn visible() -> Int' ]

# A direct submodule file belongs to that submodule when its package glob
# also reaches the file, regardless of which import is written first.
cat > "$alpha/src/single.ins" <<'INSTAR'
pub fn single_value() -> Int { single_helper() }
fn single_helper() -> Int { 5 }
INSTAR
(cd "$root" && "$tool" api alpha::single) | grep -Fxq 'fn alpha::single::single_value() -> Int'
"$tool" find --kind fn alpha::single::single_value "$alpha" | grep -Fq 'fn alpha::single::single_value'
for imports in 'alpha alpha::single' 'alpha::single alpha'; do
    set -- $imports
    printf 'import %s\n' "$@" > "$probe"
    printf '%s\n' 'fn f() -> Int { alpha::single::single_value() + single::single_value() }' >> "$probe"
    "$tool" check "$probe"
done
printf '%s\n' 'import alpha' 'import alpha::single' 'fn f() -> Int { alpha::single::single_helper() }' > "$probe"
reject '"code":"L201"' check --json "$probe"
rm "$probe"

# Check JSON spans in a dependency, after UTF-8 text and a snapshot separator.
cat > "$beta/bad.ins" <<'INSTAR'
import alpha
fn hidden() -> Int { let _ = "é"; alpha::helper() }
INSTAR
reject '"code":"L201"' check --json "$app"
python3 - "$beta/bad.ins" "$work/err" <<'PYTEST'
import json
from pathlib import Path
import sys

source, diagnostic = map(Path, sys.argv[1:])
data = json.loads(diagnostic.read_text())
offset = source.read_bytes().index(b"alpha::helper")
assert Path(data["file"]).resolve() == source.resolve(), data
assert data["line"] == 2, data
assert data["column"] == len(source.read_bytes()[:offset].splitlines()[-1]) + 1, data
assert data["start"] == offset and data["end"] == offset + len(b"alpha"), data
PYTEST
echo 'PASS module visibility, private collisions, diagnostic spans, API, find and fmt'

root="$work/nested"
app="$root/apps/demo"
widgets="$root/packages/widgets"
extra="$root/packages/extra"
mkdir -p "$app/src" "$widgets/src/left" "$widgets/src/right" "$widgets/src/right/model" "$extra/src/left"
printf 'pub struct Data { label: String }\n' > "$extra/src/left/model.ins"
cat > "$widgets/src/base.ins" <<'INSTAR'
pub fn base() -> Int { 10 }
INSTAR
cat > "$widgets/src/left.ins" <<'INSTAR'
import widgets
pub struct State { label: String }
pub fn root() -> State { State { label: "left" } }
pub fn left::base_value() -> Int { widgets::base() }
INSTAR
cat > "$widgets/src/left/model.ins" <<'INSTAR'
import widgets::left
struct State { n: Int }
type Action { Ready, Stop }
struct Data { state: State, action: Action }
type Error { Missing }
fn read() -> Data { Data { state: State { n: left::base_value() }, action: Ready } }
fn missing() -> Error { Missing }
INSTAR
cat > "$widgets/src/right/model/api.ins" <<'INSTAR'
import extra::left::model
struct Ready { count: Int }
pub struct State { n: String }
pub type Action { Ready, Stop }
pub struct Data { state: State, action: Action }
pub type Error { Missing }
pub fn read() -> Data { Data { state: State { n: "right" }, action: Ready } }
pub fn right::model::missing() -> Error { Missing }
pub fn ready_count() -> Int { Ready { count: 22 }.count }
INSTAR
cat > "$app/src/main.ins" <<'INSTAR'
import widgets
import widgets::left::model
import widgets::right::model
fn main() -> Unit {
  let a: left::model::Data = left::model::read();
  let b: right::model::Data = widgets::right::model::read();
  let error_a: left::model::Error = left::model::missing();
  let error_b: right::model::Error = right::model::missing();
  assert(a.state.n == 10 and b.state.n == "right");
  assert(a.action == left::model::Action::Ready and b.action == right::model::Action::Ready);
  assert(error_a == left::model::Error::Missing and error_b == right::model::Error::Missing);
  assert(right::model::ready_count() == 22);
}
INSTAR
printf 'import widgets::left\nfn label(x: left::State) -> String { x.label }\n' > "$app/src/z_label.ins"
"$tool" check "$app"
"$tool" run "$app"
"$tool" deps "$app" > "$work/graph"
grep -Fxq 'widgets::left::model -> widgets::left' "$work/graph"
grep -Fxq 'widgets::left -> widgets' "$work/graph"
(cd "$root" && "$tool" api widgets::right::model) | grep -Fxq 'fn widgets::right::model::missing() -> Error'
"$tool" find --kind struct widgets::right::model::State "$widgets" | grep -Fq 'struct widgets::right::model::State'
printf 'import widgets::left::model\n' >> "$widgets/src/left.ins"
reject 'import cycle' check "$app"

root="$work/variant"
mkdir -p "$root/packages/models/src" "$root/apps/demo"
printf 'struct Scroll { amount: Int }\n' > "$root/packages/models/src/state.ins"
cat > "$root/apps/demo/main.ins" <<'INSTAR'
import models
type Kind { Scroll, Stop }
fn visible(v: Kind) -> Bool {
  if v == Scroll { let yes = true; yes } else { false }
}
fn inspect() -> Bool {
  match Scroll { Scroll => true, Stop => false }
}
fn main() -> Unit {
  assert(visible(Scroll) and inspect());
  let value = Scroll { amount: 3 };
  assert(value.amount == 3);
}
INSTAR
"$tool" check "$root"
"$tool" run "$root/apps/demo"
echo 'PASS deep module namespaces, final import ownership and record/variant disambiguation'

cat > "$work/transpiled.ins" <<'INSTAR'
import std::list
import std::text
fn main() -> Unit {
  let present: Option<Int> = Some(7);
  let absent: Option<Int> = None;
  assert(Option::map(present, |x| x + 1) == Some(8));
  assert(Option::and_then(present, |x| Some(x + 1)) == Some(8));
  assert(Option::map_or(present, 0, |x| x + 1) == 8);
  assert(absent.map_or(42, |_| 0) == 42);
  assert(Option::unwrap_or_else(absent, || 42) == 42);
  assert(present.unwrap_or_else(|| 0) == 7);
  let success: Result<Int, String> = Ok(1);
  let failure: Result<Int, String> = Err("bad");
  assert(Result::map(success, |x| x + 1) == Ok(2));
  assert(Result::map_err(failure, |x| x.len()) == Err(3));
  assert(List::map([1, 2], |x| x + 1) == [2, 3]);
  var total = 0;
  for byte in bytes("é") { total = total + byte; }
  for byte in bytes("") { total = total + byte; }
  assert(total == 364);
  assert(text::slice_utf8("x🌟y", 1, 5) == Some("🌟"));
  assert(text::slice_utf8("x🌟y", 2, 2) == None);
  assert(text::slice_utf8("x🌟y", 6, 6) == Some(""));
  assert(text::slice_utf8("x🌟y", 5, 4) == None);
  assert(text::slice_utf8("x🌟y", -1, 5) == None);
  assert(text::slice_utf8("x🌟y", 0, 7) == None);
}
INSTAR
"$tool" run "$work/transpiled.ins"
"$tool" build --target js "$work/transpiled.ins" -o "$work/transpiled.mjs"
. tests/node.sh
node_bin=$(find_node)
"$node_bin" "$work/transpiled.mjs"
echo 'PASS byte iteration, contextual closures and UTF-8 byte slices on native and JS'

{
    printf '%s\n' 'extern fn write4(a: String, b: String, c: String, d: String) -> Unit;' 'fn main() -> Unit {'
    i=0
    while [ "$i" -lt 400 ]; do
        printf '%s\n' '  write4("a", "b", "c", "d");'
        i=$((i + 1))
    done
    printf '}\n'
} > "$work/frame.ins"
"$tool" emit "$work/frame.ins" > "$work/frame.c"
"${CC:-cc}" -std=c11 -I. -O0 -Werror -Wframe-larger-than=49151 -c "$work/frame.c" -o "$work/frame.o"
echo 'PASS call-heavy emitted C frame below 48 KiB at -O0'
