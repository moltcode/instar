# Instar coding reference

Write an `.ins` file with `fn main() -> Unit` and verify it through the native compiler.

```mermaid
flowchart LR
    A[".ins source"] --> B["check"]
    B --> C["test"]
    B --> D["run or build"]
```

## CLI and layout

Use Make, a C11 compiler, POSIX threads, and SQLite, libsodium, OpenSSL and zlib development files. Run `make` from the checkout. The `./instar` wrapper bootstraps missing build artifacts.

| Command | Effect |
|---|---|
| `./instar check app.ins` | Parse and type-check. Add `--json` for diagnostics on stderr. |
| `./instar run app.ins -- arg1 arg2` | Build and run `main`. Read arguments with `args()`. Index 0 is the executable. |
| `./instar test app.ins --filter name` | Run matching `test name` blocks in fresh runtimes. Omit the filter to run all tests. |
| `./instar build app.ins -o app --release` | Produce an optimized native executable. |
| `./instar api`, `./instar api std::sql` | List importable standard modules or inspect signatures. |
| `./instar deps app`, `./instar emit app.ins` | Show import edges or generated C. |

A file input compiles just that file plus imports. A directory target loads `src/*.ins` or falls back to top-level `*.ins`. Directory `check` and `test` also load `tests/*.ins`. Workspaces are manifest-free. Layout and imports replace an `instar.toml` manifest. Put entry points in `apps/app/src/main.ins` and shared code in `packages/lib/*.ins` or `packages/lib/src/*.ins`. Run/build the app directory and check/test the workspace root. Flat sibling packages also work.

Use `import std::text` for a standard module, `import lib` for a local package and `import lib::sub` for a module inside it. Imports are transitive and reject cycles and ambiguity. Declarations share the target's namespace and can be referenced before their definitions. Qualify library functions at declaration, e.g. `fn lib::name(...)`. Qualifiers on calls do not themselves load a module.

## Syntax and values

- Use two spaces per indentation level. A deeper line opens a block, peers are siblings and dedenting closes it. Use `//` for comments. Parentheses, brackets and braces delimit inline arguments and literals. Inside an inline block, separate multiple statements with semicolons.
- Declare a function with `fn name(arg: Type) -> ReturnType`. Its last expression is its value. Use `return value` for early exit. Generic parameters go after the name as in `fn identity<T>(x: T) -> T`. A function value has type `fn(Int) -> Int`. Closures use `|x| x + 1` or `|| 42` for zero arguments. Add a type annotation when context cannot infer the parameter types.
- Use `let x = value` or `let x: T = value` for an immutable binding. Use `var x = value` and `x = new_value` for reassignment. Translate mutable declarations from other languages to `var`. Use `let _ = expr` to discard a result deliberately.
- `Int` is checked signed 64-bit, `Float` is binary64, `Bool` is `true` or `false`, and `Unit` is `()`. Write decimals such as `42`, `1_000`, `2.5` and durations such as `250ms` or `1s`. Convert numeric types explicitly with `n.to_float()` or `x.to_int()`. The latter truncates and panics for NaN, infinity or overflow. Integer division truncates toward zero. Integer `**` panics on overflow or a negative exponent.
- `String` is UTF-8 and double quoted, with escapes such as `\n` and interpolation such as `"count {n}"`. Double braces escape interpolation. Convert with `text(n)` for an Int, `bytes(s)` for UTF-8 bytes and `utf8(b)` for `Option<String>`. Use `Bytes` for arbitrary binary data.
- `Option<T>` has `Some(value)` and `None`. `Result<T, E>` has `Ok(value)` and `Err(error)`. Postfix `?` unwraps success and returns early on `None` or `Err`. The enclosing function needs the same wrapper, and a Result needs a compatible error type. `user?.name` propagates `None` before accessing the field.
- `List<T>` and `Map<K, V>` are homogeneous immutable collections. Use `[1, 2]`, `{"a": 1}` and a type annotation for ambiguous `[]`, `{}` or `None`. Lists concatenate with `+`. List and map `get` return Option. Map `insert` and `remove` return a new map. Keys must be hashable. Floats and functions cannot be map keys. `Set<T>` comes from `std::set` and requires hashable elements.
- Declare `struct Name` with indented `field: Type` lines. Construct with `Name { field: value }`, read with `record.field`, and copy with `{ ..record, field: new_value }`. Optional fields may be omitted. Declare a tagged union with `type Name` followed by variants such as `Missing` or `Found(Int)`. Nullary variants are bare names.

## Control flow

- Use `if condition`, an indented body and optional `else if` / `else`. Supply both outcomes when taking the value. Boolean operators are `and`, `or` and `not`.
- `match value` takes indented `pattern => expr` arms. Multiline arm bodies indent again. Use `if condition` between a pattern and its arrow for a guard. Use `_` as the fallback when the coverage checker cannot prove exhaustiveness. Common patterns include `Some(x)`, `[]`, `[head, ..rest]` and `"--" + name`.
- For `for`-style traversal use `xs.each { ... }`, `xs.map { ... }`, `xs.keep { ... }`, `xs.find { ... }`, `xs.any { ... }`, `xs.all { ... }`, `xs.count { ... }`, `xs.sum { ... }` or `xs.sort { ... }`. The implicit item is `it`. Write `xs.map { |x| ... }` to name it. Sorting by a key is stable. Counted verbs such as `n.times { ... }` and `n.map { ... }` use indices from zero through `n - 1`.
- Use verbs in place of `for` and tail recursion in place of `while`. For `while`-style state, use a function with a base case and a direct self-call as the last expression. Direct self-tail calls reuse the stack frame. A verb block is inline, so `return` and `?` inside one leave the surrounding function.

## Actors, supervision and tasks

- `actor name(state: State) receives Msg` declares a process with mailbox type `Msg`. Inside, `receive` matches messages with indented arms and an optional `after 1s => ...`. End an arm with a tail transition such as `name(new_state)` to retain the PID and mailbox, or `stop` to exit.
- `spawn name(initial_state)` returns `Pid<Msg>`. `send(pid, message)` returns `Result<Unit, SendError>`. For a synchronous ask, use `call(pid, |r| Request(input, r), 1s)` returning `Result<Out, CallError>`. Put `Reply<Out>` last in the request variant. A request with only a reply field can pass the constructor directly. Every normal request path must consume the reply once with `reply(r, output)`. A business Result in the reply is nested inside the call Result.
- Use `Supervisor::start(opts, children)` or import `std::supervisor` for `supervisor::start(children)` with OneForOne, three restarts and a five-second window. Build a child with `ChildSpec::permanent("worker", || (spawn worker()).any())` assuming a zero-argument actor. `Supervisor::stop(pid)` stops its children too.
- With `std::task`, use `task::async(|| work())` and `task::await(job, 1s)` for `Result<T, String>`. One process can await a task. Use `task::cancel` or `task::parallel_map` when appropriate. Actor/call timeouts take `Duration`; socket and HTTP timeout parameters named `timeout_ms` take `Int`.

## Standard library lookup

Use `import std::<module>` for the rows below except the prelude. Qualify each function with its module name unless a different qualifier is shown. Use `./instar api std::<module>` and the corresponding file in [stdlib/](stdlib/) for exact signatures.

| Module | Entry points and contracts |
|---|---|
| [Prelude](stdlib/prelude.ins) | `print`, `eprint`, `assert`, `panic`, `args`, `sleep`, `env::get`, `os::cwd`, `os::capture`, `fs::read_file`, `fs::write_file`, `fs::list_dir`, `fs::exists`, `fs::mkdir_all`, `Map::new`, `List::build`, `Registry::new`, `Table::new`, `sys::info`. |
| list, map, set | `list::range(start, end)` excludes end. `list::at` panics out of range. `fold`, `zip`, `indexed`, `flatten`, `unique`, `tally`. Map has `keys`, `values`, `entries`, `merge`. Set has `empty`, `from_list`, `add`, `has`, `union`, `intersect`, `diff`. |
| option, result | `map`, `and_then`, `unwrap_or`. |
| text, bytes | `text::trim`, `split`, `lines`, `words`, `join`, `replace`, `parse_int`, `parse_float`, `lower_ascii`, `upper`, `slice`, `at`. Bytes has `builder`, `push`, `finish`, `concat`, `take`, `drop`, `read_u32_be`. Prelude byte `slice` returns Option. |
| math | Int `min`, `max`, `abs`, `clamp`, `gcd`, `lcm`. Float `sqrt`, `abs_f`, `min_f`, `max_f`, `clamp_f`, rounding, powers, logs, trig, `hypot`, `is_nan`, `is_inf`, `pi()`, `e()`. |
| rand | `int(low, high)` excludes high. `float()` gives [0, 1). `bool`, `bytes`, `choice`, `shuffle` also return Result. For reproducible tests, pass `seed(n)` to `next_int`, `next_float` or `next_bool` and reuse the draw's `state`. |
| regex | `is_match`, `find`, `find_all`, `captures`, `replace`, `replace_all`, `split` take pattern first and return Result. Spans are half-open byte offsets. Captures include group 0 and use None for absent groups. Replacements use `$0`, `$1`, `$$`. Class shorthands use ASCII. Dot matches one non-newline scalar. |
| compress | `gzip(bytes)`, `deflate(bytes)` (raw), `gunzip(bytes, max_output)`, `inflate(bytes, max_output)` return Result. The cap counts decoded bytes. |
| time, uuid | Time has wall `now_ms`, monotonic `mono_ms` and `mono_ns`, `format_iso`, `parse_iso`. Use `to_utc(ms)` and `from_utc(DateTime)` for UTC calendar conversion, `format(date, "%FT%T.%fZ")`, `add_days(date, days)`, `diff_ms(later, earlier)`, `sleep_ms`. UUID has `v4`, `v7`, `is_valid`. |
| args | `parse(command)` reads argv, `parse_from(command, argv)` takes the arguments after the executable. `args::Command` declares flags, options and subcommands. Handle `Ok(ArgsParsed(parsed))` or `Ok(ArgsHelp(text))`; `--` ends option parsing. |
| json, yaml | `json::decode` returns `Result<Json, String>`; `get`, `string`, `integer`, `bool` return Option. Use `json::from` to encode typed values into Json, `parse<T>` for text into T, `into<T>` for Json into T, and `encode` for Json into text. YAML has `parse` and `to_json`. |
| fs, fs_watch, path, cli | `fs::read_bytes`, `write_atomic`, `glob`, `walk`, `stat`, `temp_dir`, `open_ro`, `close`. Watch via `fs_watch::start(path, owner)` and `close`. Path has `join`, `normalize`, `basename`, `dirname`. CLI has `read_stdin_text(max_bytes)`, `write_stdout_bytes`, `exit`. |
| sql | `open`, `open_memory`, `close`, `exec`, `exec_batch`, `query_as<T>`, `query`, `transaction`. Bind parameters with `sql::i`, `s`, `b`, `f`, `null`. Use `exec_batch` for multiple statements. |
| net, http, ws | TCP/Unix sockets via `net::listen`, `connect`, `accept`, `read`, `write_all`, `close`. HTTP has `serve`, `send_json`, `get`, `post_json`, `request` (client URLs use `http://` or `https://`, with TLS 1.2+ and verified certificates). WebSocket has `accept`, `connect`, `recv`, `send_text`, `send_binary`, `close`. |
| url, encoding, crypto | `url::parse`, `parse_query`, `encode_component`, `decode_component`. Encoding has `hex_encode`, `hex_decode`, `base64_encode`, `base64_decode` and Base64url variants. Crypto offers `random_bytes`, `sha256_hex`, `secure_eq` and signing/verification. |
| process, pty, signal | `process::run`, `run_bytes`, `start`, `start_into`; `pty::open`, `resize`, `write`, `close`; `signal::trap_shutdown`, `shutdown_requested`, `wait_shutdown`. |
| supervisor, task, pubsub | `supervisor::named`, `start`; `task::async`, `await`, `cancel`, `async_stream`, `parallel_map`; `pubsub::start`, `subscribe`, `broadcast`, `shutdown`. |
| rpc, rpc_client, rpc_frame, rpc_session, router, etf | Phoenix wire support. Start with `rpc::serve`, `rpc::connect_json` or `rpc::connect_etf`, then `rpc::join` and `rpc::call`. The rpc module imports the helper modules. `router::call` and `router::run` dispatch typed requests. ETF has `encode` and `decode`. |

## Gotchas and bounds

- String `len()` and `find()` use UTF-8 byte counts. `std::text` string `slice(start, len)` and `at(i)` use zero-based Unicode scalar positions and panic out of bounds.
- Avoid traversing long lists by repeatedly matching `[head, ..rest]`. The bound suffix is copied, giving quadratic total copying. Use collection verbs or index-based traversal.
- JSON rejects duplicate keys and caps input at 4 MiB, 65,536 nodes and depth 128. Typed decoding ignores extra keys and maps missing or null optional fields to `None`. Use string keys for JSON maps.
- A target is limited to 4,096 files, 32 MiB of source, 64 KiB per line, one million tokens, 512 modules and 64 import levels. List literals allow 2,048 items. Split large generated functions at the 2,048 value-slot or 48 KiB native frame bound.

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
