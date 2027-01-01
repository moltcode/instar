#!/bin/sh
# SPDX-License-Identifier: MIT
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
fixtures="$root/libraries/packages/ex2ins/tests/fixtures"
tmp=$(mktemp -d "${TMPDIR:-/tmp}/ex2ins-test.XXXXXX")
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

export INSTAR_HOME="$root"
export EX2INS_SQLITE_DATABASE="$tmp/services.sqlite"
unset EX2INS_FIXTURE_MISSING
"$root/instar" pkg sync "$root/libraries/packages/ex2ins/cli"
"$root/instar" build "$root/libraries/packages/ex2ins/cli" -o "$tmp/ex2ins_cli"

for fixture in catalog services compatibility; do
  generated="$tmp/$fixture"
  "$tmp/ex2ins_cli" --dir "$fixtures/$fixture" --out "$generated" --report "$tmp/$fixture.json"
  grep -q '"diagnostics":\[\]' "$tmp/$fixture.json"
  mv "$generated" "$generated-moved"
  generated="$generated-moved"
  "$root/instar" check "$generated"
  mkdir "$generated/tests"
  cp "$fixtures/$fixture/round_trip.ins.fixture" "$generated/tests/round_trip.ins"
  "$root/instar" test "$generated"
done

cat > "$tmp/compatibility-moved/src/main.ins" <<'EOF'
import std::json
fn main() -> Unit
  let _ = compatibility_fail_with_cleanup(Text(args()[1]))
EOF
if "$root/instar" run "$tmp/compatibility-moved" -- "$tmp/cleanup" > "$tmp/failure.log" 2>&1; then
  echo 'expected the generated program to propagate the exception' >&2
  exit 1
fi
grep -Fq 'expected failure' "$tmp/failure.log"
test "$(cat "$tmp/cleanup")" = cleaned

"$tmp/ex2ins_cli" --dir "$fixtures/consumer" --dir "$fixtures/dependency" --out "$tmp/cross-app" --report "$tmp/cross-app.json"
grep -q '"diagnostics":\[\]' "$tmp/cross-app.json"
mkdir "$tmp/cross-app/tests"
cp "$fixtures/consumer/round_trip.ins.fixture" "$tmp/cross-app/tests/round_trip.ins"
"$root/instar" test "$tmp/cross-app"

LC_ALL= LC_CTYPE=C LANG=C elixir "$root/libraries/packages/ex2ins/cli/ex2ins_ast.exs" \
  "$fixtures/compatibility/lib/compatibility.ex" > "$tmp/unicode.ast.json"
grep -Fq 'café, 雪, 🦋' "$tmp/unicode.ast.json"
LC_ALL= LC_CTYPE=C LANG=C "$tmp/ex2ins_cli" --dir "$fixtures/compatibility" --out "$tmp/unicode"
grep -Fq 'café, 雪, 🦋' "$tmp/unicode/src/compatibility.ins"

elixir "$root/libraries/packages/ex2ins/cli/ex2ins_ast.exs" "$fixtures/catalog/lib/catalog/item.ex" > "$tmp/item.ast.json"
"$tmp/ex2ins_cli" --input "$tmp/item.ast.json" --out "$tmp/item.ins"
test -s "$tmp/item.ins"
