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
import std::http
import std::uuid
import std::ws

fn unused() -> String
  crypto::sha256_hex("unused")

fn unused_http() -> Result<HttpResp, String>
  http::get("https://localhost/")

fn main() -> Unit
  assert(uuid::is_valid(uuid::v4()))
  let headers: Map<String, String> = {}
  assert(ws::connect("invalid://localhost/", headers, 1000) == Err("URL must start with ws://"))
  assert(http::send_text(TcpConn { handle: 0 }, 200, "unused") == Err("invalid or closed socket handle"))
INS
./instar build "$work/core.ins" -o "$work/core"
"$work/core"
deps "$work/core" > "$work/core.deps"
if grep -q 'libsodium' "$work/core.deps"; then
    echo 'unexpected libsodium dependency for UUID and unused crypto' >&2
    exit 1
fi
if grep -Eq 'lib(ssl|crypto)[.]' "$work/core.deps"; then
    echo 'unexpected OpenSSL dependency for HTTP server, WebSocket and unused HTTP client' >&2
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

cat > "$work/http-client.ins" <<'INS'
import std::http

fn main() -> Unit
  assert(http::get("invalid://localhost/") == Err("URL must start with http:// or https://"))
INS
./instar build "$work/http-client.ins" -o "$work/http-client"
"$work/http-client"
deps "$work/http-client" > "$work/http-client.deps"
grep -q 'libssl[.]' "$work/http-client.deps"
grep -q 'libcrypto[.]' "$work/http-client.deps"
echo 'PASS native binaries link OpenSSL only for reachable HTTP client calls'
