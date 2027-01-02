#!/bin/sh
set -eu
. tests/node.sh
NODE_BIN=$(find_node) || { echo 'JS target tests require a working Node.js runtime' >&2; exit 1; }
work=$(mktemp -d bin/js-target.XXXXXXXX)
trap 'rm -rf "$work"' EXIT
trap 'exit 1' INT TERM HUP

cat tests/wave64d.ins > "$work/wave64d.ins"
printf '\nfn main() -> Unit { exercise_contextual_closures(); exercise_local_shadowing(); }\n' >> "$work/wave64d.ins"
./instar build --target js "$work/wave64d.ins" -o "$work/wave64d.mjs"
"$NODE_BIN" "$work/wave64d.mjs"
./instar test tests/wave64d.ins
./instar test tests/wave64g.ins
cat tests/wave64g.ins > "$work/wave64g.ins"
printf '\nfn main() -> Unit { exercise_inferred_closures(); }\n' >> "$work/wave64g.ins"
./instar build --target js "$work/wave64g.ins" -o "$work/wave64g.mjs"
"$NODE_BIN" "$work/wave64g.mjs"
./instar emit "$work/wave64g.ins" > "$work/wave64g.c"
"${CC:-cc}" -std=c11 -I. -O0 -Werror -Wframe-larger-than=49151 -c "$work/wave64g.c" -o "$work/wave64g.o"
echo 'PASS inferred IIFEs and local closures on native and JS with C frames below 48 KiB'

./instar test tests/wave64n.ins
cat tests/wave64n.ins > "$work/wave64n.ins"
printf '\nfn main() -> Unit { exercise_wave64n_closures(); }\n' >> "$work/wave64n.ins"
./instar build --target js "$work/wave64n.ins" -o "$work/wave64n.mjs"
"$NODE_BIN" "$work/wave64n.mjs"
./instar emit "$work/wave64n.ins" > "$work/wave64n.c"
"${CC:-cc}" -std=c11 -I. -O0 -Werror -Wframe-larger-than=49151 -c "$work/wave64n.c" -o "$work/wave64n.o"
echo 'PASS nested local closure inference on native and JS with C frames below 48 KiB'

./instar test tests/wave64o.ins
cat tests/wave64o.ins > "$work/wave64o.ins"
printf '\nfn main() -> Unit { exercise_local_containers(); exercise_ordering(); }\n' >> "$work/wave64o.ins"
./instar build --target js "$work/wave64o.ins" -o "$work/wave64o.mjs"
"$NODE_BIN" "$work/wave64o.mjs"
./instar emit "$work/wave64o.ins" > "$work/wave64o.c"
"${CC:-cc}" -std=c11 -I. -O0 -Werror -Wframe-larger-than=49151 -c "$work/wave64o.c" -o "$work/wave64o.o"
echo 'PASS local container inference and tuple ordering on native and JS with C frames below 48 KiB'

sh tests/wave64q.sh "$work" "$NODE_BIN"
sh tests/wave64t.sh "$work" "$NODE_BIN"

cat > "$work/wave64o-unordered.ins" <<'INSTAR'
fn main() -> Unit
  assert((0, {"key": 1}) < (1, {"key": 2}))
INSTAR
cat > "$work/wave64o-unconstrained.ins" <<'INSTAR'
fn main() -> Unit
  let _ = None
  ()
INSTAR
cat > "$work/wave64o-shadowed.ins" <<'INSTAR'
fn main() -> Unit
  let entry = Ref::new([])
  let entry = Ref::new([1])
  assert(entry.get() == [1])
INSTAR
for name in unordered unconstrained shadowed; do
  source="$work/wave64o-$name.ins"
  case "$name" in
    unordered) diagnostic='cannot order Map' ;;
    unconstrained|shadowed) diagnostic='cannot infer' ;;
  esac
  if ./instar check "$source" > "$work/error" 2>&1; then
    echo "expected native compilation to reject $name" >&2
    exit 1
  fi
  grep -F "$diagnostic" "$work/error"
  if ./instar build --target js "$source" -o "$work/invalid.mjs" > "$work/error" 2>&1; then
    echo "expected JS compilation to reject $name" >&2
    exit 1
  fi
  grep -F "$diagnostic" "$work/error"
done

cat > "$work/wave64g-invalid.ins" <<'INSTAR'
fn main() -> Unit
  let unused = |value| value
  ()
INSTAR
if ./instar check "$work/wave64g-invalid.ins" > "$work/error" 2>&1; then
  echo 'expected an unconstrained local closure to require a type annotation' >&2
  exit 1
fi
grep -F 'add a function type annotation to this closure' "$work/error"
cat > "$work/wave64g-invalid.ins" <<'INSTAR'
fn main() -> Unit
  let identity = |value| value
  assert(identity(4) == 4)
  let _ = identity("wrong")
INSTAR
if ./instar check "$work/wave64g-invalid.ins" > "$work/error" 2>&1; then
  echo 'expected later calls to use the inferred first-call signature' >&2
  exit 1
fi
grep -F 'expected Int, found String' "$work/error"
cat > "$work/wave64g-invalid.ins" <<'INSTAR'
type Message { Item(Int) }
actor wait_item() receives Message {
  receive { Item(n) if (|value| value)(n) == 1 => stop, _ => wait_item() }
}
INSTAR
if ./instar check "$work/wave64g-invalid.ins" > "$work/error" 2>&1; then
  echo 'expected a receive guard to reject an IIFE' >&2
  exit 1
fi
grep -F 'guards allow only total scalar tests' "$work/error"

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
if grep -Eq 'AbortController|requestAnimationFrame|localStorage|createDocumentFragment' "$work/codec.mjs"; then
    echo 'browser helpers leaked into a codec-only module' >&2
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
  classes = new Set();
  classList = {toggle: (name, on) => on ? this.classes.add(name) : this.classes.delete(name)};
  styles = new Map();
  style = {setProperty: this.styles.set.bind(this.styles), removeProperty: this.styles.delete.bind(this.styles)};
  parentNode = null;
  get firstChild() { return this.children[0] ?? null; }
  get nextSibling() {
    if (!this.parentNode) return null;
    const siblings = this.parentNode.children;
    return siblings[siblings.indexOf(this) + 1] ?? null;
  }
  setAttribute(key, value) { this.attributes.set(key, value); }
  removeAttribute(key) { this.attributes.delete(key); }
  insertBefore(child, before) {
    child.remove();
    this.children.splice(before ? this.children.indexOf(before) : this.children.length, 0, child);
    child.parentNode = this;
  }
  append(...children) { for (const child of children) this.insertBefore(child, null); }
  remove() {
    if (!this.parentNode) return;
    const siblings = this.parentNode.children;
    siblings.splice(siblings.indexOf(this), 1);
    this.parentNode = null;
  }
  focus() { document.activeElement = this; }
  addEventListener(name, listener) {
    if (!this.listeners.has(name)) this.listeners.set(name, new Set());
    this.listeners.get(name).add(listener);
  }
  removeEventListener(name, listener) { this.listeners.get(name).delete(listener); }
  fire(name, event) { for (const listener of this.listeners.get(name) ?? []) listener(event); }
}

const root = new Element(), widgets = new Element();
globalThis.document = {
  querySelector: selector => ({"#app": root, "#widgets": widgets})[selector],
  createElement: () => new Element(),
  createElementNS: (namespace, tagName) => Object.assign(new Element(), {namespace, tagName}),
  createTextNode: data => Object.assign(new Element(), {data}),
  createDocumentFragment: () => new Element(),
  createComment: () => Object.assign(new Element(), {comment:true}),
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

await import("./widgets.mjs");
const [list, swap, hide, reset, field, svg] = widgets.firstChild.children;
const rows = () => list.children.filter(node => !node.comment);
const [a, b, shown] = rows();
assert.deepEqual(rows().map(node => node.firstChild.data), ["a:0", "b:0", "visible:0"]);
assert.equal(a.attributes.get("title"), "a");
assert.equal(a.styles.get("color"), "blue");
assert(a.classes.has("selected"));
assert.equal(svg.namespace, "http://www.w3.org/2000/svg");
assert.equal(svg.firstChild.tagName, "circle");
assert.equal(field.value, "ready");
assert.equal(field.checked, true);
assert.equal(document.activeElement, field);
const event = {
  key:"Enter", target:field,
  preventDefault() { this.prevented = true; },
  stopPropagation() { this.stopped = true; },
};
field.fire("keydown", event);
assert(event.prevented && event.stopped);
swap.fire("click", {});
assert.deepEqual(rows(), [b, a, shown]);
assert.deepEqual(rows().map(node => node.firstChild.data), ["B:0", "A:0", "visible:0"]);
assert.equal(a.attributes.has("title"), false);
assert.equal(a.styles.has("color"), false);
assert.equal(a.classes.has("selected"), false);
hide.fire("click", {});
assert.deepEqual(rows(), [b]);
assert.equal(a.firstChild.data, "A:0");
assert.equal(shown.firstChild.data, "visible:0");
assert.equal(b.firstChild.data, "B:1");
assert.equal(a.children[1].value, "0");
assert.equal(b.children[1].value, "1");
a.fire("click", {});
assert.equal(document.title, "observed 3");
reset.fire("click", {});
assert.equal(widgets.firstChild.data, "reset");
assert.equal(b.firstChild.data, "B:1");
JS
cat > "$work/widgets.ins" <<'INSTAR'
import std::dom

fn row(item: dom::Signal<(Int, String)>, count: dom::Signal<Int>) -> dom::Node
  let current = dom::memo(|| item.get().1)
  let input = dom::el("input", [], [])
  let _ = dom::effect(|| {
    let _ = dom::effect(|| dom::set_value(input, "{count.get()}"));
    ()
  })
  let tag = dom::el("li", [], [dom::reactive_text(|| "{current.get()}:{count.get()}"), input])
  let _ = dom::attr(tag, "title", || if current.get() == "a" { Some("a") } else { None })
  let _ = dom::style(tag, "color", || if current.get() == "a" { Some("blue") } else { None })
  let _ = dom::class_if(tag, "selected", || current.get() == "a")
  let _ = dom::on(tag, "click", |event| dom::set_title("row clicked"))
  tag

fn main() -> Unit
  let items = dom::signal([(1, "a"), (2, "b")])
  let count = dom::signal(0)
  let visible = dom::signal(true)
  let list = dom::each(items, |item| (item.0, "key"), |item| row(item, count))
  let shown = dom::show(|| visible.get(), || dom::el("li", [], [dom::reactive_text(|| "visible:{count.get()}")]))
  let swap = dom::el("button", [], [])
  let hide = dom::el("button", [], [])
  let reset = dom::el("button", [], [])
  let field = dom::el("input", [], [])
  let icon = dom::svg("svg", [], [dom::svg("circle", [("r", "2")], [])])
  let _ = dom::on(swap, "click", |event| items.set([(2, "B"), (1, "A")]))
  let _ = dom::on(hide, "click", |event| {
    items.set([(2, "B")]);
    visible.set(false);
    count.set(1)
  })
  let _ = dom::on(reset, "click", |event| {
    dom::mount("#widgets", dom::text("reset"));
    count.set(2)
  })
  let _ = dom::on(field, "keydown", |event| {
    assert(dom::key(event) == "Enter");
    assert(dom::target_value(event) == "ready" and dom::target_checked(event));
    dom::prevent_default(event);
    dom::stop_propagation(event)
  })
  dom::mount("#widgets", dom::el("main", [], [dom::el("ul", [], [list, shown]), swap, hide, reset, field, icon]))
  dom::set_value(field, "ready")
  dom::set_checked(field, true)
  assert(dom::checked(field))
  dom::focus(field)
INSTAR
./instar build --target js -o "$work/widgets.mjs" "$work/widgets.ins"
"$NODE_BIN" "$work/verify.mjs"

cat > "$work/browser_api.ins" <<'INSTAR'
import std::dom
import std::json

fn main() -> Unit
  assert(dom::pathname() == "/start")
  assert(dom::push_state("/next?x=1") == Ok(()))
  assert(dom::pathname() == "/next")
  let pop = dom::on_popstate(|| dom::set_title(dom::pathname()))
  let cancel_listener = dom::set_timeout(1, pop)
  cancel_listener()
  let ticks = dom::signal(0)
  let interval = dom::set_interval(10, || ticks.update(|n| n + 1))
  let _ = dom::set_timeout(20, || { interval(); assert(ticks.get() == 2) })
  let frame = dom::raf(|time| assert(time == 12.5))
  let cancelled = dom::raf(|time| panic("cancelled frame ran"))
  cancelled()
  assert(dom::storage_get("draft") == Ok(None))
  assert(dom::storage_set("draft", "hello") == Ok(()))
  assert(dom::storage_get("draft") == Ok(Some("hello")))
  assert(dom::storage_remove("draft") == Ok(()))
  assert(dom::storage_get("draft") == Ok(None))
  assert(dom::js_call("echo", Text("λ")) == Ok(Text("λ")))
  match dom::js_call("toString", Null)
    Err(_) => ()
    _ => panic("unexpected inherited callback")
  let pending = dom::fetch_with("/wait", "GET", None, [], |response| match response {
    Err(_) => dom::set_title("aborted"),
    _ => panic("cancelled fetch returned a response")
  })
  pending()
  let _ = dom::fetch_with("/tasks", "PUT", Some("payload"), [("Content-Type", "application/json")],
    |response| match response {
      Ok(reply) => assert(reply.status == 200 and reply.body == "saved"),
      Err(error) => panic(error)
    })
INSTAR
./instar build --target js -o "$work/browser_api.mjs" "$work/browser_api.ins"
cat > "$work/verify_api.mjs" <<'JS'
import assert from "node:assert/strict";

const root = new EventTarget();
globalThis.addEventListener = root.addEventListener.bind(root);
globalThis.removeEventListener = root.removeEventListener.bind(root);
globalThis.document = {};
globalThis.location = new URL("https://example.org/start");
globalThis.history = {pushState: (_, title, url) => { location = new URL(url, location); }};
const data = new Map();
globalThis.localStorage = {
  getItem: key => data.get(key) ?? null,
  setItem: (key, value) => data.set(key, value),
  removeItem: key => data.delete(key),
};
globalThis.InstarInterop = {echo: value => value};

const timeouts = new Map(), intervals = new Map(), frames = new Map();
globalThis.setTimeout = (run, ms) => { timeouts.set(ms, run); return ms; };
globalThis.clearTimeout = id => timeouts.delete(id);
globalThis.setInterval = (run, ms) => { intervals.set(ms, run); return ms; };
globalThis.clearInterval = id => intervals.delete(id);
let frameID = 0;
globalThis.requestAnimationFrame = run => { frames.set(++frameID, run); return frameID; };
globalThis.cancelAnimationFrame = id => frames.delete(id);

let saved = false;
globalThis.fetch = async (url, options) => {
  if (url === "/wait") return new Promise((_, reject) => {
    options.signal.addEventListener("abort", () => reject(options.signal.reason), {once:true});
  });
  assert.equal(url, "/tasks");
  assert.equal(options.method, "PUT");
  assert.equal(options.body, "payload");
  assert.deepEqual(options.headers, [["Content-Type", "application/json"]]);
  return {status:200, text:async () => { saved = true; return "saved"; }};
};

await import("./browser_api.mjs");
assert.equal(document.title, "aborted");
assert(saved);
root.dispatchEvent(new Event("popstate"));
assert.equal(document.title, "/next");
assert.equal(timeouts.size, 1);
intervals.get(10)();
intervals.get(10)();
timeouts.get(20)();
assert.equal(intervals.size, 0);
assert.equal(timeouts.size, 0);
assert.equal(frames.size, 1);
frames.get(1)(12.5);
assert.equal(frames.size, 0);
JS
"$NODE_BIN" "$work/verify_api.mjs"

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

for app in codec collections html browser widgets browser_api; do
    budget=8192
    if [ "$app" = widgets ]; then budget=9728; fi
    bytes=$(awk '/^\/\/ Instar program$/ { exit } { n += length($0) + 1 } END { print n }' "$work/$app.mjs")
    if [ "$bytes" -ge "$budget" ]; then
        echo "$app JS runtime exceeds budget ($bytes bytes)" >&2
        exit 1
    fi
    echo "PASS $app runtime budget ($bytes bytes)"
done
echo 'PASS ES2022 compiler, native JSON interchange, collections, HTML, and reactive browser APIs'

cat > "$work/dense.ins" <<'INSTAR'
fn twice(n)
  n * 2

fn main
  let rows = "a a b b b".words().tally().entries().sort(-_.value).take(1)
  rows.each(print("{_.key}:{_.value}"))
  print(3.sum(twice(4)))
INSTAR
./instar build "$work/dense.ins" --target js -o "$work/dense.mjs"
"$NODE_BIN" "$work/dense.mjs" > "$work/dense.out"
printf 'b:3\n24\n' > "$work/dense.expected"
cmp "$work/dense.expected" "$work/dense.out"
echo 'PASS ES2022 prelude methods, inferred signatures and dense callbacks'
