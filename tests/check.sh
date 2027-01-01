#!/bin/sh
set -eu
work=$(mktemp -d bin/check.XXXXXXXX)
trap 'rm -rf "$work"' EXIT
trap 'exit 1' INT TERM HUP

if INSTAR_COMPILER_HEAP_LIMIT_MB=1 bin/instarc tool bin/compiler.ins > /dev/null 2> "$work/heap.stderr"; then
    echo 'the compiler unexpectedly fit in a 1 MiB heap' >&2
    exit 1
fi
grep -Eq 'L002 compiler (memory|buffer) limit exceeded' "$work/heap.stderr"
INSTAR_COMPILER_HEAP_LIMIT_MB=invalid bin/instarc tool bin/compiler.ins > "$work/heap.c"
cmp bin/stage3.c "$work/heap.c"

# The tested compiler must reproduce the trusted seed-built compiler's output.
for sample in examples/*.ins tests/*.ins; do
    bin/stage1 check "$sample"
    ./instar check "$sample"
    case "$sample" in
        examples/*) cmd=emit ;;
        tests/*) cmd=test ;;
    esac
    bin/stage1 "$cmd" "$sample" > "$work/first.c"
    bin/instarc "$cmd" "$sample" > "$work/second.c"
    cmp "$work/first.c" "$work/second.c"
done
./instar run examples/mailbox.ins
[ "$(./instar run examples/search.ins)" = '{"total":2,"projects":[{"id":"one","name":"Instar Runtime","hidden":false}]}' ]
./instar build examples/mailbox.ins --release -o "$work/stand alone"
"$work/stand alone"
[ "$(./instar run examples/counter.ins)" = 'Ok(7)' ]
./instar test tests/vec_text_builder.ins
./instar test tests/html.ins
./instar test tests/web.ins
./instar test tests/live.ins
./instar test tests/operability.ins
cat tests/operability.ins > "$work/operability.ins"
printf '\nfn main() -> Unit { operability_fixture() }\n' >> "$work/operability.ins"
./instar build "$work/operability.ins" -o "$work/operability"
python3 tests/https_fixture.py --operability "$work/operability"
./instar fmt --check stdlib/log.ins stdlib/metrics.ins tests/operability.ins
./instar fmt --check stdlib/live.ins tests/live.ins
./instar build tests/web.ins -o "$work/web-drain"
python3 tests/https_fixture.py --drain "$work/web-drain"
./instar fmt --check stdlib/web.ins tests/web.ins
./instar fmt --check stdlib/html.ins tests/html.ins
./instar test tests/methods.ins
./instar test tests/tuples.ins
./instar fmt tests/tuples.ins > "$work/tuples.ins"
./instar fmt --check "$work/tuples.ins"
grep -qF 'assert(nested.0.1.0 == 7)' "$work/tuples.ins"
grep -qF 'let ((word, (_, fraction)), flag,) = nested' "$work/tuples.ins"
grep -qF 'let small: Map<(Int, Int), String>' "$work/tuples.ins"
./instar test "$work/tuples.ins"
./instar api "$work/tuples.ins" > "$work/tuples.api"
grep -qF 'actor tuple_mailbox(owner: Pid<TupleAck>) receives (Bool, (String, List<Int>))' "$work/tuples.api"
printf '%s\n' 'fn main() -> Unit { print((1, (true, "pair"))) }' > "$work/tuple-display.ins"
[ "$(./instar run "$work/tuple-display.ins")" = '(1, (true, pair))' ]
./instar fmt tests/methods.ins > "$work/methods.ins"
./instar fmt --check "$work/methods.ins"
./instar test "$work/methods.ins"
./instar api "$work/methods.ins" > "$work/methods.api"
grep -qF 'fn shapes::Corner<T>::decode<U>(self: shapes::Corner<T>) -> Result<U, String>' "$work/methods.api"
[ "$(./instar find --kind fn 'shapes::Corner::decode' "$work/methods.ins" | wc -l | tr -d ' ')" = 1 ]
./instar test
# A different filter must use the very same compiled suite. Hold a link to
# prevent inode reuse even if the driver unlinks and rebuilds the program.
ln bin/cache-test/program "$work/suite"
[ "$(./instar test --filter selective)" = 'PASS selective' ]
[ "$(./instar test --filter capture)" = 'PASS capture' ]
if ./instar test --json --filter no_such_test >"$work/none" 2>"$work/no-match"; then exit 1; fi
[ ! -s "$work/none" ]
grep -q '"code":"L003","message":"no matching tests"' "$work/no-match"
[ "$work/suite" -ef bin/cache-test/program ]
./instar test --release
[ "$(./instar test --release --filter selective)" = 'PASS selective' ]
echo 'PASS filter changes reuse the compiled suite'
echo 'PASS bootstrap equivalence, native examples, debug and optimized tests'

# The first body to request a wrapper or recursive layout may itself be dead.
cat > "$work/reach.ins" <<'EOF'
import std::json
struct Node { label: String, next: Option<Node> }
extern fn unlinked() -> Unit;
fn label() -> String { "shared" }
fn unused() -> Unit {
  let f: fn() -> String = label;
  let item = Node { next: None, label: f() };
  let _ = json::from(item);
  let _ = "unused_marker";
  unlinked();
}
fn reachable() -> Unit {
  let f: fn() -> String = label;
  let item = Node { next: None, label: f() };
  assert(json::into<Node>(json::from(item)) == Ok(item));
}
fn main() -> Unit { reachable(); }
test roots { reachable(); }
EOF
./instar emit "$work/reach.ins" > "$work/reach.c"
if grep -Eq 'L_unused|L_roots|unused_marker|unlinked' "$work/reach.c"; then
    echo 'unreachable definitions remain in emitted C' >&2
    exit 1
fi
./instar run "$work/reach.ins"
sed 's/^fn main().*/fn main() -> Unit { unlinked(); }/' "$work/reach.ins" > "$work/test-reach.ins"
[ "$(./instar test "$work/test-reach.ins")" = 'PASS roots' ]
printf '%s\n' 'fn invalid_but_unused() -> Int { "wrong" }' >> "$work/reach.ins"
for cmd in check emit; do
    if ./instar "$cmd" --json "$work/reach.ins" > /dev/null 2> "$work/$cmd-error"; then
        echo "$cmd accepted an invalid unreachable function" >&2
        exit 1
    fi
    grep -Fq '"code":"L100"' "$work/$cmd-error"
done
cmp "$work/check-error" "$work/emit-error"
echo 'PASS native output follows entry points and checks unreachable bodies'

# The compiler turns a library name straight into a C function, so each name it accepts needs one.
# It compiles assert, List::at, Json::from and Json::params itself.
{
    echo '#include "runtime/rt.h"'
    echo 'void *const all[] = {'
    {
        awk '/if mode\(\)=="tool" \{$/ { skip = 1 } /^  };/ { skip = 0 }
             !skip && match($0, /api\(s,"[^"]+"/) { print substr($0, RSTART + 7, RLENGTH - 8) }' stdlib/prelude.ins |
            grep -Ev '^(assert|List::at|Json::from|Json::params)$' | sed 's/::/_/'
        printf '%s\n' self monitor trap_exit Table_len Table_get Table_put Registry_lookup \
            List_get List_push List_contains List_find List_filter List_any List_all \
            Map_get Map_contains Bytes_get String_contains String_find
    } | tee "$work/names" | sed 's/.*/(void *)B_&,/'
    echo '}; int main(void) { return all[0] == 0; }'
} > "$work/names.c"
[ "$(wc -l < "$work/names")" -gt 80 ]
platform_libs=
if [ "$(uname -s)" = Linux ]; then platform_libs='-lm -lutil'; fi
sh sqlite-cc.sh --link ${CC:-cc} -std=c11 -I. "$work/names.c" value.o runtime/libinstarrt.a -lpthread $platform_libs -o "$work/all-names"
"$work/all-names"
echo 'PASS every library name has a C function'

# A scalar-only verb loop has no V boundary, so boxing would add calls in debug builds.
cat > "$work/scalar-loop.ins" <<'EOF'
fn main() -> Unit
  var sum = 0
  4.times
    if not (it < 0)
      sum = sum + (it * 3) % 7
  let result = if sum > 0 { sum } else { 0 }
  assert(result == 11 and 5.sum { it } == 10 and nonpreemptive { -2.0 + 1.0 == -1.0 && 4ms > 3ms })
EOF
./instar emit "$work/scalar-loop.ins" > "$work/scalar-loop.c"
if grep -En '(^|[^[:alnum:]_])v[ibfd]\(' "$work/scalar-loop.c"; then
    echo 'unexpected boxing in scalar-only code' >&2
    exit 1
fi
./instar run "$work/scalar-loop.ins"
echo 'PASS scalar loops emit native arithmetic, copies and conditions'

# A function that only reads and counts costs its caller one step, so it neither polls nor links a
# frame. One that allocates, or recurses other than as its last step, still does both.
cat > "$work/quiet.ins" <<'EOF2'
import std::list
fn near(xs: List<Int>, i: Int) -> Int { xs.at(i) + xs.at(i + 1) }
fn total(xs: List<Int>) -> Int { (xs.len() - 1).sum { near(xs, it) } }
fn pair(xs: List<Int>) -> List<Int> { [near(xs, 0)] }
fn depth(xs: List<Int>, n: Int) -> Int { if n == 0 { near(xs, 0) } else { 1 + depth(xs, n - 1) } }
fn pick(xs: List<Int>) -> Option<Int> { xs.find { it > 1 } }
fn kind(xs: List<Int>) -> Allocator { if near(xs, 0) > 3 { Arena } else { Heap } }
fn main() -> Unit { assert(total([1, 2, 3]) == 8 and pair([4, 5]) == [9] and depth([1, 1], 5) == 7 and pick([1, 2]) == Some(2) and kind([1, 1]) == Heap); }
EOF2
./instar emit "$work/quiet.ins" > "$work/quiet.c"
if grep -E '^(V|void) [LS]_' "$work/quiet.c"; then echo 'the C compiler cannot build these into their callers' >&2; exit 1; fi
body() { sed -n "/^LM_PRIVATE V L_$1(V \*env/,/^return/p" "$work/quiet.c"; }
for name in near total kind; do
    body "$name" | grep -q '^return'
    if body "$name" | grep -q 'lm_poll()'; then echo "$name polls on every call" >&2; exit 1; fi
done
if body near | grep -q 'lm_top'; then echo 'near links a frame it does not need' >&2; exit 1; fi
for name in pair depth pick; do
    body "$name" | grep -q 'lm_poll()' && body "$name" | grep -q 'lm_top=&fr'
done
./instar run "$work/quiet.ins"
echo 'PASS only functions that allocate, recurse or run long poll on entry'

# Comparing values can take long enough to give other actors a turn. Inside the mailbox scan it may
# not: a sender could drop the message that the guard is looking at.
cat > "$work/guard.ins" <<'EOF'
type Msg { Item(List<String>), Other }
actor waiting(want: List<String>) receives Msg {
  receive {
    Item(got) if got == want => { stop },
    _ => { if want != ["a"] { waiting(["a"]) } else { waiting(["b"]) } },
  }
}
fn main() -> Unit { let _ = spawn waiting(["b"]); () }
EOF
./instar emit "$work/guard.ins" > "$work/guard.c"
test "$(grep -c 'op("==",' "$work/guard.c")" = 1
test "$(grep -c '!lm_same(' "$work/guard.c")" = 1
echo 'PASS comparisons take turns, except in a receive guard'

# The mailbox scan tries a guard on every message that waits, so it must not copy the rest of one.
cat > "$work/rest.ins" <<'EOF'
type Msg { Items(List<Int>), Cmd(String) }
actor waiting() receives Msg {
  receive {
    Items([_, ..rest]) if rest.len() == 2 => waiting(),
    Cmd("--" + name) if name == "stop" => stop,
    _ => defer,
  }
}
fn main() -> Unit { let _ = spawn waiting(); () }
EOF
./instar emit "$work/rest.ins" > "$work/rest.c"
test "$(grep -c 'lm_list_from(\|lm_text_from(' "$work/rest.c")" = 2
if sed -n '/^static int choose_/,/^return -1/p' "$work/rest.c" | grep 'lm_list_from(\|lm_text_from('; then
    echo 'the mailbox scan copies part of a message' >&2
    exit 1
fi
echo 'PASS a receive copies the rest of a message only once it takes it'

# Large list literals are filled in place. Many small list literals can
# share one argument array even in a debug build.
literals() { # COUNT ITEMS: a program with COUNT list literals of ITEMS items each
    awk -v count="$1" -v items="$2" 'BEGIN {
        list = "x"; for (i = 1; i < items; i++) list = list ", x"
        print "type Msg { Go(Reply<Int>) }"
        print "fn big(x: Int) -> Int"
        for (i = 0; i < count; i++) print "  let a" i " = [" list "]"
        print "  a0.len()"
        print "actor worker() receives Msg { receive { Go(r) => { reply(r, big(1)); stop } } }"
        print "fn main() -> Unit { print(call(spawn worker(), Go, 5s)); }"
    }'
}
literals 1 2048 > "$work/literal.ins"
[ "$(./instar run "$work/literal.ins")" = 'Ok(2048)' ]
[ "$(./instar run "$work/literal.ins" --release)" = 'Ok(2048)' ]
literals 1 2049 > "$work/literal.ins"
if ./instar check "$work/literal.ins" 2>"$work/error"; then echo 'accepted a list of 2049 items' >&2; exit 1; fi
grep -q 'L003 split this list' "$work/error"
literals 1000 16 > "$work/literal.ins"
[ "$(./instar run "$work/literal.ins")" = 'Ok(16)' ]
[ "$(./instar run "$work/literal.ins" --release)" = 'Ok(16)' ]
# An adapter built with generated C still has to meet the same stack budget.
cat > "$work/oversized.ins" <<'INSTAR'
extern fn oversized() -> Unit;
fn main() -> Unit { oversized(); }
INSTAR
cat > "$work/oversized.c" <<'C'
#include "entry.h"
V oversized(int count, V *args) {
    (void)count;
    (void)args;
    volatile char frame[64 * 1024];
    for (size_t i = 0; i < sizeof frame; i++) frame[i] = 0;
    return vi(frame[0]);
}
C
for mode in '' --release; do
    if ./instar run "$work/oversized.ins" --link "$work/oversized.c" $mode 2>"$work/error"; then
        echo 'accepted an oversized native frame' >&2
        exit 1
    fi
    grep -Eq 'stack frame size .*oversized|the frame size of .* is larger than 49152 bytes' "$work/error"
done
# A release build puts a function into its only caller. Their frames together must not go over the
# limit when each of them is small.
awk 'BEGIN {
    for (i = 0; i < 100; i++) {
        print "fn f" i "(x: Int) -> Int"
        for (k = 0; k < 6; k++) print "  let a" k " = [x, " k "]"
        print "  a0.len() + a1.len() + a2.len() + a3.len() + a4.len() + a5.len()" (i < 99 ? " + f" i + 1 "(x)" : "")
    }
    print "fn main() -> Unit { print(f0(1)); }"
}' > "$work/chain.ins"
[ "$(./instar run "$work/chain.ins" --release)" = 1200 ]
echo 'PASS argument-array reuse and native stack-frame limits'

reject() {
    printf '%s\n' "$2" > "$work/bad.ins"
    if ./instar check --json "$work/bad.ins" 2>"$work/error"; then
        printf 'accepted invalid source: %s\n' "$2" >&2; exit 1
    fi
    if ! grep -q "\"code\":\"$1\"" "$work/error" || ! grep -q '"start":' "$work/error"; then
        cat "$work/error" >&2; exit 1
    fi
}
reject L001 'fn main() -> Unit { let p = spawn(a()); }'
reject L003 'fn bad() -> (Int,) { (1,) }'
reject L003 'fn main() -> Unit { let _ = (1,) }'
reject L003 'fn main() -> Unit { let _ = (1, 2, 3, 4, 5, 6, 7, 8, 9) }'
reject L003 'fn bad(t: Tuple<Int>) -> Int { 1 }'
reject L003 'fn bad(t: (Int, Bool)) -> Int { t.2 }'
reject L003 'fn bad(t: (Int, Bool)) -> Int { t.01 }'
reject L003 'fn bad(t: (Int, Bool)) -> Int { t.0.0 }'
reject L003 'fn bad(t: List<Int>) -> Int { t.0 }'
reject L003 'fn main() -> Unit { let (x, _) = 1 }'
reject L003 'fn main() -> Unit { let (x, x) = (1, 2) }'
reject L003 'fn main() -> Unit { let (x, (_, _)) = (1, 2) }'
reject L003 'fn main() -> Unit { let (x, _, _) = (1, 2) }'
reject L100 'fn bad() -> (Int, Bool) { (1, "wrong") }'
reject L104 'fn bad(t: (Bool, Bool)) -> Int match t {(false, _) => 1, (_, false) => 2}'
reject L104 'fn bad(t: (Bool, Bool)) -> Int match t {(false, _) => 1, (true, _) if true => 2}'
reject L104 'actor bad() receives (Bool, Int) { receive { (true, _) => stop } }'
reject L102 'type Req { Read((Bool, Int), Reply<Int>) } actor bad() receives Req { receive { Read((true, _), r) => { reply(r, 1); stop }, _ => stop } }'
reject L003 'fn bad(t: (Int, Int)) -> Int match t {(x, _, _) => x}'
reject L003 'fn bad(t: (Int, Int)) -> Int match t {(x,) => x}'
reject L003 'fn bad(t: Map<(Float, Int), String>) -> Int { 0 }'

# An error uses the words of the source. In indented code nobody typed a brace or a semicolon.
says() { # CODE MESSAGE SOURCE: the source is refused with exactly this message
    reject "$1" "$3"
    ./instar check "$work/bad.ins" 2>&1 | grep -qF "$1 $2" || { ./instar check "$work/bad.ins" >&2; exit 1; }
}
nl='
'
main="fn main() -> Unit$nl "
says L003 'main needs a return type, such as -> Unit, found a deeper line' "fn main()$nl  print(1)"
says L003 'add needs a return type, such as -> Unit, found a deeper line' "service bank(n: Int)$nl  call add(x: Int)$nl    n + x"
says L003 "expected '=', found the end of the line" "$main let x$nl  print(2)"
says L003 "expected the end of the line or ';', found '2'" "$main let x = 1 2"
says L003 "expected a deeper line or '{', found the end of the line" "$main if true$nl  print(2)"
says L003 "'(' is never closed" "$main print(max(1, 2)$nl  print(2)"
# Whatever is only an import short says which one.
says L003 'unknown method split on String, add import std::text' "$main print(\"a,b\".split(\",\"))"
says L003 'unknown method keys on Map<String,Int>, add import std::map' "$main print({ \"a\": 1 }.keys())"
says L003 'unknown function or method text::trim, add import std::text' "$main print(text::trim(\" a \"))"
says L003 'unknown name text::trim, add import std::text' "import std::list$nl${main} print([\" a \"].map(text::trim))"
says L003 'unknown type Json, add import std::json' "fn f(j: Json) -> Int$nl  1"
says L003 'unknown method splat on String' "$main print(\"a\".splat())"
if ./instar check "$work/bad.ins" 2>&1 | grep -q import; then echo 'no import has splat' >&2; exit 1; fi
says L003 'unknown struct or union Missing' 'fn Missing::get(self) -> Int { 0 }'
says L003 'self must have receiver type Point' 'struct Point { x: Int } fn Point::area(self: Int) -> Int { self }'
says L003 'duplicate type name T' 'struct Box<T> { x: T } fn Box<T>::get<T>(self) -> T { self.x }'
says L003 'wrong number of type arguments for Box' 'struct Box<T> { x: T } fn Box::get(self) -> Int { 0 }'
says L003 'wrong number of type arguments for Box::map' 'struct Box<T> { x: T } fn Box<T>::map<U>(self, x: U) -> U { x } fn main() -> Unit { let b = Box { x: 0 }; print(b.map<Int, String>(1)); }'
says L003 'unknown method origin on Point' 'struct Point { x: Int } fn Point::origin() -> Point { Point { x: 0 } } fn main() -> Unit { Point::origin().origin(); }'
# Braces in text hold code. Anything else in them is refused and never printed.
says L003 '{x: 3} is not one expression, write {{ and }} for braces in text' "$main let x = 1$nl  print(\"{x: 3}\")"
says L003 '{x:.1f} is not one expression' "$main let x = 1.5$nl  print(\"{x:.1f}\")"
says L003 'unknown name y, write {{ and }} for braces in text' "$main print(\"{y}\")"
says L003 'interpolation needs text or a scalar, {xs} is List<Int>' "$main let xs = [1]$nl  print(\"{xs}\")"
says L003 'a pattern cannot build text, write {{ and }} for braces' "fn f(x: String) -> Int match x$nl  \"{x}\" => 1$nl  _ => 0"
says L003 'a receive guard cannot build text' 'type Msg { Hi(String) } actor a(n: String) receives Msg { receive { Hi(x) if x == "{n}" => stop, _ => a(n) } } fn main() -> Unit { let _ = spawn a(""); () }'
# The use of a binding settles its type, or nothing does.
says L105 'cannot infer Map<_,_>, add a complete type annotation' "$main let x = {}$nl  print(1)"
says L105 'cannot infer List<_>, add a complete type annotation' "$main var x = []$nl  print(x)"
says L100 'expected Int, found String' "$main var x = {}$nl  x = x.insert(\"a\", 1)$nl  x = x.insert(\"b\", \"c\")"
says L003 'cannot compare or hash Float' "$main var x = {}$nl  x = x.insert(1.5, 2)"
echo 'PASS errors name what the writer typed and what is missing'
reject L002 'fn main() -> Unit { print(9223372036854775808); }'
reject L002 'fn main() -> Unit { print("\ud800"); }'
reject L003 'type Bad { Undefined(Nonsense) }'
reject L003 'struct Key { f: Float } fn x(m: Map<Key, Int>) -> Unit {}'
says L003 'cannot compare or hash Buffer' 'import std::vec; fn main() -> Unit { let _ = {vec::from_list([1]): 2}; }'
says L003 'cannot compare or hash Buffer' 'import std::text; struct Key { b: TextBuilder } fn main() -> Unit { let _ = {Key { b: text::builder() }: 2}; }'
reject L100 'import std::vec; fn main() -> Unit { let v = vec::new<Int>(); v.push("wrong"); }'
reject L003 'fn main() -> Unit { let v = 2; v = 3; }'
says L003 'add a function type annotation to this closure' 'fn main() -> Unit { let f = |x| x; }'
says L003 'expected 2 closure parameters' 'fn main() -> Unit { let f: fn(Int, Int) -> Int = |x| x; }'
says L100 'expected Int, found String' 'fn main() -> Unit { let f: fn(Int) -> Int = |x| text(x); }'
says L003 'duplicate field x' 'fn duplicate(x: Int, x: String) -> Unit {}'
says L003 'duplicate function repeated' 'fn repeated() -> Unit {} fn repeated() -> Unit {}'
says L003 'duplicate binding x' 'fn main() -> Unit { let f: fn(Int, Int) -> Int = |x, x| x; }'
says L003 'duplicate binding x' 'fn main() -> Unit { let (x, (x, y)) = (1, (2, 3)); }'
says L003 'assignment requires a local var' 'fn main() -> Unit { var x = 1; let x = text(x); x = "wrong"; }'
says L003 'cannot order Map' 'fn main() -> Unit { let _ = [1].sort(|x| {"value": x}); }'
reject L003 'fn main() -> Unit { assert(0 < 1 < 2); }'
reject L003 'fn main() -> Unit { let u = missing(1); }'
reject L003 'fn f(x: Bool) -> Int { match x { _ => 1, true => 2 } }'
reject L003 'fn main() -> Unit { nonpreemptive { sleep(1ms); } }'
reject L003 'fn f() -> Int { 1 } fn main() -> Unit { let _ = nonpreemptive { f() }; }'
reject L003 'fn f(run: fn<Unit>) -> Unit { nonpreemptive { run() } }'
reject L003 'fn main() -> Unit { let _ = nonpreemptive { [1, 2] }; }'
reject L003 'import std::json; fn f(s: String) -> Unit { let _ = nonpreemptive { json::parse<Int>(s) }; }'
reject L003 'type Event { Stop } actor a() receives Event { nonpreemptive { receive { Stop => stop } } }'
# A pattern that binds the rest copies it.
reject L003 'fn f(xs: List<Int>) -> Int { nonpreemptive { match xs { [a, ..rest] => a + rest.len(), [] => 0 } } }'
reject L003 'fn f(x: String) -> Int { nonpreemptive { match x { "--" + rest => rest.len(), _ => 0 } } }'
reject L003 'fn f(xs: List<Int>) -> Int { nonpreemptive { xs.sort { it }; 1 } }'
# A sort key needs an order, and a counted item needs a hash.
reject L003 'fn main() -> Unit { let _ = [{"a": 1}].sort { it }; }'
reject L003 'fn f(g: fn(Int) -> Int) -> List<Int> { [1].sort { g } }'
reject L003 'import std::list; fn main() -> Unit { let _ = [1.5].tally(); }'
# A map deep inside a key has no order either, and a generic function passes on what it asks of T.
reject L003 'fn main() -> Unit { let _ = [1, 2].sort { [{"a": it}] }; }'
reject L003 'fn main() -> Unit { let _ = [1, 2].sort { if it == 1 { None } else { Some({"a": it}) } }; }'
reject L003 'struct Row { tags: Map<String, Int> } fn f(xs: List<Row>) -> List<Row> { xs.sort { it } }'
ordered='import std::list; fn sorted<T>(xs: List<T>) -> List<T> { xs.sort { it } }'
reject L003 "$ordered fn main() -> Unit { let _ = sorted([{\"a\": 1}, {\"b\": 2}]); }"
reject L003 "$ordered fn via<U>(xs: List<U>) -> List<U> { sorted(xs) } fn main() -> Unit { let _ = via([{\"a\": 1}]); }"
both='import std::list; fn both<T>(xs: List<T>) -> Int { xs.sort { it }.len() + xs.tally().len() }'
reject L003 "$both fn main() -> Unit { print(both([1.5])); }"
reject L003 "$both fn main() -> Unit { print(both([{\"a\": 1}])); }"
reject L100 'fn main() -> Unit { assert(1 + false); }'
reject L100 'fn main() -> Unit { let _ = with 42 { 1 }; }'
reject L100 'fn f<T>(v: T) -> String { v }'
# An arm that only starts with {} is checked like any other expression.
reject L100 'fn f(n: Int) -> Unit { match n { 0 => {} == (), _ => {} } }'
reject L100 'fn one(u: Unit) -> Int { 1 } fn f(n: Int) -> Unit { match n { 0 => {} |> one(), _ => {} } }'
# A task or an event source only ever delivers the type it was made with.
reject L100 'import std::task; fn f(t: Task<String>) -> Task<Int> { Task { holder: t.holder } }'
reject L100 'import std::fs_watch; type Odd { Odd(Int) } fn f(p: Pid<Odd>) -> Unit { let _ = instar_sys_watch_start(".", |e| e, p); }'
reject L100 'import std::process; type Odd { Odd(Int) } fn f(p: Pid<Odd>) -> Unit { let _ = instar_sys_proc_spawn("a", [], "", {}, |e| e, p); }'
reject L100 'import std::pty; type Odd { Odd(Int) } fn f(p: Pid<Odd>) -> Unit { let _ = instar_sys_pty_open("a", [], "", {}, 80, 24, |e| e, p); }'
protocol='type Msg { Read(Reply<Int>), Stop }'
start="$protocol actor a() receives Msg { receive { Read(r) =>"
end=', Stop => stop } }'
reject L101 "$protocol fn f(p: Pid<Msg>) -> Unit { let _ = send(p, Read); }"
reject L102 "$start a() $end"
reject L102 "$start { reply(r, 1); reply(r, 2); a() } $end"
reject L102 "$start { let token = r; a() } $end"
reject L102 "$start if true { reply(r, 1); a() } else { stop } $end"
reject L102 "$protocol actor a() receives Msg { receive { _ => stop } }"
reject L102 "$start match 1 { x if { reply(r, 1); false } => a(), _ => { reply(r, 2); a() } } $end"
reject L103 "$start { reply(r, 1); a(); } $end"
reject L104 "$start { reply(r, 1); a() } } }"
reject L105 'fn main() -> Unit { let x = Ok(None); }'
reject L105 'fn main() -> Unit { let _ = Json::from(Ok(1)); }'
reject L105 'import std::json; fn main() -> Unit { let _ = json::from([]); }'
reject L105 'struct Maybe<T> { x: Option<T> } fn main() -> Unit { let _ = Json::params(Maybe { x: None }); }'
reject L106 "$protocol fn f(p: Pid<Msg>) -> Unit { call(p, Read, 1s); }"
reject L107 "$start { reply(r, 1); a() } $end fn main() -> Unit { let opts = SpawnOpts { mailbox_limit: Some(32), overflow: DropOldest, max_heap_bytes: None }; let _ = spawn_with(opts, a()); }"
reject L003 'fn main() -> Unit { break; }'
reject L003 'fn main() -> Unit { continue; }'
reject L003 'fn main() -> Unit { while true { let f: fn() -> Unit = || { break }; break; } }'
reject L003 'fn main() -> Unit { nonpreemptive { while true { continue } } }'
reject L003 'fn main() -> Unit { for x in true { print(x); } }'
reject L003 'fn main() -> Unit { for (x, y) in [1] { print(x + y); } }'
reject L100 'fn main() -> Unit { for i in 0..false { print(i); } }'
reject L100 'fn main() -> Unit { print([1]["x"]); }'
reject L100 'fn main() -> Unit { print({"x": 1}[0]); }'
reject L003 'fn main() -> Unit { print("x"[0]); }'
reject L003 'struct User { name: String } fn main() -> Unit { let _ = User { name }; }'
reject L100 'struct User { name: String } fn main() -> Unit { let name = 42; let _ = User { name }; }'
reject L100 'fn main() -> Unit { if let Some(x) = Some(1) { x } }'
reject L003 'fn main() -> Unit { if let Some(x) = Some(1) { print(x); }; print(x); }'
reject L102 "$start { while true { reply(r, 1); break; }; reply(r, 2); a() } $end"
reject L102 "$start { for i in 0..2 { if i == 0 { reply(r, 1); break; }; }; reply(r, 2); a() } $end"
# Negating the smallest Int panics, and a receive guard runs in the middle of the mailbox.
reject L003 'type Msg { Neg(Int) } actor a() receives Msg { receive { Neg(x) if -x > 0 => stop, _ => a() } } fn main() -> Unit { let _ = spawn a(); () }'
# Generic code may compare or hash a type only if every use supplies one that allows it.
generic='fn inc(x: Int) -> Int { x } fn eq<T>(a: T, b: T) -> Bool { a == b }'
reject L003 "$generic fn main() -> Unit { print(eq(inc, inc)); }"
reject L003 "$generic fn via<U>(a: U) -> Bool { eq(a, a) } fn main() -> Unit { print(via(inc)); }"
reject L003 "$generic fn pick(f: fn(fn(Int) -> Int, fn(Int) -> Int) -> Bool) -> Int { 1 } fn main() -> Unit { print(pick(eq)); }"
reject L003 "$generic fn has<T>(xs: List<T>, x: T) -> Bool { xs.contains(x) } fn main() -> Unit { print(has([inc], inc)); }"
reject L003 'fn f(x: Int) -> Int { x } fn a<T>(x: T, n: Int) -> Bool { if n == 0 { x == x } else { b(x, n - 1) } } fn b<T>(x: T, n: Int) -> Bool { a(x, n) } fn main() -> Unit { print(b(f, 2)); }'
reject L003 'fn size<K>(k: K) -> Int { len({ k: 1 }) } fn main() -> Unit { print(size(1.5)); }'
reject L003 'fn one<K>(k: K) -> Map<K, Int> { insert(Map::new(), k, 1) } fn main() -> Unit { print(one(2.5).len()); }'
reject L003 'fn main() -> Unit { print(insert(Map::new(), 1.5, 2).len()); }'
reject L104 'fn f(xs: List<Int>) -> Int match xs { [] => 0, [a] => a, [a, b, c, ..r] => a }'
reject L104 'fn f(xs: List<String>) -> Int match xs { ["--", ..r] => 0, [_, ..r] => 1 }'
reject L003 'fn f(xs: List<Int>) -> Int match xs { [..r, a] => a, _ => 0 }'
printf 'fn f(x: Int) -> Int\n    let y = x\n  y\n' > "$work/indent.ins"
if ./instar check --json "$work/indent.ins" 2>"$work/error"; then echo 'accepted a dedent to no block' >&2; exit 1; fi
grep -q '"code":"L003"' "$work/error"
says L003 'unknown method each on Int; Int supports times, map, keep, find, any, all, count and sum' 'fn main() -> Unit { 240.each { print(it) } }'
says L003 'unknown method fold on Int; Int supports times, map, keep, find, any, all, count and sum' 'fn main() -> Unit { let n = 5; print(n.fold(0, |a, b| a + b)) }'
says L003 'quotes inside string braces need a backslash, write \"' 'fn main() -> Unit { print("{"a".len()}") }'
says L003 'quotes inside string braces need a backslash, write \"' 'fn main() -> Unit { print("{"a\nb".len()}") }'
printf 'import std::set\nfn main() -> Unit\n  print("\\u{1F600}")\n' > "$work/bad-escape.ins"
if ./instar check "$work/bad-escape.ins" 2>"$work/bad-escape.err"; then echo 'accepted invalid unicode escape' >&2; exit 1; fi
grep -q "$work/bad-escape.ins:3:" "$work/bad-escape.err"
echo 'PASS diagnostic codes and byte spans'

./instar find --json --kind receive Put examples/mailbox.ins > "$work/hits"
grep -q '"kind":"receive","name":"Put"' "$work/hits"
[ "$(./instar find --kind call Put examples/mailbox.ins | wc -l | tr -d ' ')" = 4 ]
printf '%s\n' 'fn main() -> Unit { print("first"); } // ghost' > "$work/cache.ins"
[ -z "$(./instar find ghost "$work/cache.ins")" ]
[ "$(./instar run "$work/cache.ins")" = first ]
[ "$(./instar run "$work/cache.ins")" = first ]
printf '%s\n' 'fn main() -> Unit { print("other"); } // ghost' > "$work/cache.ins"
[ "$(./instar run "$work/cache.ins")" = other ]
printf '%s\n' 'fn main() -> Unit { assert(false); }' > "$work/cache.ins"
if ./instar run "$work/cache.ins" > "$work/panic" 2>&1; then
    echo 'expected assertion failure' >&2; exit 1
fi
grep -q 'assertion failed' "$work/panic"
printf '%s\n' 'fn main() -> Unit { let a = 9223372036854775807; let _ = nonpreemptive { a + 1 }; }' > "$work/overflow.ins"
if ./instar run "$work/overflow.ins" --release >"$work/panic" 2>&1; then exit 1; fi
grep -q 'integer overflow' "$work/panic"
printf '%s\n' 'fn main() -> Unit { let a = 9223372036854775807; print(a + 1); }' > "$work/overflow.ins"
if ./instar run "$work/overflow.ins" --release >"$work/panic" 2>&1; then exit 1; fi
grep -q 'integer overflow' "$work/panic"
for index in -1 4294967296; do
    printf '%s\n' "import std::list; fn main() -> Unit { print(list::at([10], $index)); }" > "$work/at.ins"
    if ./instar run "$work/at.ins" >"$work/panic" 2>&1; then exit 1; fi
    grep -q 'index out of bounds' "$work/panic"
done
printf '%s\n' 'fn main() -> Unit { let n = 4294967296; print(n.map { it }); }' > "$work/count.ins"
if ./instar run "$work/count.ins" >"$work/panic" 2>&1; then exit 1; fi
grep -q 'value too large' "$work/panic"
if ./instar find --kind >"$work/panic" 2>&1; then exit 1; fi
grep -q -- '--kind needs a value' "$work/panic"
echo 'PASS symbol search, cache invalidation and failed assertions'

# A program may name its types like the type parameters of the libraries it imports.
cat > "$work/names.ins" <<'EOF'
import std::list
import std::map
import std::option
import std::result
import std::set
import std::supervisor
import std::task

struct T
  x: Int
struct K
  t: T
type M
  Go
  Halt
type P
  Ping

fn wrap<T>(x: T) -> List<T>
  let xs: List<T> = [x]
  xs

fn main() -> Unit
  let m: Map<K, T> = { K { t: T { x: 1 } }: T { x: 2 } }
  assert(m.get(K { t: T { x: 1 } }) == Some(T { x: 2 }))
  assert(wrap(T { x: 3 }) == [T { x: 3 }] and wrap(Go) == [Go])
EOF
./instar run "$work/names.ins"

# Printing walks nested values without using a C stack frame for each level.
cat > "$work/deep.ins" <<'EOF'
type Nest { Leaf, Wrap(Nest) }
type Ask { Print(Reply<Int>) }
fn nest(n: Int, inner: Nest) -> Nest { if n == 0 { inner } else { nest(n - 1, Wrap(inner)) } }
actor printer() receives Ask { receive { Print(r) => { print(nest(20000, Leaf)); reply(r, 1); stop } } }
fn main() -> Unit { let p = spawn printer(); assert(call(p, Print, 30s) == Ok(1)); }
EOF
[ "$(./instar run "$work/deep.ins" | wc -c | tr -d ' ')" = 120005 ]
echo 'PASS user types named like library type parameters, and deep output'

# Runs share one build cache. A new build must not replace a program that is still starting.
for i in 1 2 3 4 5 6; do
    printf 'fn main() -> Unit { print(%s); }\n' "$i" > "$work/same-$i.ins"
    ./instar run "$work/same-$i.ins" > "$work/same-$i.out" 2>&1 &
done
wait
for i in 1 2 3 4 5 6; do [ "$(cat "$work/same-$i.out")" = "$i" ]; done
echo 'PASS concurrent runs in one checkout'

# Compile the same sources with and without the project's tests. Exercise
# cross-file forward references, imports and a file without a final newline.
project="$work/actor project"
mkdir -p "$project/src" "$project/tests"
printf '%s' 'fn main() -> Unit { print(answer()); } // end' > "$project/src/main.ins"
printf '%s\n' 'import std::math;' 'fn answer() -> Int { math::max(7, 4) }' > "$project/src/value.ins"
printf '%s\n' 'test from_source { assert(answer() == 7); }' > "$project/tests/service.ins"
./instar check "$project" "$project/src" examples/mailbox.ins
./instar emit "$project" > "$work/module.c"
./instar emit "$project/src" > "$work/src.c"
cmp "$work/module.c" "$work/src.c"
./instar build "$project" -o "$work/service"
[ "$("$work/service")" = 7 ]
[ "$(./instar run "$project")" = 7 ]
[ "$(./instar test "$project")" = 'PASS from_source' ]
compiler="$PWD/instar"
[ "$(cd "$project" && "$compiler" test)" = 'PASS from_source' ]
if ./instar test --json "$project/src" 2>"$work/no-tests"; then exit 1; fi
grep -q 'no matching tests' "$work/no-tests"
origin='"line":1,"column":1,"start":0,"end":0,"code":"L003"'
grep -Fq '"file":"'"$project"'/src/main.ins",'"$origin" "$work/no-tests"
if ./instar emit --json "$project/src/value.ins" > /dev/null 2>"$work/no-main"; then exit 1; fi
grep -q 'missing main' "$work/no-main"
grep -Fq "$origin" "$work/no-main"
if ./instar build "$project" -o "$project/src/main.ins" 2>"$work/overwrite"; then exit 1; fi
grep -q 'refusing to replace source' "$work/overwrite"
printf '%s\n' 'test bad { assert(answer() == "7"); }' > "$project/tests/bad.ins"
if ./instar check --json "$project" 2>"$work/diag"; then exit 1; fi
grep -Fq '"file":"'"$project"'/tests/bad.ins","line":1,' "$work/diag"
grep -Fq '"code":"L100"' "$work/diag"
./instar check "$project/src"
./instar emit "$project" > "$work/without-tests.c"
cmp "$work/module.c" "$work/without-tests.c"
rm "$project/tests/bad.ins"
printf '%s\n' 'fn answer() -> Int { 8 }' > "$project/src/value.ins"
[ "$(./instar run "$project")" = 8 ]
if ./instar test "$project" > "$work/mismatch" 2>&1; then exit 1; fi
grep -q 'assertion failed' "$work/mismatch"
printf '%s\n' '// line one' 'fn answer() -> Int { missing() }' > "$project/src/value.ins"
if ./instar check --json "$project" 2>"$work/diag"; then exit 1; fi
grep -Fq '"file":"'"$project"'/src/value.ins","line":2,' "$work/diag"
echo 'PASS multi-file check, emit, build, run, test, source protection and diagnostics'

# Unrelated files and directories named src or tests must not hide flat projects.
mkdir -p "$work/flat/src" "$work/flat/tests" "$work/plain"
touch "$work/flat/src/other.c" "$work/flat/tests/other.py" "$work/plain/src" "$work/plain/tests"
for dir in "$work/flat" "$work/plain"; do
    printf '%s\n' 'test smoke { assert(true); }' > "$dir/app.ins"
    ./instar check "$dir"
    [ "$(./instar test "$dir")" = 'PASS smoke' ]
done
if ./instar bogus "$work/missing" 2>"$work/unknown"; then exit 1; else [ "$?" = 2 ]; fi
grep -q 'unknown command' "$work/unknown"
echo 'PASS flat project discovery and command validation'
