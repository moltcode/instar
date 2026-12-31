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
import std::compress
import std::crypto
import std::http
import std::net
import std::pg
import std::rand
import std::uuid
import std::ws

fn unused() -> String
  crypto::sha256_hex("unused")

fn unused_http() -> Result<HttpResp, String>
  http::get("https://localhost/")

fn unused_tls() -> Result<TcpListener, String>
  http::serve_tls("127.0.0.1", 0, "unused.pem", "unused.key", |conn, req| ())

fn unused_compression() -> Result<Bytes, String>
  compress::gzip(bytes("unused"))

fn unused_pg() -> Result<pg::Conn, String>
  pg::connect("invalid://localhost/")

fn main() -> Unit
  assert(uuid::is_valid(uuid::v4()))
  assert(instar_ws_accept(0, "dGhlIHNhbXBsZSBub25jZQ==") == Err("cannot upgrade this HTTP connection"))
  assert(http::send_text(TcpConn { handle: 0 }, 200, "unused") == Err("invalid or closed socket handle"))
  match http::serve("127.0.0.1", 0, |conn, req| ())
    Ok(listener) => assert(http::shutdown(listener, 1000) == Ok(()))
    Err(error) => panic(error)
  assert(rand::int(1, 2) == Ok(1))
INS
./instar build "$work/core.ins" -o "$work/core"
"$work/core"
deps "$work/core" > "$work/core.deps"
if grep -Eq 'libsodium|libz\.' "$work/core.deps"; then
    echo 'unexpected native dependency for unused crypto or compression' >&2
    exit 1
fi
if grep -Eq 'lib(ssl|crypto)[.]' "$work/core.deps"; then
    echo 'unexpected OpenSSL dependency for plain HTTP server, WebSocket and unused TLS' >&2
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
if grep -Eq 'lib(ssl|crypto)[.]' "$work/crypto.deps"; then
    echo 'unexpected OpenSSL dependency for SHA-256' >&2
    exit 1
fi
echo 'PASS native binaries link libsodium only for reachable crypto'
./instar test tests/aes256_gcm.ins
echo 'PASS standalone AES-256-GCM links OpenSSL'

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

cat > "$work/tls-server.ins" <<'INS'
import std::http

fn main() -> Unit
  assert(http::serve_tls("127.0.0.1", 0, "", "", |conn, req| ()) == Err("could not load TLS certificate chain"))
INS
./instar build "$work/tls-server.ins" -o "$work/tls-server"
"$work/tls-server"
deps "$work/tls-server" > "$work/tls-server.deps"
grep -q 'libssl[.]' "$work/tls-server.deps"
grep -q 'libcrypto[.]' "$work/tls-server.deps"
echo 'PASS native binaries link OpenSSL for reachable TLS servers'

cat > "$work/ws-client.ins" <<'INS'
import std::ws

fn main() -> Unit
  let headers: Map<String, String> = {}
  assert(ws::connect("invalid://localhost/", headers, 1000) == Err("URL must start with ws://"))
INS
./instar build "$work/ws-client.ins" -o "$work/ws-client"
"$work/ws-client"
deps "$work/ws-client" > "$work/ws-client.deps"
grep -q 'libssl[.]' "$work/ws-client.deps"
echo 'PASS WebSocket clients link OpenSSL for wss://'

cat > "$work/compress.ins" <<'INS'
import std::compress

fn main() -> Unit
  match compress::gzip(bytes("wave 1"))
    Ok(data) => assert(compress::gunzip(data, 6) == Ok(bytes("wave 1")))
    Err(error) => panic(error)
INS
./instar build "$work/compress.ins" -o "$work/compress"
"$work/compress"
deps "$work/compress" > "$work/compress.deps"
grep -Eq 'libz\.' "$work/compress.deps"
if grep -Eq 'libsodium|lib(ssl|crypto)[.]' "$work/compress.deps"; then
    echo 'unexpected crypto or TLS dependency for compression' >&2
    exit 1
fi
echo 'PASS native binaries link zlib only for reachable compression'

cat > "$work/args.ins" <<'INS'
import std::args

fn main() -> Unit
  let command = args::Command { name: "cli", summary: "", flags: ["--on"], options: [], positionals: "[args...]", commands: [] }
  match args::parse(command)
    Ok(ArgsParsed(parsed)) =>
      assert(parsed.flags == {"--on": true})
      assert(parsed.positionals == ["--help"])
    Ok(ArgsHelp(help)) => print(help)
    Err(error) => panic(error)
INS
./instar build "$work/args.ins" -o "$work/args"
"$work/args" --on -- --help
"$work/args" --help > "$work/args.help"
grep -Fq 'Usage: cli [options] [args...]' "$work/args.help"
echo 'PASS std::args reads native argv and generates help'

deps "$work/args" > "$work/args.deps"
for program in core crypto http-client ws-client compress args; do
    if grep -Eq 'libicu(core|uc|data|i18n)[.]' "$work/$program.deps"; then
        echo "unexpected ICU dependency for $program" >&2
        exit 1
    fi
done

cat > "$work/pg.ins" <<'INS'
import std::pg

fn main() -> Unit
  match pg::connect("invalid://localhost/")
    Err(error) => assert(error == "expected a postgres:// URL")
    Ok(_) => panic("invalid PostgreSQL URL was accepted")
INS
./instar build "$work/pg.ins" -o "$work/pg"
"$work/pg"
deps "$work/pg" > "$work/pg.deps"
grep -Eq 'libicu(core|uc)[.]' "$work/pg.deps"
echo 'PASS native binaries link ICU only for reachable PostgreSQL calls'
