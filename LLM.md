# Instar coding reference

Write an `.ins` file with `fn main() -> Unit` and verify it through the native compiler.

## CLI and layout

Needs Make, C11, pthreads, SQLite, libsodium, OpenSSL, zlib, and ICU (for PostgreSQL). Run `make` from the checkout; `./instar` bootstraps missing artifacts.

| Command | Effect |
|---|---|
| `./instar fmt [--canonical] [-w \| --check \| --stdin] [INPUT...]` | Format `.ins` sources in canonical 2-space style. |
| `./instar check app.ins` | Type-check. `--json` emits NDJSON diagnostics with severity, spans, type details, ranked candidates and `fix_its`. |
| `./instar run app.ins -- arg1 arg2` | Build and run `main`; `args()` reads argv (`args()[0]` is executable). |
| `./instar test app.ins --filter name` | Run matching `test name` blocks in fresh runtimes (all if omitted). |
| `./instar build app.ins -o app --release` | Build native executable (`--target js -o app.mjs` emits standalone ES2022 JS). |
| `./instar lsp`, `./instar pkg sync` | Run JSON-RPC stdio LSP server, or sync optional `instar.toml` into `instar.lock`. |
| `./instar api [PACKAGE \| std::MODULE]` | List standard modules or print public signatures. |
| `./instar check --fix [--dry-run] --json INPUT` | Verify a batch of safe source edits. The JSON summary is on stdout. |
| `./instar query KIND [SYMBOL] [--input INPUT] --json` | Query compiler-resolved definitions, references, calls, types, effects, and transitive impact. |
| `./instar query context PATH --symbol NAME --dense` | Show the function source with compiler-resolved dependency signatures and effects. |
| `./instar index [TARGET] [--json]` | Build or incrementally refresh the mtime/size-cached symbol/import/route/call index under `bin/`. |
| `./instar map [TARGET] [--json] [--symbol NAME]` | 1-screen package/import/route/symbol map (`<60` lines), file outline, or `--symbol` `file:line` source zoom. |
| `./instar search [QUERY] [TARGET] [--kind K] [--callers NAME] [--imports PKG] [--limit N] [--json]` | Ranked search over the cached index (exact > prefix > substr > sig > doc > route), callers, and importers. |
| `./instar ui shot <APP> [--out frame.png] [--layout out.json] [--width W] [--height H] [--dark] [--click id] [--input id=text]` | Render a `ui::run` app headlessly to PNG and/or compact JSON layout/hit-box tree (`id,kind,x,y,w,h,text,clickable`). |
| `./instar deps app`, `./instar emit [--target js] app.ins` | Show import graph or generated C / ES2022 JS. |

A file compiles itself plus imports. A directory loads `src/*.ins` (or top-level `*.ins`), and `check`/`test` also load `tests/*.ins`. Workspaces need no manifest: put apps in `apps/app/src/main.ins` and libraries in `packages/lib/[src/]*.ins` (optional `instar.toml` + `instar.lock` pins path/git dependencies). Run/build an app directory; check/test the workspace root.

Native C/Objective-C adapters go in the package's `instar.toml`. Add
`sources = ["native/adapter.c"]` under `[native]` and optional `include_dirs`,
`libs`, or `pkg_config` arrays. Add Darwin `.m` sources and `frameworks` under
`[native.darwin]`, or Linux-specific settings under `[native.linux]`.
Paths stay inside the package. In `store::cache`, `pub extern fn add(...)`
calls `V store_cache_add(int argc, V *args)`. Include `<instar_ffi.h>` for
value helpers and the actor callback hook. Build, run, and test link
native objects from imported packages automatically. [C bridge](include/instar_ffi.h)

Use `import std::text`, `import lib` or `import lib::sub`. Imports are transitive and reject cycles/ambiguity. Prefix declarations with `pub` to export `lib::name` (and `instar api`); modules using `pub` keep non-`pub` items private (`L201` on cross-module access). Non-`pub` modules export all declarations. Call qualifiers never load modules.

## Syntax and values

- Indent 2 spaces per block and dedent to close. Braced blocks and closures also accept newline-separated statements. Use `;` between statements on the same line. Comments start with `//`.
- `fn name(arg: Type) -> Ret` returns its last expression (`return v` for early exit). Generics follow the name (`fn id<T>(x: T) -> T`). Function types are `fn(Int) -> Int`. Closures such as `|x| x + 1`, `|_| 1` and `|| 42` can sit directly in an indented function body. Use `fn twice(x: Int) = x * 2` for an expression body. Its return type is inferred from that body. Write `-> Ret` when it needs a result annotation, such as for recursion. Use `rows.map(_.id)` for a unary callback whose expression starts with its argument. Annotate when the context cannot infer the type.
- `let x = v` / `let x: T = v` is immutable; `var x = v` allows `x = v2`; `let _ = expr` discards a value.
- `Int` (checked i64), `Float` (f64), `Bool` (`true`/`false`), `Unit` (`()`). Numeric literals include `42`, `1_000`, `2.5`, `1e-6` and `1E5`. Use `250ms` or `1s` for fixed durations and `Duration::ms(n)` for a runtime Int. Convert with `n.to_float()` or `x.to_int()` (truncates, panics on NaN/Inf/overflow). Integer `/` truncates toward zero. `**` panics on overflow or a negative exponent.
- `String` is UTF-8 with escapes (`\n`) and interpolation (`"count {n}"`, with `{{` for a literal brace). A raw string such as `r"\d{2}"` keeps backslashes and braces verbatim and ends at the next double quote. `text(n)` formats Int. `bytes(s)` and `utf8(b)` convert to and from Bytes.
- `Option<T>` (`Some(v)`, `None`) and `Result<T, E>` (`Ok(v)`, `Err(e)`) provide `.unwrap_or(fallback)`, `.map(|x| ...)` and `.and_then(|x| ...)` in the prelude. `value ?? fallback` yields the payload or evaluates the fallback on `None` or `Err`. It is right-associative and binds below Boolean operators. Use spaces around `??`. Postfix `?` propagates `None` or `Err` in a matching wrapper. `user?.name` short-circuits `None` before field access.
- `type Alias = Target` gives a concrete type a second name in annotations, signatures and fields. Targets can include type arguments, tuples and function types.
- `List<T>` and `Map<K, V>` are homogeneous immutable collections. `xs[i]` on List, Vec and Bytes panics out of bounds. Use `xs.get(i)` for `Option`. `map[k]` returns `Option<V>`. Lists concat with `+`. Map `insert`/`remove` return a new map. Floats, functions and builders cannot be keys. Annotate ambiguous `[]`, `{}` and `None`. Tuples (2–8 items) support `.0`/`.1` and `let (a, b) = t`. Actor-local Vec (`std::vec`) and TextBuilder (`std::text`) deep-copy on send. Set lives in `std::set`.
- `struct Name` has indented `field: Type` lines. Construct `Name { field: v }` or use a same-named local in `Name { field }` and `{ ..r, field }`. Update a record with `r.{field: v}` or `r.{field}`. Read `r.field` or call an fn field as `r.field(args)`. `type Name` declares tagged unions (`Missing`, `Found(Int)`). Define methods and associated fns with `fn Name::method(self, ...)` (generic `fn Box<T>::map<U>(self, ...)`), called as `x.method(...)` or `Name::method(...)`.
- Declare a trait with `trait Draw` and method signatures such as `fn draw(self) -> Int`. A method can include a default body. Implement it with `impl Draw for Label` and call `label.draw()`. Use `fn show<T: Draw>(x: T) -> Int` for a generic bound, `trait Read<T>` for a parameterized trait, and `impl<T> Read<T> for Holder<T>` for a parameterized implementation. Traits and implementations work in native C and JS.
- Write `let object: dyn Draw = label` or `label as dyn Draw` to box a value, then call `object.draw()`. A bounded type parameter can also be boxed. Boxed methods require a receiver and cannot have their own type parameters or use `Self` in other argument or return types.
- `Ref::new(value)` creates a mutable cell. `r.get()` reads it, `r.set(value)` replaces it, and `r.update(|old| new_value)` stores the callback result. Aliases share the cell inside an actor, even through an immutable binding or struct field. Local actor messages, replies and spawns deep-copy cells and trait payloads while preserving aliases within the copied graph. Both values stay on their node.

## Control flow

- `if cond` or `if let Some(x) = value` with an indented body and optional `else if`/`else`. Both branches are required for a value. Pattern bindings are scoped to the success branch. Write `if cond: a else b` for expression branches. Boolean ops are `and`, `or`, `not`.
- `match v` uses indented `pattern => expr` arms, optional `if guard`, and `_` fallback. Combine alternatives in an arm as `Open | Close => 0` or `Added(n) | Removed(n) => n`. Alternatives bind the same names with the same types. Patterns also include `(a, b)`, `[]`, `[head, ..rest]` and `"--" + rest`.
- `x |> f |> g` passes the result of each step to the next unary function. Use `x |> f(y)` to pass extra arguments after `x`.
- Collection verbs: `each`, `map`, `keep`, `find`, `any`, `all`, `count`, `sum`, `sort` (stable). Use `xs.keep(_ > 0)` for a unary predicate. In verb blocks the implicit item is `it`, or name it `{ |x| ... }`. Counted verbs (`n.times { ... }`, `n.map { ... }`) iterate `0..n-1`.
- `while cond` and `for item in items` support `break` and `continue`. Iterate a List, a Vec snapshot, Map entries as `for (key, value) in m` in insertion order, or integers in `start..end` with an exclusive end. `return` and `?` exit the enclosing function from loops and verbs. Native loops yield on a scheduler budget. Consume actor replies outside loops.

## Actors, supervision and tasks

- `actor name(state: S) receives Msg` defines an actor with mailbox `Msg`. `receive` matches messages plus optional `after 1s => ...` and ends each arm with a tail transition `name(next)` or `stop`.
- `spawn name(init)` returns `Pid<Msg>`; `send(pid, msg)` returns `Result<Unit, SendError>`. Synchronous `call(pid, |r| Req(in, r), 1s)` returns `Result<Out, CallError>` (`Reply<Out>` goes last; reply-only variants pass the constructor directly). Consume `r` once with `reply(r, out)` on every normal path.
- `Supervisor::start(opts, children)` or `std::supervisor::start(children)` (OneForOne, 3 restarts / 5s). Build specs with `ChildSpec::permanent("w", || (spawn w()).any())`; `Supervisor::stop(pid)` stops children.
- `std::task`: `task::async(|| work())`, `task::await(job, 1s)` (`Result<T, String>`), `task::cancel`, `task::parallel_map`. Actor/call timeouts take `Duration`; socket/HTTP `timeout_ms` takes `Int`.

## Standard library lookup

Use `import std::<module>` for the rows below except the prelude. Qualify each function with its module name unless a different qualifier is shown. Use `./instar api std::<module>` and the corresponding file in [stdlib/](stdlib/) for exact signatures.

| Module | Entry points and contracts |
|---|---|
| [Prelude](stdlib/prelude.ins) | `print`, `eprint`, `assert`, `panic`, `args`, `sleep`, `env::get`, `os::cwd`, `os::capture`, `fs::read_file`, `fs::write_file`, `fs::list_dir`, `fs::exists`, `fs::mkdir_all`, `Map::new`, `List::build`, `Registry::new`, `Table::new`, `sys::info`. |
| list, vec, map, set | `list::range(start, end)` excludes end; `at`, `fold`, `zip`, `indexed`, `flatten`, `unique`, `tally`. `vec::new`, `with_capacity`, `from_list`, `push`, `pop`, `get`, `at`, `set`, `len`, `clear`, `swap`, `reverse`, `extend`, `to_list`, `clone`. Map has `keys`, `values`, `entries`, `merge`. Set has `empty`, `from_list`, `add`, `has`, `union`, `intersect`, `diff`. |
| option, result | `map`, `and_then`, `unwrap_or`. |
| text, bytes | `text::trim`, `split`, `lines`, `words`, `join`, `replace`, `parse_int`, `parse_float`, `lower_ascii`, `upper`, `slice`, `at`, and `text::builder()` (`TextBuilder`: `push`, `push_line`, `push_int`, `push_float`, `len`, `clear`, `finish`). Bytes has `builder`, `push`, `finish`, `concat`, `take`, `drop`, `read_u32_be`. Prelude byte `slice` returns Option. |
| math | Int `min`, `max`, `abs`, `clamp`, `gcd`, `lcm`. Float `sqrt`, `abs_f`, `min_f`, `max_f`, `clamp_f`, rounding, powers, logs, trig, `hypot`, `is_nan`, `is_inf`, `pi()`, `e()`. |
| rand | `int(low, high)` excludes high. `float()` gives [0, 1). `bool`, `bytes`, `choice`, `shuffle` also return Result. For reproducible tests, pass `seed(n)` to `next_int`, `next_float` or `next_bool` and reuse the draw's `state`. |
| regex | `is_match`, `find`, `find_all`, `captures`, `replace`, `replace_all`, `split` take pattern first and return Result. Spans are half-open byte offsets. Captures include group 0 and use None for absent groups. Replacements use `$0`, `$1`, `$$`. Class shorthands use ASCII. Dot matches one non-newline scalar. |
| compress | `gzip(bytes)`, `deflate(bytes)` (raw), `gunzip(bytes, max_output)`, `inflate(bytes, max_output)` return Result. The cap counts decoded bytes. |
| time, uuid | Time has wall `now_ms`, monotonic `mono_ms` and `mono_ns`, `format_iso`, `parse_iso`. Use `to_utc(ms)` and `from_utc(DateTime)` for UTC calendar conversion, `format(date, "%FT%T.%fZ")`, `add_days(date, days)`, `diff_ms(later, earlier)`, `sleep_ms`. UUID has `v4`, `v7`, `is_valid`. |
| args | `parse(command)` reads argv, `parse_from(command, argv)` takes the arguments after the executable. `args::Command` declares flags, options and subcommands. Handle `Ok(ArgsParsed(parsed))` or `Ok(ArgsHelp(text))`; `--` ends option parsing. |
| json, yaml | `json::decode` returns `Result<Json, String>`; `get`, `string`, `integer`, `bool` return Option. Use `json::from` to encode typed values into Json, `parse<T>` for text into T, `into<T>` for Json into T, and `encode` for Json into text. YAML has `parse` and `to_json`. |
| fs, fs_watch, path, cli | `fs::read_bytes`, `write_atomic`, `glob`, `walk`, `stat`, `temp_dir`, `open_ro`, `close`. Watch via `fs_watch::start(path, owner)` and `close`. Path has `join`, `normalize`, `basename`, `dirname`. CLI has `read_stdin_text(max_bytes)`, `write_stdout_bytes`, `exit`. |
| sql, pg, migrate | SQLite `open`, `open_memory`, `exec`, `exec_batch`, `query_as<T>`, `query`, `query_blob`, `transaction` (`sql::i`, `s`, `b`, `f`, `blob`, `null`). PostgreSQL `pg::connect`, `exec`, `query`, `query_as<T>`, `transaction`, `listen`/`poll_notify`, `pool_start`/`pool_with` (TLS + SCRAM-SHA-256). `migrate::up_sqlite` / `up_pg`. |
| net, http, web, ws | Netpoller-backed TCP/Unix sockets (65k FDs). HTTP/1.1 keep-alive `serve`, `serve_tls`, `shutdown`, `send_bytes`, `send_file`, `request`/`request_bytes` (`http://`/`https://`). `std::web`: typed router, middleware, cookies, CORS, forms, confined `static_dir` (ETag/304), `serve`/`serve_tls`. `std::ws`: `ws://`/`wss://` + `accept`. |
| html, live, dom | `std::html` renders auto-escaped `Html`. `std::live` serves SSR, per-tab WebSocket actors and PubSub (`LiveView<S>`, `live::page`, `live::serve`). `std::dom` (`--target js`) has reactive signals, keyed DOM, events, fetch and WebSocket clients. |
| log, metrics | `std::log`: structured JSON/logfmt levels (`INSTAR_LOG_LEVEL`/`FORMAT`), `with_fields`, `log::middleware()`. `std::metrics`: `counter`/`gauge`/`observe`, `metrics::middleware()`, Prometheus `GET /metrics` (`metrics::handler()`). |
| url, encoding, crypto | `url::parse`, `parse_query`, `encode_component`, `decode_component`. Encoding has `hex_encode`, `hex_decode`, `base64_encode`, `base64_decode` and Base64url variants. Crypto offers `random_bytes`, `sha256_hex`, `secure_eq` and signing/verification. |
| process, pty, signal | `process::run`, `run_bytes`, `start`, `start_into`; `pty::open`, `resize`, `write`, `close`; `signal::trap_shutdown`, `shutdown_requested`, `wait_shutdown`. |
| supervisor, task, pubsub | `supervisor::named`, `start`; `task::async`, `await`, `cancel`, `async_stream`, `parallel_map`; `pubsub::start`, `subscribe`, `broadcast`, `shutdown`. |
| rpc, rpc_client, rpc_frame, rpc_session, router, etf | Phoenix wire support. Start with `rpc::serve`, `rpc::connect_json` or `rpc::connect_etf`, then `rpc::join` and `rpc::call`. The rpc module imports the helper modules. `router::call` and `router::run` dispatch typed requests. ETF has `encode` and `decode`. |

## Browser frontend

- Use `dom::each(rows, |row| row.id, |item| render_row(item))` with unique keys. `render_row` takes a `Signal<T>` and runs once per key. Read `item.get()` from `reactive_text`, `effect` or a binding to update a retained row. `dom::show(|| visible.get(), || render_panel())` mounts a branch while true. Both return fragments. Removing a row or branch disposes its effects and listeners.
- Use `dom::attr(node, name, read)` and `dom::style(node, css_name, read)` with `fn() -> Option<String>`. `None` removes the property. Use `dom::class_if` with a Boolean reader. `dom::el` makes HTML nodes and `dom::svg` makes SVG nodes. `dom::input_value`/`set_value`, `checked`/`set_checked` and `focus` operate on nodes.
- `dom::on` returns a listener disposer. The event API has `prevent_default`, `stop_propagation`, `key`, `target_value` and `target_checked`. `fetch_with(url, method, body, headers, done)` takes a list of header pairs and returns an abort function. Aborting a pending fetch calls `done` with `Err`.
- `pathname`, `push_state` and `on_popstate` wrap browser history. `set_timeout(ms, run)`, `set_interval(ms, run)` and `raf(|time| ...)` return cancel functions. `storage_get` returns `Result<Option<String>, String>`. `storage_set` and `storage_remove` return `Result<Unit, String>`. `js_call(name, json)` calls a synchronous function from `globalThis.InstarInterop` with JSON data using JavaScript number semantics.
- Live sends `{html}` on connect and `{patch: [start, delete_count, insert]}` for rendered changes. Offsets count UTF-8 bytes in the previous HTML. `ins-input="event"` sends the input payload and `ins-debounce="150"` coalesces changes for that binding. Same-origin `<a ins-nav href="/board?tab=2">` uses history and calls `handle_event` with `"navigate"` and `{path, query}`. Back and forward send the same event.
- `live::attach` checks the WebSocket Origin against the connection scheme and Host, and permits clients that send neither Origin nor browser Fetch Metadata. For a TLS-terminating proxy, pass a configured public origin to `live::attach_with_origin`.

The [full-stack client](examples/fullstack_app/apps/client/src/main.ins) shows inline CRUD with keyed rows. `make test` runs the Chromium browser check when `google-chrome` or `chromium` is installed. Set `INSTAR_TEST_CHROME` to select a binary.

## Gotchas and bounds

- String `len()` and `find()` use UTF-8 byte counts. `std::text` string `slice(start, len)` and `at(i)` use zero-based Unicode scalar positions and panic out of bounds.
- Avoid traversing long lists by repeatedly matching `[head, ..rest]`. The bound suffix is copied, giving quadratic total copying. Use collection verbs or index-based traversal.
- JSON rejects duplicate keys and caps input at 4 MiB, 65,536 nodes and depth 128. Typed decoding ignores extra keys and maps missing or null optional fields to `None`. Use string keys for JSON maps.
- Source discovery grows with the number of files, modules and import levels. The compiler accepts up to 256 MiB of source and 64 KiB per line. Token storage grows with the input and is bounded by the compiler’s memory budget. List literals allow 2,048 items. Split large generated functions at the 2,048 value-slot or 48 KiB native frame bound.

## Complete examples

Save each example in its own `.ins` file. Each has a runnable entry point and a test.

### Parse and sum

```instar
import std::text

fn parse_count(raw: String) -> Result<Int, String> match raw.trim().parse_int()
  Some(n) if n >= 0 => Ok(n)
  _ => Err("expected a nonnegative integer")

fn total(rows: List<String>) -> Result<Int, String>
  var sum = 0
  rows.each { |row| sum = sum + parse_count(row)? }
  Ok(sum)

fn main() -> Unit
  print(total(["2", " 3 "]))

test sum_or_error
  assert(total(["2", " 3 "]) == Ok(5))
  assert(total(["2", "-3"]) == Err("expected a nonnegative integer"))
```

### Typed counter

```instar
type CounterMsg
  Add(Int)
  Read(Reply<Int>)
  Finish

actor counter(n: Int) receives CounterMsg
  receive
    Add(delta) => counter(n + delta)
    Read(r) =>
      reply(r, n)
      counter(n)
    Finish => stop
    after 5s => stop

fn sample() -> Result<Int, CallError>
  let p = spawn counter(4)
  assert(send(p, Add(3)) == Ok(()))
  let got = call(p, Read, 1s)
  let _ = send(p, Finish)
  got

fn main() -> Unit
  print(sample())

test counter_keeps_state
  assert(sample() == Ok(7))
```

### Typed SQLite row

```instar
import std::sql

struct Item
  label: String
  qty: Int

fn load_items() -> Result<List<Item>, String>
  let db = sql::open_memory()?
  let _ = sql::exec(db, "CREATE TABLE items (label TEXT, qty INTEGER)", [])?
  let _ = sql::exec(db, "INSERT INTO items VALUES (?, ?)", [sql::s("pear"), sql::i(3)])?
  let rows = sql::query_as<Item>(db, "SELECT label, qty FROM items", [])
  sql::close(db)?
  rows

fn main() -> Unit
  print(load_items())

test row_matches_shape
  assert(load_items() == Ok([Item { label: "pear", qty: 3 }]))
```
