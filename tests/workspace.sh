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
