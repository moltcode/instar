#!/bin/sh
set -eu
. tests/node.sh
NODE_BIN=$(find_node) || { echo 'JS target tests require a working Node.js runtime' >&2; exit 1; }
work=$(mktemp -d bin/js-target.XXXXXXXX)
trap 'rm -rf "$work"' EXIT
trap 'exit 1' INT TERM HUP

# Exercise the same package and DTOs on both backends, including recursive
# descriptors, generic evidence and signed Int values above 2^53.
mkdir -p "$work/packages/wire" "$work/apps/codec/src"
cat > "$work/packages/wire/model.ins" <<'INSTAR'
pub struct Task
  id: Int
  name: String
  state: State
  pair: (Bool, Float)
  labels: Map<String, String>
  next: Option<Task>

pub type State
  Ready
  Paused(String)

pub fn Task::rename(self, name: String) -> Task
  {..self, name: name}
INSTAR
cat > "$work/apps/codec/src/main.ins" <<'INSTAR'
import wire
import std::json

extern fn unavailable() -> Unit
fn unused() -> Unit
  unavailable()
  print("dead-code-marker")

fn unpack<T>(body: String) -> Result<T, String>
  let value = json::parse<T>(body)?
  Ok(value)

fn unwrap<T>(result: Result<T, String>) -> T match result
  Ok(x) => x
  Err(e) => panic(e)

fn main() -> Unit
  let leaf = wire::Task {
    id: -9223372036854775808, name: "λ🌟", state: wire::State::Ready,
    pair: (true, 42.0), labels: {"x": "y"}, next: None
  }
  let task = wire::Task {
    id: 9223372036854775807, name: "new", state: wire::State::Paused("waiting"),
    pair: (false, 1.25), labels: {"__proto__": "ok"}, next: Some(leaf)
  }
  let changed = task.rename("revision")
  let encoded = json::encode(json::from(changed))
  let from_text = unwrap(unpack<wire::Task>(encoded))
  let raw = unwrap(json::decode(encoded))
  assert(unwrap(json::into<wire::Task>(raw)) == changed)
  assert(from_text == changed)
  assert(from_text.pair.1 == 1.25)
  match from_text.state
    wire::State::Paused(reason) if reason == "waiting" => ()
    _ => panic("guard or union failed")
  assert(json::encode(unwrap(json::decode("9223372036854775807"))) == "9223372036854775807")
  assert(json::encode(unwrap(json::decode("42.0"))) == "42.0")
  match json::decode("\u007b\"a\":1,\"a\":2\u007d")
    Err(_) => ()
    _ => panic("duplicate JSON key")
  match json::parse<Int>("9223372036854775808")
    Err(_) => ()
    _ => panic("integer overflow")
  assert("{leaf.name}!" == "λ🌟!")
  assert("{123ms}" == "123ms")
  print(encoded)
INSTAR

# CC points to a nonexistent executable on purpose.
CC="$work/never-cc" ./instar build --target js "$work/apps/codec" -o "$work/codec.mjs"
CC="$work/never-cc" ./instar emit "$work/apps/codec" --target js > "$work/emitted.mjs"
cmp "$work/codec.mjs" "$work/emitted.mjs"
if LC_ALL=C grep -Eq 'dead-code-marker|unavailable|^#include' "$work/codec.mjs"; then
    echo 'unreachable functions or C output in JS module' >&2
    exit 1
fi
"$NODE_BIN" "$work/codec.mjs" > "$work/js.json"
./instar build "$work/apps/codec" -o "$work/native"
"$work/native" > "$work/native.json"
cmp "$work/js.json" "$work/native.json"

./instar fmt tests/wave41.ins > "$work/wave41.ins"
cmp tests/wave41.ins "$work/wave41.ins"
./instar fmt --check "$work/wave41.ins"
printf '\nfn main() -> Unit { exercise() }\n' >> "$work/wave41.ins"
./instar build --target js "$work/wave41.ins" -o "$work/wave41.mjs"
./instar build "$work/wave41.ins" -o "$work/wave41"
[ "$("$NODE_BIN" "$work/wave41.mjs")" = 'wave 4.1' ]
[ "$("$work/wave41")" = 'wave 4.1' ]

for index in '[1][-1]' 'vec::from_list([1])[1]' 'bytes("x")[2147483648]'; do
    printf 'import std::vec\nfn main() -> Unit { print(%s); }\n' "$index" > "$work/bounds.ins"
    ./instar build --target js "$work/bounds.ins" -o "$work/bounds.mjs"
    ./instar build "$work/bounds.ins" -o "$work/bounds"
    if "$NODE_BIN" "$work/bounds.mjs" > "$work/js.out" 2> "$work/js.err"; then exit 1; fi
    if "$work/bounds" > "$work/native.out" 2> "$work/native.err"; then exit 1; fi
    test ! -s "$work/js.out"
    test ! -s "$work/native.out"
    grep -Eq 'index out of (bounds|range)' "$work/js.err"
    grep -Eq 'index out of (bounds|range)' "$work/native.err"
done

cat > "$work/collections.ins" <<'INSTAR'
import std::list
import std::map
import std::set
import std::text
import std::vec

fn total(n: Int, accumulator: Int) -> Int
  if n == 0 { accumulator } else { total(n - 1, accumulator + n) }

fn checked(x: Option<Int>) -> Option<Int>
  let n = x?
  Some(n + 1)

fn add(n: Int) -> fn(Int) -> Int {
  |x| n + x
}

fn main() -> Unit
  let xs = [3, 1, 2, 4]
  var sum = 0
  xs.each { sum = sum + it }
  assert(sum == 10)
  let increment = add(1)
  assert(xs.map { increment(it) } == [4, 2, 3, 5])
  assert(xs.keep { it % 2 == 0 } == [2, 4])
  assert(xs.find { it > 2 } == Some(3))
  assert(xs.any { it > 3 } and xs.all { it > 0 })
  assert(xs.count { it != 1 } == 3 and xs.sum { it } == 10)
  assert(xs.sort { it } == [1, 2, 3, 4])
  assert(4.map { it * it } == [0, 1, 4, 9])
  assert(checked(None) == None and checked(Some(6)) == Some(7))
  assert(total(20000, 0) == 200010000)
  assert(list::first(xs) == Some(3) and list::last(xs) == Some(4))
  assert(list::tally(xs).get(3) == Some(1))
  let m = {(1, 2): "a"}
  assert(m.insert((1, 2), "b").get((1, 2)) == Some("b"))
  assert(map::values(m) == ["a"])
  assert(m.remove((1, 2)).len() == 0)
  assert(set::has(set::from_list(xs), 1))
  let v = vec::from_list(xs)
  vec::push(v, 8)
  vec::set(v, 0, 5)
  vec::swap(v, 0, 1)
  assert(vec::pop(v) == Some(8) and vec::to_list(v) == [1, 5, 2, 4])
  let builder = text::builder()
  text::push(builder, "λ")
  text::push_int(builder, 2)
  text::push_line(builder, "🌟")
  assert(text::finish(builder) == "λ2🌟\n" and text::len(builder) == 8)
  assert("λstr".find("s") == Some(2))
  assert(text::slice("λ🌟a", 1, 1) == "🌟")
  assert(text::parse_int("-9223372036854775808") == Some(-9223372036854775808))
  assert((1 << 63) == -9223372036854775808 and (-1 >> 63) == -1)
  assert(2 ** 31 == 2147483648 and ~0 == -1)
  let (first, second) = ("tuple", true)
  assert(first == "tuple" and second)
  match xs
    [head, ..tail] => assert(head == 3 and tail == [1, 2, 4])
    [] => panic("list pattern")
  match "prefix-value"
    "prefix-" + suffix => assert(suffix == "value")
    _ => panic("text pattern")
INSTAR
./instar emit --target js "$work/collections.ins" > "$work/collections.mjs"
"$NODE_BIN" "$work/collections.mjs"

cat > "$work/html.ins" <<'INSTAR'
import std::html
fn main() -> Unit
  let element = html::p([html::attr("title", "\"&")], [html::text("<λ>")])
  assert(html::render(element) == "<p title=\"&quot;&amp;\">&lt;λ&gt;</p>")
INSTAR
./instar build "$work/html.ins" --target js -o "$work/html.mjs"
"$NODE_BIN" "$work/html.mjs"

cat > "$work/browser.ins" <<'INSTAR'
import std::dom

fn noop(event: dom::Event) -> Unit { () }

fn connect() -> Result<Unit, String>
  let socket = dom::ws_open("/events", |event| match event {
    dom::SocketEvent::Opened => dom::set_title("connected"),
    dom::SocketEvent::Message(data) => dom::set_title(data),
    _ => ()
  })?
  dom::ws_send(socket, "hello")?
  dom::ws_close(socket)
  Ok(())

fn main() -> Unit
  let count = dom::signal(0)
  let items = dom::signal(["first"])
  let show_count = dom::signal(true)
  let observed = dom::signal(0)
  let twice = dom::memo(|| count.get() * 2)
  let label = dom::reactive_text(|| {
    if dom::get(show_count) { "{dom::get(count)} / {dom::get(twice)}" } else { "hidden" }
  })
  let stop_effect = dom::effect(|| {
    dom::set(observed, dom::get(count) + dom::get(twice))
  })
  let input = dom::el("input", [("id", "entry")], [])
  let button = dom::el("button", [], [dom::text("Add")])
  let toggle = dom::el("button", [], [dom::text("Toggle")])
  let summary = dom::reactive_text(|| {
    let xs = dom::get(items);
    let last = xs.find { it == "second" };
    let text = match last { Some(x) => x, None => "first" };
    "{xs.len()}: {text}"
  })
  let _ = dom::on(button, "click", |event| {
    count.update(|n| n + 1);
    dom::update(items, |xs| xs.push(dom::input_value(input)))
  })
  let _ = dom::on(toggle, "click", |event| {
    dom::update(show_count, |on| not on);
    stop_effect();
    dom::set_title("observed {dom::get(observed)}")
  })
  let remove = dom::on(button, "click", noop)
  remove()
  dom::mount("#app", dom::el("main", [], [label, input, button, toggle, summary]))
  dom::fetch("/tasks", "POST", Some("hello"), |reply| match reply {
    Ok(response) => assert(response.status == 201 and response.body == "saved"),
    Err(error) => panic(error)
  })
  match connect()
    Ok(_) => ()
    Err(error) => panic(error)
INSTAR
./instar build --target js -o "$work/browser.mjs" "$work/browser.ins"
cat > "$work/verify.mjs" <<'JS'
import assert from "node:assert/strict";

class Element {
  children = [];
  attributes = new Map();
  listeners = new Map();
  setAttribute(key, value) { this.attributes.set(key, value); }
  appendChild(child) { this.children.push(child); }
  replaceChildren(...children) { this.children = children; }
  addEventListener(name, listener) {
    if (!this.listeners.has(name)) this.listeners.set(name, new Set());
    this.listeners.get(name).add(listener);
  }
  removeEventListener(name, listener) { this.listeners.get(name).delete(listener); }
  fire(name, event) { for (const listener of this.listeners.get(name) ?? []) listener(event); }
}

const root = new Element();
globalThis.document = {
  querySelector: selector => selector === "#app" ? root : null,
  createElement: () => new Element(),
  createTextNode: data => ({data}),
};
let fetched = false;
globalThis.fetch = async (url, init) => {
  assert.equal(url, "/tasks");
  assert.deepEqual(init, {method:"POST", body:"hello"});
  return {status:201, text:async () => { fetched = true; return "saved"; }};
};
let socket;
globalThis.WebSocket = class extends Element {
  readyState = 1;
  constructor(url) { super(); assert.equal(url, "/events"); socket = this; }
  send(body) { assert.equal(body, "hello"); this.sent = true; }
  close() { this.closed = true; }
};

await import("./browser.mjs");
assert(fetched);
assert(socket.sent && socket.closed);
socket.fire("open");
assert.equal(document.title, "connected");
socket.fire("message", {data:"server update"});
assert.equal(document.title, "server update");
const [label, input, button, toggle, summary] = root.children[0].children;
assert.equal(input.attributes.get("id"), "entry");
assert.equal(button.listeners.get("click").size, 1);
assert.equal(label.data, "0 / 0");
assert.equal(summary.data, "1: first");
input.value = "second";
button.fire("click", {});
assert.equal(label.data, "1 / 2");
assert.equal(summary.data, "2: second");
toggle.fire("click", {});
assert.equal(label.data, "hidden");
assert.equal(document.title, "observed 3");
button.fire("click", {});
assert.equal(label.data, "hidden");
toggle.fire("click", {});
assert.equal(label.data, "2 / 4");
assert.equal(document.title, "observed 3");
JS
"$NODE_BIN" "$work/verify.mjs"

cat > "$work/overflow.ins" <<'INSTAR'
fn main() -> Unit { let _ = 9223372036854775807 + 1; }
INSTAR
./instar emit "$work/overflow.ins" --target js > "$work/overflow.mjs"
if "$NODE_BIN" "$work/overflow.mjs" 2> "$work/error"; then
    echo 'JS accepted overflowing Int addition' >&2
    exit 1
fi
grep -q 'integer overflow' "$work/error"
echo 'extern fn unavailable() -> Unit; fn main() -> Unit { unavailable(); }' > "$work/native-only.ins"
if ./instar build "$work/native-only.ins" --target js -o "$work/codec.mjs" 2> "$work/error"; then
    echo 'JS accepted a reachable native extern' >&2
    exit 1
fi
grep -q 'does not support unavailable' "$work/error"
cmp "$work/codec.mjs" "$work/emitted.mjs"

for app in codec collections html browser; do
    bytes=$(awk '/^\/\/ Instar program$/ { exit } { n += length($0) + 1 } END { print n }' "$work/$app.mjs")
    if [ "$bytes" -ge 8192 ]; then
        echo "$app JS runtime exceeds budget ($bytes bytes)" >&2
        exit 1
    fi
    echo "PASS $app runtime budget ($bytes bytes)"
done
echo 'PASS ES2022 compiler, native JSON interchange, collections, HTML, and reactive browser APIs'
