#!/bin/sh
set -eu
cd "$(dirname "$0")/.."

case "$(uname -s)" in
    Linux) deps() { ldd "$1"; } ;;
    Darwin) deps() { otool -L "$1"; } ;;
    *) exit 0 ;;
esac

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT HUP INT TERM

cat > "$work/core.ins" <<'INS'
import std::crypto
import std::uuid

fn unused() -> String
  crypto::sha256_hex("unused")

fn main() -> Unit
  assert(uuid::is_valid(uuid::v4()))
INS
./instar build "$work/core.ins" -o "$work/core"
"$work/core"
deps "$work/core" > "$work/core.deps"
if grep -q 'libsodium' "$work/core.deps"; then
    echo 'unexpected libsodium dependency for UUID and unused crypto' >&2
    exit 1
fi

cat > "$work/crypto.ins" <<'INS'
import std::crypto

fn main() -> Unit
  assert(crypto::sha256_hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")
INS
./instar build "$work/crypto.ins" -o "$work/crypto"
"$work/crypto"
deps "$work/crypto" > "$work/crypto.deps"
grep -q 'libsodium' "$work/crypto.deps"
echo 'PASS native binaries link libsodium only for reachable crypto'
