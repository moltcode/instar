#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
tool="$PWD/instar"
work=$(mktemp -d "$PWD/bin/native-ffi.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
root="$work/work space"
app="$root/apps/reader"
wrapper="$root/packages/wrapper"
adapter="$work/adapter lib"
mkdir -p "$app/src" "$app/tests" "$wrapper/src" "$adapter/src" "$adapter/native headers"
cat > "$root/instar.toml" <<'TOML'
[dependencies]
adapter = { path = "../adapter lib" }
TOML
cat > "$adapter/instar.toml" <<'TOML'
[native]
sources = [
    "adapter.c", # common and target-specific settings combine
]
include_dirs = ["native headers"]
libs = ["m"]

[native.darwin]
sources = ["apple.m"]
frameworks = ["Foundation"]

[native.linux]
sources = ["linux.c"]
TOML
echo '#define OFFSET 2' > "$adapter/native headers/offset.h"
cat > "$adapter/src/bridge.ins" <<'INS'
pub extern fn convert(i: Int, f: Float, b: Bool, s: String, raw: Bytes, items: List<Int>, opt: Option<Int>, u: Unit) -> Result<Option<Int>, String>;
pub extern fn platform() -> Int;
pub extern fn callback(pid: Pid<Event>) -> Bool;
pub type Event
  NativeEvent(String)
  Read(Reply<String>)
INS
cat > "$adapter/adapter.c" <<'C'
#include "instar_ffi.h"
#include "offset.h"
#include <math.h>
#include <pthread.h>

V adapter_bridge_convert(int argc, V *args) {
    size_t text_len, byte_len;
    V item, opt;
    const char *text = instar_ffi_as_string(args[3], &text_len);
    const uint8_t *raw = instar_ffi_as_bytes(args[4], &byte_len);
    volatile double f = instar_ffi_as_float(args[1]);
    if (argc != 8 || f != 1.25 || !instar_ffi_as_bool(args[2]) ||
        text_len != 2 || memcmp(text, "hi", text_len) ||
        byte_len != 2 || memcmp(raw, "ok", byte_len) ||
        instar_ffi_list_len(args[5]) != 1 || !instar_ffi_list_get(args[5], 0, &item) ||
        !instar_ffi_as_some(args[6], &opt) || !instar_ffi_is_unit(args[7]))
        return instar_ffi_err(instar_ffi_string("bad input", 9));

    int64_t result = instar_ffi_as_int(args[0]) + instar_ffi_as_int(item) + instar_ffi_as_int(opt) +
                     (int64_t)floor(f) + OFFSET;
#ifdef NATIVE_PKG
    result += NATIVE_PKG;
#endif
    V slots[] = { instar_ffi_some(instar_ffi_int(result)) };
    LmFrame frame = {lm_top, slots, 1};
    lm_top = &frame;
    V out = instar_ffi_ok(slots[0]);
    lm_top = frame.prev;
    return out;
}

struct Callback {
    uint64_t pid;
    bool accepted;
};

static void *post(void *data) {
    struct Callback *cb = data;
    V text = instar_ffi_string("foreign callback", 16);
    LmFrame frame = {lm_top, &text, 1};
    lm_top = &frame;
    cb->accepted = instar_ffi_send_raw(cb->pid, tag("NativeEvent", 1, &text));
    lm_top = frame.prev;
    lm_thread_cleanup();
    return NULL;
}

V adapter_bridge_callback(int argc, V *args) {
    if (argc != 1 || instar_ffi_send_raw(0, instar_ffi_unit())) return instar_ffi_bool(false);
    struct Callback cb = {instar_ffi_pid(args[0]), false};
    pthread_t thread;
    if (pthread_create(&thread, NULL, post, &cb)) return instar_ffi_bool(false);
    pthread_join(thread, NULL);
    return instar_ffi_bool(cb.accepted);
}
C
cat > "$adapter/apple.m" <<'OBJC'
#import <Foundation/Foundation.h>
#include "instar_ffi.h"

V adapter_bridge_platform(int argc, V *args) {
    (void)argc; (void)args;
    @autoreleasepool {
        NSString *word = [[NSString alloc] initWithUTF8String:"native"];
        V result = instar_ffi_int((int64_t)[word length]);
        [word release];
        return result;
    }
}
OBJC
cat > "$adapter/linux.c" <<'C'
#include "instar_ffi.h"
V adapter_bridge_platform(int argc, V *args) {
    (void)argc; (void)args;
    return instar_ffi_int(6);
}
C
cat > "$wrapper/instar.toml" <<'TOML'
[native]
sources = ["adjust.c"]
TOML
cat > "$wrapper/adjust.c" <<'C'
#include "instar_ffi.h"
V wrapper_adjust(int argc, V *args) {
    return instar_ffi_int(instar_ffi_as_int(args[0]) + argc);
}
C
cat > "$wrapper/src/run.ins" <<'INS'
import adapter::bridge

pub extern fn adjust(value: Int) -> Int;

actor inbox(held: String) receives bridge::Event
  receive
    NativeEvent(message) => inbox(message)
    Read(r) =>
      reply(r, held)
      stop

pub fn callback_works() -> Bool
  let p = spawn inbox("")
  bridge::callback(p) and call(p, Read, 1s) == Ok("foreign callback")

pub fn total() -> Int
  match bridge::convert(20, 1.25, true, "hi", bytes("ok"), [10], Some(2), ())
    Ok(Some(n)) => adjust(n + bridge::platform())
    Ok(None) => panic("missing native result")
    Err(message) => panic(message)
INS
cat > "$app/src/main.ins" <<'INS'
import wrapper
fn main() -> Unit { print(wrapper::total()) }
INS
cat > "$app/tests/read.ins" <<'INS'
test native_roundtrip
  assert(wrapper::total() == 42)
  assert(wrapper::callback_works())
INS

"$tool" pkg sync "$root"
test_output=$("$tool" test "$root")
[ "$test_output" = 'PASS native_roundtrip' ]
[ "$("$tool" run "$root")" = 42 ]
"$tool" build "$app" -o "$work/program"
[ "$("$work/program")" = 42 ]

cat > "$work/trace-cc" <<'SH'
#!/bin/sh
for arg do
    if [ "$arg" = "-c" ]; then echo compiled >> "$NATIVE_TEST_TRACE"; fi
done
exec "$NATIVE_TEST_CC" "$@"
SH
chmod +x "$work/trace-cc"
export NATIVE_TEST_CC="${CC:-cc}" NATIVE_TEST_TRACE="$work/trace"
: > "$NATIVE_TEST_TRACE"
[ "$(CC="$work/trace-cc" "$tool" run "$app")" = 42 ]
[ "$(wc -l < "$NATIVE_TEST_TRACE" | tr -d ' ')" = 3 ]
: > "$NATIVE_TEST_TRACE"
[ "$(CC="$work/trace-cc" "$tool" run "$app")" = 42 ]
[ ! -s "$NATIVE_TEST_TRACE" ]
echo '#define OFFSET 3' > "$adapter/native headers/offset.h"
[ "$(CC="$work/trace-cc" "$tool" run "$app")" = 43 ]
[ "$(wc -l < "$NATIVE_TEST_TRACE" | tr -d ' ')" = 1 ]

reject() {
    message=$1
    shift
    if "$@" > "$work/out" 2> "$work/err"; then
        echo "unexpected success: $*" >&2
        exit 1
    fi
    grep -Fq -- "$message" "$work/err" || { cat "$work/err" >&2; exit 1; }
}
reject 'refusing to replace native source' "$tool" build "$app" -o "$adapter/adapter.c"
reject 'native manifest entries require a native target' "$tool" build "$app" --target js

cp "$adapter/instar.toml" "$work/valid.toml"
ln -s "$wrapper/adjust.c" "$adapter/outside.c"
printf '%s\n' '[native]' 'sources = ["outside.c"]' > "$adapter/instar.toml"
reject 'native path escapes the package' "$tool" run "$app"
printf '%s\n' '[native]' 'sources = ["src/../adapter.c"]' > "$adapter/instar.toml"
reject 'expected a package-relative native path without ..' "$tool" run "$app"
printf '%s\n' '[native]' 'libs = ["-Wl,anything"]' > "$adapter/instar.toml"
reject 'invalid native library, framework or pkg-config name' "$tool" run "$app"

{
    printf '%s\n' '[native]' 'pkg_config = ["instar-fixture"]'
    tail -n +2 "$work/valid.toml"
} > "$adapter/instar.toml"
mkdir "$work/pkg lib"
cat > "$work/instar-fixture.pc" <<'PC'
Name: Instar fixture
Description: Package flags fixture
Version: 1.0
Cflags: -DNATIVE_PKG=4
Libs: -L"${pcfiledir}/pkg lib"
PC
if command -v "${PKG_CONFIG:-pkg-config}" >/dev/null 2>&1; then
    [ "$(PKG_CONFIG_PATH="$work" "$tool" run "$app")" = 47 ]
fi
cat > "$work/invalid-pkg-config" <<'SH'
#!/bin/sh
[ "$#" = 2 ] && [ "$1" = '--cflags' ] && [ "$2" = instar-fixture ] || exit 1
printf '%s\n' '-Xclang'
SH
chmod +x "$work/invalid-pkg-config"
reject 'unsupported pkg-config flag' env PKG_CONFIG="$work/invalid-pkg-config" "$tool" run "$app"
echo 'PASS native package build, run, tests, callbacks, cache and validation'
