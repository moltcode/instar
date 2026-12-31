#!/bin/sh
set -eu
tool="$PWD/instar"
work=$(mktemp -d bin/manifest.XXXXXXXX)
trap 'rm -rf "$work"' EXIT
trap 'exit 1' INT TERM HUP
work=$(cd "$work" && pwd -P)
repo="$work/upstream git"
root="$work/project"
local_dep="$work/path library"
mkdir -p "$repo/src" "$root/apps/reader/src" "$local_dep/src"

git -C "$repo" init -q -b main
echo 'pub fn first() -> Int { 40 }' > "$repo/src/lib.ins"
git -C "$repo" add src/lib.ins
git -C "$repo" -c user.name=Fixture -c user.email=fixture@example.invalid commit -qm first
first=$(git -C "$repo" rev-parse HEAD)
transitive="$work/transitive"
mkdir -p "$transitive/src"
echo 'pub fn answer() -> Int { 2 }' > "$transitive/src/value.ins"
cat > "$local_dep/instar.toml" <<'EOF_MANIFEST'
[dependencies]
transitive = { path = "../transitive" }
EOF_MANIFEST
cat > "$local_dep/src/lib.ins" <<'INSTAR'
import transitive::value
pub fn value() -> Int { transitive::value::answer() }
INSTAR
cat > "$root/instar.toml" <<EOF_MANIFEST
# Both kinds of dependency are declared at the workspace root.
[package]
name = "reader"
version = '0.1.0'
[dependencies]
local_lib = { path = '../path library' } # quoted whitespace
remote_lib = { git = "../upstream git", rev = "refs/heads/main" }
EOF_MANIFEST
cat > "$root/apps/reader/src/main.ins" <<'INSTAR'
import local_lib
import remote_lib
fn main() -> Unit { print(remote_lib::first() + local_lib::value()) }
INSTAR

if "$tool" check "$root" 2> "$work/unsynced"; then exit 1; fi
grep -q 'needs instar pkg sync' "$work/unsynced"
(cd "$root/apps/reader/src" && "$tool" pkg sync)
grep -Fq "rev = \"$first\"" "$root/instar.lock"
[ -L "$root/.instar/deps"/local_lib-local-* ]
[ "$(git -C "$root/.instar/deps/remote_lib-$first" rev-parse HEAD)" = "$first" ]
"$tool" deps "$root" | grep -Fxq 'reader -> remote_lib'
(cd "$root" && "$tool" api local_lib) | grep -Fxq 'fn local_lib::value() -> Int'
[ "$("$tool" run "$root")" = 42 ]
"$tool" deps "$root" | grep -Fxq 'local_lib -> transitive::value'
[ ! -e "$local_dep/instar.lock" ]
if grep -q transitive "$root/instar.lock"; then exit 1; fi

cp "$root/instar.lock" "$work/first.lock"
echo 'pub fn first() -> Int { 70 }' > "$repo/src/lib.ins"
git -C "$repo" add src/lib.ins
git -C "$repo" -c user.name=Fixture -c user.email=fixture@example.invalid commit -qm second
second=$(git -C "$repo" rev-parse HEAD)
rm -rf "$root/.instar"
"$tool" pkg sync "$root"
cmp "$root/instar.lock" "$work/first.lock"
[ "$("$tool" run "$root")" = 42 ]

python3 - "$root/instar.toml" "$second" <<'PY'
from pathlib import Path
import sys
file = Path(sys.argv[1])
file.write_text(file.read_text().replace("refs/heads/main", sys.argv[2]))
PY
"$tool" pkg sync "$root"
grep -Fq "rev = \"$second\"" "$root/instar.lock"
[ "$("$tool" run "$root")" = 72 ]
cp "$root/instar.lock" "$work/last.lock"

cp "$root/instar.toml" "$work/last.toml"
echo 'z_missing = { git = "../no-such-repo", rev = "refs/heads/main" }' >> "$root/instar.toml"
if "$tool" pkg sync "$root" 2> "$work/bad"; then exit 1; fi
grep -q 'could not sync dependency z_missing' "$work/bad"
cmp "$root/instar.lock" "$work/last.lock"
cp "$work/last.toml" "$root/instar.toml"
echo 'remote_lib = { path = "../path library" }' >> "$root/instar.toml"
if "$tool" pkg sync "$root" 2> "$work/bad"; then exit 1; fi
grep -q 'repeated dependency name' "$work/bad"
cmp "$root/instar.lock" "$work/last.lock"

mkdir "$work/plain"
echo 'fn main() -> Unit { print(7) }' > "$work/plain/main.ins"
[ "$("$tool" run "$work/plain")" = 7 ]
[ ! -e "$work/plain/.instar" ]
echo 'PASS optional package manifest, transitive path imports, pinned Git cache and lock stability'
