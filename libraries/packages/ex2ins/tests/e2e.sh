#!/bin/sh
# SPDX-License-Identifier: MIT
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
fixtures="$root/libraries/packages/ex2ins/tests/fixtures"
tmp=$(mktemp -d "${TMPDIR:-/tmp}/ex2ins-test.XXXXXX")
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

export INSTAR_HOME="$root"
export EX2INS_SQLITE_DATABASE="$tmp/services.sqlite"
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

elixir "$root/libraries/packages/ex2ins/cli/ex2ins_ast.exs" "$fixtures/catalog/lib/catalog/item.ex" > "$tmp/item.ast.json"
"$tmp/ex2ins_cli" --input "$tmp/item.ast.json" --out "$tmp/item.ins"
test -s "$tmp/item.ins"
