# Instar

Instar compiles typed actors and services to native executables. Its parser, type checker, service expansion and C generator are written in Instar. A C11 driver handles files, packages and linking. The runtime uses C11 and assembly.

Start with [a named service](examples/service.ins), [typed RPC dispatch](tests/router.ins) or [an app with three packages](examples/workspace_gateway/).

See [LLM.md](LLM.md) for the coding-agent reference. Instar is licensed under the [MIT License](LICENSE).

```text
compiler/*.ins + stdlib/prelude.ins
     │
     ├── small C seed ──► stage 1 ──► stage 2 ──► compile itself again
     │                                  │            │
     │                                  └── compare generated C
     │
app.ins ──► scan + check ──► C ──► native app
                ▲                    ▲
           stdlib/*.ins        C runtime + assembly
```

The bootstrap runs only on the compiler sources. The native app runs independently of the compiler, C toolchain and BEAM.

## How Instar reads

Instar combines pattern matching with ordinary control flow. Indentation stands in for braces and semicolons.

```instar
fn read_words(words: List<String>, got: ParsedArgs) -> Result<ParsedArgs, String> match words
  [] => Ok(got)
  ["--", ..rest] => Ok(got.with_words(rest))
  ["--" + name, ..rest] if is_switch(name) => read_words(rest, got.with_switch(name))
  ["--" + name, value, ..rest] => read_words(rest, got.with_value(name, value))
  ["--" + name] => Err("missing value for --" + name)
  [word, ..rest] => read_words(rest, got.with_words([word]))

fn search(projects: List<Project>, query: String, limit: Int) -> ProjectPage
  let needle = query.trim().lower_ascii()
  let hits = projects.keep { not it.hidden and it.name.lower_ascii().contains(needle) }
  ProjectPage { total: hits.len(), projects: hits.take(limit) }
```

The [examples](examples/) and the [language tests](tests/natural.ins) are written this way.

```instar
fn grow(n)
  if n == 0: 0 else n + grow(n - 1)

fn main
  let words = "tea tea toast".words()
  words.tally().entries().sort(-_.value).each(print("{_.key} {_.value}"))
  print(3.sum(grow(4)))
```

A plain, private function can omit parameter and result types. The compiler
uses the same signature at every call and requires annotations when the
body and call sites leave types open. Entry points can use `fn main`, and
`fn()` in a type position means `fn() -> Unit`. Statement calls may discard
their values. A raw actor `call(...)` still requires explicit handling or an
explicit discard.

Inside a callback expression, `_` is the same item at each use. It can
appear under operators, calls, or string interpolation. The inline counted
verbs evaluate their expression every iteration, even without a placeholder,
as in `3.sum(grow(4))`. Matching user-defined methods keep precedence. Use `instar fmt --canonical` to shorten the entry
point and rewrite simple single-expression verb callbacks.

| Write | Meaning |
|---|---|
| A line followed by deeper lines | Opens a block. Lines at the same depth are statements, or rules, fields and variants. A shallower line closes the block. A line that ends or starts with an operator, comma or open bracket continues. Inline expressions inside brackets (`{ }` for records, maps, verb blocks, one-line `if` and closures) keep their own punctuation. |
| `fn f(x: T) -> R match x` | The whole body is one set of rules. |
| `[]`, `[a, b]`, `[first, ..rest]` | List patterns. `..rest` binds a copy of the remaining items, so recursion over `[first, ..rest]` copies O(n²) items in total. Use it on short lists such as arguments, and verbs on long ones. Rules on a list are complete once every length is covered. |
| `"--" + name` | Matches text that starts with `--` and binds the rest. |
| `pattern if test` | A `match` guard may call functions but can't reply. A `receive` guard stays a scalar test, because it runs while the mailbox is scanned. |
| `xs.each { }`, `xs.map { }`, `xs.keep { }`, `xs.find { }`, `xs.any { }`, `xs.all { }`, `xs.count { }`, `xs.sum { }` | `it` is the item; `\|item\| { }` or `{ \|item\| }` names it. Each block compiles inline into one native loop with no closure, and `return` and `?` inside it leave the function. A block may assign the function's `var`s. |
| `xs.sort { it.name }` | The items in order of what the block gives, smallest first. Items that give the same keep their order, so `xs.sort { it.name }.sort { -it.age }` puts the oldest first and equal ages by name. Text sorts by its bytes and NaN goes last. A map or a function has no order. |
| `n.times { }`, `n.map { }`, `n.sum { }` | An `Int` counts `it` from 0 up to `n - 1`. Counted verbs and list `each`, `sum`, `count`, `any` and `all` work inside `nonpreemptive`. |
| `f(rest)` as the last expression of `f` | A direct self-call in tail position is a jump, so it never grows the stack. Use it to retry, wait, page or read until done. |
| `and`, `or`, `not`, `else if` | Same as `&&`, `\|\|`, `!` and an `if` inside `else`. |
| `base ** exponent` | Checked `Int` power. Unary operators bind first, then `**`, then `*`, `/` and `%`. `2 ** 3 ** 2` is `2 ** (3 ** 2)`. A negative exponent or overflow panics, and `0 ** 0` is 1. |
| `a + b` on lists | Concatenation. |
| `map.insert(k, v)`, `map.remove(k)` | A new map that shares most of the old one, so growing a map one key at a time is cheap. Keys are read in the order they were first added. |
| `while cond`, `for x in xs`, `for i in start..end` | Statement loops support `break` and `continue`. Ranges exclude the end. A list yields elements, a Vec snapshots its elements on entry, and a map yields `(key, value)` tuples in insertion order. Native loops use the scheduler budget. Consume reply tokens outside loops. |
| `xs[i]`, `map[k]` | List, Vec and Bytes indexing panics out of bounds. Map indexing returns `Option<V>`. |
| `if let Some(x) = value` | Match a pattern in a conditional. Bindings are visible in the success block. |
| `Row { name, age }`, `{ ..row, name }`, `view.render(state)` | A field can take its value from a same-named local when constructed or updated. Calls use an applicable method first, then a callable field. |

## 1. Run a program

Use Make and a C11 compiler with POSIX threads, SQLite and zlib development files, libsodium 1.0.18 or newer, OpenSSL 1.1.1 or newer, and ICU for PostgreSQL password normalization. On Debian or Ubuntu, install `libsodium-dev libssl-dev zlib1g-dev libicu-dev`. On macOS, run `brew install libsodium openssl@3` and use the system ICU. The HTTPS and PostgreSQL tests use Python 3 and the `openssl` command to generate temporary loopback certificates. The runtime supports arm64 and x86-64.

Instar links libsodium for reachable `std::crypto` calls, OpenSSL for reachable HTTP client, PostgreSQL client, and TLS server calls, ICU for the PostgreSQL client, and zlib for reachable `std::compress` calls. UUIDs, `std::rand`, filesystem operations and WebSockets use the OS random source directly. Cross-builds need the corresponding headers and libraries in the target sysroot.

```sh
make -j3
./instar run examples/counter.ins
./instar run examples/service.ins
./instar run examples/mailbox.ins
./instar run examples/search.ins
./instar build examples/counter.ins --release -o bin/counter
bin/counter
```

The counter prints `Ok(7)`. The mailbox exits silently after 12 assertions. Search filters visible projects before computing the total and returning one page. Run `make` again after editing the compiler or runtime.

### Build for the browser

```sh
./instar build src/main.ins --target js -o app.mjs
./instar emit src/main.ins --target js
```

Load the generated file with `<script type="module" src="./app.mjs"></script>`.
The module runs `main` on load and includes the runtime helpers its functions use.
JavaScript builds use the existing Instar compiler and produce modules without invoking a C compiler.
The target supports plain data, collections, `std::html`, and the same typed JSON wire structs as native builds. Actors and native externs require a native target.
The JS tests in `make test` use Node.js and a DOM shim.

```instar
import std::dom

fn main() -> Unit
  let count = dom::signal(0)
  let button = dom::el("button", [], [dom::reactive_text(|| "Count {count.get()}")])
  let _ = dom::on(button, "click", |event| count.update(|n| n + 1))
  dom::mount("#app", button)
```

`dom::effect` returns a function that stops the effect. `dom::memo` caches
a read-only computed signal until a dependency changes. `dom::on` returns a
function that removes the event listener. Fetch and WebSocket handlers
receive typed responses and events through `std::dom`.

### Build a desktop app

[Fieldnotes](examples/desktop_app) builds a native task list with filters, a
scrollable list, text entry and a theme toggle. The [UI package](libraries/packages/ui)
exports `ui::row`, `ui::col`, `ui::text`, `ui::button`, `ui::input` and `ui::scroll`.
Chain methods such as `.gap(8)`, `.p(12)`, `.grow(1)` and `.on_click("save")` on
widgets. Pass a view and an action handler to `ui::run` from `main`.
The Instar actor owns the model, layout and hit-testing. Use stable IDs for
inputs and scroll views. The text field supports append, backspace, Enter to
submit, and paste, copy and cut of the whole field.

```sh
./instar pkg sync examples/desktop_app
./instar build examples/desktop_app -o bin/fieldnotes
bin/fieldnotes
bin/fieldnotes --capture bin/fieldnotes.png
bin/fieldnotes --capture-2x bin/fieldnotes-2x.png
./instar ui shot examples/desktop_app --out bin/fieldnotes.png --layout bin/fieldnotes.json --dark --input "draft=Ship Wave 4.9" --click add
```

On macOS, AppKit hosts a Metal window and CoreText supplies the glyph atlas.
Offscreen capture uses Metal without opening a window. On Linux, Vulkan
presents through X11 or XWayland and renders offscreen PNGs without a display
server. The renderer loads `libvulkan.so.1` at runtime and uses Cairo to
rasterize glyphs and assets. The default `INSTAR_UI_BACKEND=auto` tries Vulkan
and falls back to Cairo. Set `INSTAR_UI_BACKEND=vulkan` to require Vulkan or
`INSTAR_UI_BACKEND=software` to use Cairo. Set `INSTAR_UI_PROFILE=1` to log the
selected device and presentation mode.

On Debian and Ubuntu, install `libcairo2-dev`, `libx11-dev`, `pkg-config` and a
sans-serif font such as `fonts-dejavu-core` for the desktop tests in `make test`.

### Build a GPUI app

The [GPUI package](libraries/packages/gpui) uses Wave 4.5 for flex layout,
hit-testing, clipping and native painting. Compose views with `Element`,
`Render`, `AnyElement` and `AnyView`. Store shared view state in `Entity<T>`
and call `update` with the view's `Context` to schedule another frame. A
`FocusHandle` scopes key bindings to a pane. The live AppKit shell supplies
printable keys and named keys such as Return and Escape.

`App::spawn_task` and `TypedContext::spawn_task` run their bodies in Instar
actors. Use `AsyncApp::update`, `WeakEntity::update_async`, or
`AsyncWindowContext::update` to apply a short mutation on the UI turn. These
updates return an error when their target has closed or been released.
`Task::await_result` waits cooperatively for completion, and `Task::cancel`
cancels the work. Use `Entity::try_read` for liveness checks and
`App::try_global` to look up an optional global. A strong entity handle's
`read` returns its last initialized snapshot after release.

```sh
./instar pkg sync examples/gpui_demo
./instar test examples/gpui_demo
./instar ui shot examples/gpui_demo --input counter=return --layout bin/gpui.json --out bin/gpui.png
./instar ui shot examples/gpui_demo --input counter=return --click activity --input activity=return --click theme --out bin/gpui-dark.png
./instar run examples/gpui_demo  # Live desktop window
```

For this demo, `--input focus-id=key` focuses a pane and dispatches a keystroke.
The JSON includes the current focus, revision and visible layout boxes.
The PNG checks run without a window on macOS and Linux.
Pass `--scale 2` to capture at Retina resolution with the same logical layout.
Run `tests/gpui_scroll.sh` to measure the 500-row desktop view. On Linux,
`INSTAR_SCROLL_HZ=120` sends 120 scroll events per second and the script uses
Xvfb when `DISPLAY` is unset. Set `INSTAR_SCROLL_VIRTUAL=1` for the uniform list.
Register a GPUI `AssetSource` with `App::with_assets` to resolve `svg().path(...)`
within the app. Set `text_color(...)` to tint the SVG's visible pixels.
Use `Canvas::paint_tiled_image` to repeat a `RenderImage` at its logical size,
and `WindowOptions::unified_titlebar(true)` to extend macOS content under the
native window controls.
At this compiler version, list both `gpui` and `ui` in the app manifest so
the package loader resolves the dependency and native bridge.

The generated geometry types and constructors, RGBA and HSLA types and
conversion, and supported flex enums come from
[Zed GPUI at `56c528c`](https://github.com/zed-industries/zed/tree/56c528cfb6dbde41ff0f84bc202c18ce2b33dac1/crates/gpui)
under [Apache-2.0](libraries/packages/gpui/LICENSE-APACHE). The generator selects
those declarations from the Rust AST, lowers with `--target-wave 5`, and adapts
the float remainder in the color conversion. The Instar window, entity and
view integration is built over the existing UI shell.

```sh
cargo build --locked --release --manifest-path tools/rs2ins_ast/Cargo.toml
./instar pkg sync libraries/packages/rs2ins/cli
./instar build libraries/packages/rs2ins/cli -o bin/rs2ins-v2
python3 libraries/packages/gpui/transpile.py /path/to/zed/crates/gpui/src tools/rs2ins_ast/target/release/rs2ins_ast bin/rs2ins-v2
```

### Run the full-stack task board

The [task board](examples/fullstack_app) shares Instar wire types between a
native server and a reactive browser app. The server renders HTML, stores
tasks in SQLite and broadcasts CRUD changes to the Live board over WebSocket.

```sh
mkdir -p bin/fullstack-public
./instar build --target js examples/fullstack_app/apps/client -o bin/fullstack-public/app.mjs
./instar build --release examples/fullstack_app/apps/server -o bin/fullstack-server
./bin/fullstack-server bin/tasks.sqlite3 bin/fullstack-public 8080
```

Open `http://127.0.0.1:8080/` for the task editor or `/board` for the Live
board. Use port `0` to bind an available port and print it at startup.
`sh tests/fullstack.sh` builds both targets, checks the JavaScript with Node,
and verifies SSR, CRUD, Live updates and 1,024 simultaneous HTTP keep-alive
connections. It raises the soft file descriptor limit to 2,048 when needed.

### Services and typed requests

```instar
import std::router

struct Adjustment
  delta: Int

struct Balance
  total: Int

service ledger(total: Int)
  call apply(req: Adjustment) -> Result<Balance, String>
    if req.delta < 0 { return Err("invalid_delta") }
    total = total + req.delta
    Ok(Balance { total: total })

fn dispatch(p: Pid<LedgerMsg>, payload: Json) -> RpcReply
  router::call(payload, p, ledger::apply)
```

`ledger::start(0)` returns a PID. A `call` generates a typed request, one reply and a client function with a five-second timeout. Override it with `within 500ms` after the return type. A `cast` returns the send result. State persists across messages. Early `return` and `?` inside a call finish that reply and keep preceding state changes. A domain error and a failed actor call remain distinct. The router converts both into RPC responses. Use public error strings at this boundary.

Use `ledger::child(0)` for a permanent supervisor child. For a discoverable child, pass its start closure to `supervisor::named` and resolve the registry key on each request. The replacement PID can change after a crash. `./instar api examples/service.ins` prints the generated protocol and clients.

| Write | Meaning |
|---|---|
| `let newer = { ..old, name: "Ada" }` | Immutable record update. An explicit record name before the brace is optional. |
| `let settings = {"max": 8, "min": 1}` | Homogeneous map. |
| `var seen = {}`, `var found = []`, `var best = None` | The first use settles the type, such as `seen = seen.insert("a", 1)`. A binding that nothing settles is an error. |
| `"hi {user.name}, {tasks.len() + 1} left"` | Any expression that gives text or a scalar works in braces. Quotes inside it need a backslash. Double braces print braces: `{{id}}` prints `{id}`. A brace written as `\u007b` is always text. A brace without a partner is text, and so is one before a quote or punctuation, as in `{}` and `{"a": 1}`. Strings may span lines. |
| `text |> json::parse<Person>()?` | Evaluate once, pass as the first argument, then propagate an error. Arithmetic binds before pipes and comparisons bind after them. |
| `let name = user?.name` | Return `None` from an Option function when the user is absent. |
| `sql::query_as<Row>(db, "SELECT id FROM jobs WHERE id = ?", [Integer(id)])` | Bind data separately from SQL and decode rows into the declared shape. |
| `with Arena { json::parse<Person>(raw)? }` | Run any block, function, actor or service with an ambient allocator (`Heap`, `Arena`, `Pool`, `Fixed(n)`, `Ring(n)`, `TurnArena`) without passing allocator arguments; escaping results promote automatically. A `Fixed` or `Ring` block counts in full against `max_heap_bytes`, and so do queued messages, replies, registered `Registry` keys and any `Table` the actor owns (moving with the table if an heir takes over). A single allocation larger than the limit ends the actor at once; otherwise the limit is judged at polls after collecting dead data. |

The [language tests](tests/language.ins) cover nested data, optional fields and generic functions. A generic function that compares, hashes or sorts a `T` accepts only types that allow it, so passing a function, a Float map key or a map to sort by is a compile error at the call. `json::parse<T>` reads text and `json::into<T>` reads a Json value. They return `Result<T, String>`. Extra keys are ignored. Missing and null optional fields yield `None`. Record literals can omit optional fields too. A required field with the wrong shape yields an error. `json::from` encodes a record by field name, a union as `{"tag":"Login","fields":[...]}`, and `None` as null. Use `json::params(request)` to omit `None` fields when a receiver supplies defaults. Present values such as `Some(false)` and `Some(Null)` are retained. Maps require string keys. Generic codec functions need a concrete shape at the call site. Pass type arguments explicitly when they cannot be inferred from inputs. Generic codecs inside closures and mutually recursive generic codec helpers have restrictions.

## 2. Find, check and test

| Command | What it does |
|---|---|
| `./instar api` | List the importable standard modules. |
| `./instar api std::sql` | Show public signatures. A package name, directory or file also works. |
| `./instar deps examples/workspace_gateway` | Follow imports and show each dependency edge once. |
| `./instar index [TARGET] [--json]` | Build or incrementally refresh the mtime/size-cached code index under `bin/`. |
| `./instar map [TARGET] [--json] [--symbol NAME]` | Print a compact `<60`-line architecture map, file outline with line numbers, or zoomed source for `--symbol`. |
| `./instar search [QUERY] [TARGET] [--kind K] [--callers NAME] [--imports PKG] [--limit N] [--json]` | Ranked index search (`exact > prefix > substr > sig > doc > route`), call-site lookup, and importer lookup. |
| `./instar ui shot <APP> [--out frame.png] [--layout out.json] [--width W] [--height H] [--dark] [--click id] [--input id=text]` | Render a `ui::run` app headlessly to PNG and compact JSON layout/hit-box tree. |
| `./instar find --kind fn sql::query_as stdlib` | Locate a qualified declaration. |
| `./instar find Put examples` | Find the variant, receive pattern and call sites, skipping comments and strings. |
| `./instar find --json --kind receive Put examples` | Limit the lexical search to receive arms and return one JSON object per hit. |
| `./instar check --json examples/mailbox.ins` | Type check without invoking the C compiler. Diagnostics go to stderr with a code, 1-based line and byte column, and a zero-based half-open byte range. |
| `./instar emit examples/counter.ins` | Print the native compiler input. |
| `./instar test` | Compile the current project and its tests once, then run each test in a fresh runtime. An empty selection fails without starting `main`. |
| `./instar test tests/actors.ins --filter preemption` | Run only tests whose names contain the filter. Changing the filter reuses the compiled suite. |
| `make selfhost` | Check that successive compiler generations emit identical C. |
| `make test` | Check self-hosting, the runtime, compiled examples, debug and release tests, diagnostics, search, world suite and cache invalidation. |
| `make bench` | Report first calls and nine timed samples for the developer loop, then run the gateway benchmark. Each build sample invokes the native compiler. |
| `make versus` | Compare Instar with Python, Go and Rust on the same [small programs](tests/versus/): tokens, compile time, run time and peak memory. Takes about a minute. Needs `uv`, Go and Rust, and downloads the pinned tokenizer once. |
| `make bench-libs` | Measure library throughput, source size, fresh check and release build time, native run time and peak RSS. Rust and tokenizer tooling are optional. |
| `make bench-gateway` | Measure 1,000 sequential `projects:list` calls after 50 warmups in the release build. Report median, p95 and p99. |

The compiler heap defaults to 8192 MiB. Set `INSTAR_COMPILER_HEAP_LIMIT_MB`
to a positive decimal integer to lower the limit. Invalid settings use the default.

The [gateway test](examples/workspace_gateway/apps/gateway/tests/e2e.ins) runs two Instar clients and the server in one process. One client writes a project and renames it. The other receives both invalidations. Each timed call encodes the request, crosses a loopback ETF WebSocket, reads one row from SQLite, decodes the typed reply and checks its contents. This measures a warm local read with one request in flight.

### Benchmark a library

`make bench-libs` runs the Rust tree and subset fixtures through [rs2ins](libraries/packages/rs2ins/), then checks, builds and runs the ports. It also measures rejection of the bank and primes fixtures and runs [csvstat](libraries/packages/csvstat/) on a 20,000-row log. The scorecard reports bytes and lines, plus native comparisons when `rustc` is available. Set `RUSTC` to a compiler path if needed. To include `o200k_base` token counts, run `make bench-libs BENCH_PYTHON='uv run --no-project --with tiktoken==0.12.0 python'`.

From a workspace that contains [benchkit](libraries/packages/benchkit/), pass a callback to `benchkit::run` with the number of warmup calls, timed samples and calls per sample.

```instar
import benchkit

fn report(work: fn() -> Unit) -> Unit
  match benchkit::run("my workload", 10, 100, 5, work)
    Ok(stats) => print(benchkit::table([stats]))
    Err(reason) => eprint(reason)
```

Use `benchkit::json(stats)` for machine-readable results. Run `./instar run libraries/apps/csvstat_cli -- events.csv` for a JSON summary of headerless `key,integer` records. The library accepts quoted fields on one physical line, tracks invalid and filtered records separately, and ranks the top groups by sum.

### Connect an editor

Configure your editor to launch the absolute path to `instar` with the
argument `lsp` for `.ins` files. The server uses stdio framing and UTF-16
positions from the [Language Server Protocol](https://microsoft.github.io/language-server-protocol/specifications/lsp/3.17/specification/).
It accepts full document updates, reads other open buffers when following
imports, and publishes checker diagnostics and quick fixes. Formatting
uses `instar fmt`. Go to definition and hover use the compiler’s lexical
symbol search, including qualified declarations in imported modules.

### Repair and query a package

`instar check --json` writes one JSON object per diagnostic to stderr. Each
object has a severity, a 1-based byte-column span, and a zero-based half-open
byte range. Type mismatches include `expected_type` and `found_type`. Unknown
names include candidates ranked by edit distance when available. Each
`fix_its` entry gives a file, byte range, replacement, title, and safety flag.
A clean JSON check may also report unused bindings as warnings.

```sh
./instar check --fix --dry-run --json service
./instar check --fix --json service
./instar query outline --input service --json
./instar query callers service::answer --input service --json
./instar query context service --symbol service::answer --dense
```

The fixer type-checks all proposed edits together before writing any file.
Dry runs report the verified edits on stdout. Applying a batch stages
each file and uses atomic per-file replacement with rollback on write failure.

`query` supports `outline`, `defs`, `refs`, `callers`, `callees`, `types`,
`effects`, and `impact`. It defaults to the current package and accepts
either a short or qualified symbol. JSON results are an array of source
locations with resolved names, types, and enclosing declarations where
available. `effects` follows resolved calls to collect compiler-observed
operations, including actor transitions and native calls. `impact`
walks reverse references and calls transitively. The cached graph is
refreshed when the compiler or any source in the resolved package changes.

The dense context query prints the selected function's source and one
compact signature per directly referenced function and named type. For
example, a record appears with its field types and a union with its
variants. A `!` suffix lists compiler-observed effects reachable from a
callee. A `!` line after the selected function lists its reachable effects.
Pass a source file or package directory for `INPUT`. Short function names
must resolve uniquely in that input.

### Split a service across files

Pass a directory to `check`, `emit`, `build`, `run` or `test`. Instar looks for `src/*.ins` and falls back to top-level `*.ins` files if it finds none. Both `check` and `test` include `tests/*.ins`. Use `check service/src` to check only the service code. Files in a module share one scope and can reference declarations in any order. Standard library imports are explicit, and an error names the one that a call or a type lacks. Diagnostics point to the original file. A single file argument still compiles just that file.

```sh
mkdir -p service/src service/tests
printf 'fn answer() -> Int\n  42\n' > service/src/value.ins
printf 'fn main() -> Unit\n  print(answer())\n' > service/src/main.ins
printf 'test value\n  assert(answer() == 42)\n' > service/tests/value.ins
./instar check --json service
./instar run service
./instar test service
./instar find answer service
```

### Workspaces without manifests

```text
apps/gateway/src/main.ins   import store          → packages/store/*.ins
packages/store/store.ins    import models         → packages/models/*.ins
                            import shared::time   → packages/shared/time.ins
                            import std::sql       → stdlib/sql.ins
```

A package name selects one folder in the workspace root, `apps/` or `packages/`. A module selects one file or subdirectory inside that package. Flat sibling packages work too. Imports are local and transitive. The resolver rejects ambiguous directories and cycles. In a module that uses `pub`, only declarations marked `pub` are visible to other modules and listed by `instar api`. The modifier applies to functions, structs, union types, actors, services and extern functions. For example, `pub fn get(...)` in `store` exports `store::get`. A submodule such as `store::cache` exports `store::cache::get`, which callers can also write as `cache::get` when the short name is unambiguous. Files in the same module can use private declarations and refer to their own public declarations by their local names. A module without any `pub` declarations keeps the shared namespace and its existing qualified names, such as `fn store::get(...)`.

At a workspace root, `check` and `test` visit packages separately. Build or run a specific app when there are multiple entry points. Test filters select across packages. Each target compiles its reachable source as a unit. Editing an imported file invalidates that target. The driver compares exact source bytes, build flags and toolchain file metadata before reuse. A flat project has one cache each for run and test. Workspace checks, tests and runs each use eight on-disk slots. Builds can reuse a run binary. Cache collisions can cause recompilation.

```sh
./instar check examples/workspace_gateway
./instar test examples/workspace_gateway
./instar find --kind service project_store examples/workspace_gateway
```

### Pin external packages

Add an optional `instar.toml` at the workspace root. The manifest accepts
`name` and `version` strings under `[package]`, plus inline dependency tables
with either `path` or `git` and `rev`. Dependency keys are Instar import names.
Use paths relative to the manifest or absolute paths.

```toml
[package]
name = "dashboard"
version = "0.1.0"

[dependencies]
shared = { path = "../shared" }
widgets = { git = "https://example.org/widgets.git", rev = "refs/tags/v1.2.0" }
```

Run `instar pkg sync` from that workspace or pass its directory. Sync sets up
local path links and detached Git checkouts in `.instar/deps/`. Commit the
generated `instar.lock` with the manifest. It records the requested Git ref
and resolved commit SHA. Sync reuses that SHA while the URL and ref stay the
same. Change `rev` to a new ref or commit to update a dependency.

Imports inside a dependency can use that package's own manifest. Its path
dependencies resolve relative to that manifest, and its Git dependencies
use its own `instar.lock` and cache. Run `instar pkg sync` from the package
that declares a Git dependency to populate its cache. Builds and checks read
local sources, and sync handles network access.

### Native package adapters

Add these sections to the manifest beside a package's source directory. The
common section combines with the section for the build target.

```toml
[native]
sources = ["native/adapter.c"]
include_dirs = ["native/include"]
libs = ["z"]

[native.darwin]
sources = ["native/apple.m"]
frameworks = ["Foundation"]

[native.linux]
pkg_config = ["libudev"]
```

Sources and include directories are relative to that manifest. They must
stay inside the package after resolving symlinks. The driver accepts C sources
on both platforms, and Objective-C sources and frameworks on Darwin.
`libs` takes bare linker names such as `z` for `-lz`. `pkg_config` takes installed
package names and accepts include and library search paths, preprocessor
definitions, libraries, `-pthread`, and Darwin framework flags. For a cross
build using pkg-config, set `PKG_CONFIG` to an executable configured for the
target sysroot.

For `pub extern fn add(a: Int, b: Int) -> Int` in `store::cache`, implement the
qualified symbol in C or Objective-C. The import name supplies the package
prefix, so use the dependency key that matches the adapter's symbols.

```c
#include <instar_ffi.h>

V store_cache_add(int argc, V *args) {
    (void)argc;
    return instar_ffi_int(instar_ffi_as_int(args[0]) + instar_ffi_as_int(args[1]));
}
```

`instar build`, `instar run`, and `instar test` compile adapters from the entry
manifest and all imported workspace and resolved manifest packages. Objects
are reused from `bin/native` when their preprocessed sources and compiler
arguments match. Native builds relink on each invocation. Cross-package
dependency resolution still uses the workspace's root manifest and lock.
Single-file adapters can also use `--link` with up to 16 C, object, or archive
files.

Native code is trusted to honor the declared signature, keep live values
rooted across allocation, and avoid blocking the scheduler. The public
bridge documents borrowed views and `instar_ffi_send_raw`, which copies a
message into a local actor's mailbox. External event sources must quiesce
before runtime shutdown and send values matching the receiving actor's
message type. [C bridge](include/instar_ffi.h) · [Native package fixture](tests/native_ffi.sh)

**Bounds.** Source discovery grows with the number of files, modules and import levels. Each target admits up to 256 MiB of combined source and 64 KiB per line. Token positions use three 32-bit integers each. The compiler limits managed heap objects to 1 GiB. Generated functions have at most 2,048 value slots of 16 bytes each and a stack frame of 48 KiB, which the C compiler checks during a build. Split a function that goes over. A list literal has at most 2,048 items.

## 3. The standard library

```instar
import std::list
import std::text

fn main() -> Unit
  let names = "Instar,Actor,Mailbox".split(",")
  let matches = names.keep { it.lower_ascii().contains("a") }
  print(matches.take(2).join(" / "))
```

| Source | Available operations |
|---|---|
| [Prelude](stdlib/prelude.ins) | Checked Int arithmetic, Option, Result, immutable List and Map, text and bytes, process calls, supervision, Registry, Table, files, environment and diagnostics. `Int.to_float()` converts to binary64. `Float.to_int()` truncates toward zero and `Float.round()` rounds ties away from zero. Both return Int and panic on NaN, infinity or an out-of-range result. An `Ordered` Table and `range` sort lists item by item, records by their fields in declared order, and variants by name and then payload. A key that holds a map has no order and panics there. |
| [list](stdlib/list.ins) | Range, map, fold, sum, reverse, take, drop, first and last. `min()` and `max()` require ordered elements and panic on an empty list. `unique()` and `tally()` require hashable elements and preserve first occurrence order. `zip(ys)` returns `Pair<A, B> { first, second }` entries through the shorter list. `indexed()` returns `Indexed<T> { index, value }` entries starting at zero. `flatten()` joins one level of nested lists. The prelude supplies find, filter, contains, any and all. |
| [text](stdlib/text.ins) | Trim ASCII whitespace, split, replace, join, lines, words, ASCII lowercase, Unicode uppercase and numeric parsing. `parse_float()` returns `Option<Float>` and accepts signed decimal text with an optional exponent. Whitespace, junk and non-finite results yield `None`. `split`, `lines` and `words` keep equal parts shorter than 64 bytes once. `lines` drops a single trailing `\n` or `\r\n`, and `words` splits on runs of ASCII whitespace. `find` and `len` count UTF-8 bytes, so `"λa".find("a")` is `Some(2)`. |
| [math](stdlib/math.ins) | Integer min, max, abs, clamp and gcd. `math::sqrt(x)` takes a Float and returns a Float. Negative inputs yield NaN. |
| [bytes](stdlib/bytes.ins) | Safe slices and big-endian 16-bit reads. |
| [option](stdlib/option.ins) and [result](stdlib/result.ins) | Map, chain with `and_then`, or supply an explicit fallback with `unwrap_or`. |
| [json](stdlib/json.ins) | Decode into a closed union, distinguish missing from null, read fields and encode explicit wire records with `json::from`. The codec rejects duplicate keys and bounds messages to 4 MiB, 65,536 nodes and depth 128. |
| [map](stdlib/map.ins) and [set](stdlib/set.ins) | Keys, values, entries, merges and set operations, as in `m.entries()` and `a.union(b)`. |
| [supervisor](stdlib/supervisor.ins) and [task](stdlib/task.ins) | Named children, monitored tasks, bounded streams and timeouts. `max_restarts` goes up to 65,536. A supervisor outlives any child's exit within that limit and stops its children when it stops for any reason. One process can await a task. A second one that tries gets an error or its timeout, and the task goes on. A result that nobody awaited goes when the task's creator ends. |
| [sql](stdlib/sql.ins) | SQLite connections, parameterized statements, typed rows, pagination and transactions. `sql::exec_params` and `sql::query_params` accept `sql::blob(bytes)` alongside scalars wrapped with `sql::value(json)`. `sql::query_blob` reads one column as `List<Option<Bytes>>`. JSON queries return BLOBs as base64 strings and report invalid UTF-8 in TEXT. Use `sql::exec_batch` for a script. |
| [pg](stdlib/pg.ins) | PostgreSQL 3.0 connections, cleartext and SCRAM-SHA-256 authentication, parameterized `$1` queries, typed rows, transactions, supervised pooling and LISTEN/NOTIFY. |
| [migrate](stdlib/migrate.ins) | Run versioned SQLite and PostgreSQL scripts in order and record them in `_instar_migrations`. Each call applies its pending versions in one transaction. The scripts leave transaction control to the migration runner. |
| [net](stdlib/net.ins), [http](stdlib/http.ins) and [ws](stdlib/ws.ins) | TCP, HTTP, server-sent events and WebSocket client and server primitives. HTTP client URLs support `http://` and `https://`. HTTPS uses TLS 1.2 or newer, validates the certificate against OpenSSL’s default CA store, and checks that the certificate matches the URL hostname or IP. Set `SSL_CERT_FILE` to use a custom CA bundle. HTTP refuses a message whose body length is ambiguous, a header line that does not end in CRLF, and any URL, header or event name that could start another line. The client sets `Content-Length` and `Transfer-Encoding` from the body and rejects them as custom headers. WebSocket text must be valid UTF-8. Once a request or frame is refused or cut off, later HTTP and WebSocket reads on that connection fail, because the next byte is still part of it. |
| [web](stdlib/web.ins), [log](stdlib/log.ins) and [metrics](stdlib/metrics.ins) | Typed HTTP routes and middleware, structured stderr logging and Prometheus counters, gauges and latency histograms. |
| [rpc](stdlib/rpc.ins), [router](stdlib/router.ins), [etf](stdlib/etf.ins) and [pubsub](stdlib/pubsub.ins) | Phoenix v2 JSON and binary frames, typed handlers and topic broadcasts. A client joins up to 64 topics. Its timeouts include any pings and pongs that arrive meanwhile. |
| [process](stdlib/process.ins) and [pty](stdlib/pty.ins) | Owned subprocesses, output events and interactive terminals. The owner must be running, or the start is an error. Invalid UTF-8 in captured output becomes U+FFFD. |
| [fs](stdlib/fs.ins), [fs_watch](stdlib/fs_watch.ins) and [path](stdlib/path.ins) | Atomic writes, tree walking, globs, change events and paths. A path with a NUL byte is an error, and so is watching for an owner that is not running. |
| [encoding](stdlib/encoding.ins), [url](stdlib/url.ins) and [yaml](stdlib/yaml.ins) | Hex, Base64, URLs, query parameters and configuration parsing. `url::parse` refuses control characters, a space in the host, and a user name or password. YAML reads JSON too and nests up to 48 levels. It reports anchors, aliases, tags, control characters and values that span lines as errors, except `|` and `>` text. Text that holds `: ` needs quotes. A second document after `---` is an error, and nothing after `...` is read. |
| [time](stdlib/time.ins), [uuid](stdlib/uuid.ins) and [crypto](stdlib/crypto.ins) | Clocks, identifiers and cryptographic primitives. |

The [network and storage tests](tests/stdlib_net_sql_crypto.ins) run a Phoenix-compatible server from Instar and exercise both wire formats. The [system tests](tests/sys_stdlib.ins) exercise child ownership, PTYs and watch events.

Use `rpc::serve_with(opts, config, handler)` with `rpc::default_config()` to configure the Phoenix listener.

- Set `ws_routes` to a list of `RpcWsRoute { path, etf_only }` records. The defaults accept JSON and ETF at `/socket/websocket` and `/api/socket/websocket`. An ETF-only route replies to text frames with an ETF `phx_reply` error whose reason is `invalid_frame` and keeps the connection open.
- The server takes the first nonempty credential from `?token=`, `?auth_token=`, and `Authorization: Bearer`, in that order. Set `validate_token` to a function that checks the selected credential to allow multiple tokens. It receives `None` when the request has no credential. A local development listener can explicitly accept `None` with this hook and bind to loopback.
- Include patterns like `room:*` in `allowed_topics` to permit joins by prefix. An `on_join` hook can return `Ok(RpcJoin { payload, topics })` to set the join reply payload and add PubSub subscriptions, or `Err(payload)` to reject a join. Extra subscriptions remain active while any joined channel uses them. Pushes retain the broadcast topic.
- Provide `on_http` to serve other requests on the same listener. Return `true` after writing a response or finishing an event stream, or `false` to let the listener send a 404. The built-in `/health` and `/api/health` routes run first.

RPC handlers run concurrently and replies carry the initiating message ref. A top-level binary ETF payload reaches the handler as Base64 `Text`. Use `rpc::decode_binary_payload(payload)` to recover the bytes.

Use `pg::connect(url)` with a `postgres://` or `postgresql://` URL, or `pg::connect_opts(opts)` with `pg::Options`. The default `sslmode=prefer` tries TLS first and allows plaintext if the server declines TLS. `require` requires TLS 1.2 or later and checks the server certificate and name. Both TLS modes use OpenSSL's trust store unless you supply a CA with `ca_file` or `SSL_CERT_FILE`. Cleartext password authentication requires TLS or an explicit `sslmode=disable`.

PostgreSQL boolean, integer, float and JSON columns decode to the corresponding JSON values. Other column types, including exact-decimal `numeric`, use PostgreSQL's text representation. `pg::pool_with` runs its callback on the worker that owns the connection, then resets the session. Use a dedicated connection for subscriptions that stay active across calls. The [database tests](tests/pg.ins) show these APIs.

`http::serve_tls(host, port, cert_pem_path, key_pem_path, handler)` serves HTTPS with TLS 1.2 or newer. HTTP/1.1 connections can stay open between requests, and handlers can upgrade them with `ws::accept`. `web::serve_tls` takes a router in place of the handler. Supply a PEM certificate chain with the leaf certificate first, and a matching PEM private key readable without a passphrase.

Add `log::middleware()` with `web::use` for one event per request with method, path, handler status, duration in milliseconds and request ID. The default environment configuration is `INSTAR_LOG_LEVEL=info` and `INSTAR_LOG_FORMAT=json`. Levels are `debug`, `info`, `warn` and `error`, and `logfmt` is the other format. Use `log::with_fields(log::logger(), fields)` to attach a `Map<String, Json>` to events from a scope.

Add `metrics::middleware()` for HTTP request counts and handler latency. Mount `metrics::handler()` at `GET /metrics` to expose those samples alongside actor, scheduler, heap, mailbox and uptime gauges plus application samples. Update application samples with `metrics::counter(name, delta)`, `metrics::gauge(name, value)` and `metrics::observe(name, seconds)`. The registry holds up to 4,096 metric families including the built-in HTTP metrics. Application names use ASCII letters, digits and underscores with a letter or underscore first. The `instar_` prefix and histogram suffixes `_bucket`, `_count` and `_sum` are reserved.

With `std::text`, `slice(start, len)` and `at(i)` use zero-based Unicode scalar positions and panic on invalid ranges. `reverse()` and `chars()` also work one scalar at a time. `upper()` uses Unicode 16.0 default uppercase mappings, including expansions such as `"ß".upper() == "SS"`. `pad_left(width, fill)` repeats and truncates the fill at scalar boundaries and requires a nonempty fill when padding. Padding leaves strings already at least as wide as requested alone. `repeat_text(n)` requires a nonnegative count. Repetition and padding cap new strings at 32 MiB, and `chars()` caps its list at 4,194,304 elements.

The list result types also have qualified names, `list::Pair` and `list::Indexed`. Use those names when your code declares its own `Pair` or `Indexed`.

See [library tests](tests/library.ins) and [actor tests](tests/actors.ins) for executable examples. A request variant ends in one `Reply<T>`. Every normal handler path must reply exactly once before moving to the next state. A tail transition keeps the PID and mailbox. The compiler also accepts local `var`, assignment and early `return` in addition to immutable `let`.

### Non-preemptive computation

```instar
fn sum_to(count: Int) -> Int
  nonpreemptive
    count.sum { it }
```

`nonpreemptive { ... }` holds the actor's scheduler worker until the block exits. The compiler emits native scalar operations without scheduling or GC polls inside the block, keeps checked integer arithmetic including `**`, and polls at the outer boundary, including on `return` and `?`. Other workers continue independently. Keep the work bounded by choosing a small input or processing large inputs in batches outside the block.

The block supports local bindings, counted verbs, branches, scalar operators, reads of existing record fields, `len` on existing strings, bytes, lists and maps, and `assert`. Heap allocations, user and foreign function calls, and actor operations are compile errors inside the block. Use `--release` to let the native compiler optimize the loop.

## 4. Runtime and boundaries

The [runtime](runtime/README.md) runs a lock-free round-robin pool of `ncpu` sharded scheduler worker boxes (one OS thread per active box, lazy-started, overridable via `INSTAR_WORKERS`, `RtConfig.workers` or `SpawnOpts.worker`), a separate blocking work pool and isolated per-actor generational + bounded-slice incremental heaps with O(1) transit-heap page splicing on cross-worker messages, zero-copy reference-counted binaries (`>= 64 B`) and ambient lexical/turn allocators. A variant without fields is a constant and takes no memory. While one waits in a mailbox, its place in the queue counts against `max_heap_bytes`. A function that allocates nothing, loops or not, and calls only such functions is compiled without a scheduler poll on entry. Its loops still count towards the turn, and a call tree of more than about 32 steps polls again. The default actor stack reserves 256 KiB of virtual address space. The compiler checks actor transitions and direct self-tail recursion. Mutually recursive ordinary functions still consume stack. Generic code uses a common tagged representation. Pattern coverage is conservative for nested patterns, so a complete set of narrow cases may need a final catch-all. Search is token-based and cannot disambiguate every shadowed reference.

Network distribution and two-version replacement are C-level experiments. Treat the native networking code and the integration with libsodium as experimental pending independent review.
