# Instar ecosystem packages

Five MIT-licensed packages use the Instar workspace resolver and standard library.

```mermaid
flowchart LR
  App[Instar application] --> Auth[auth and OAuth]
  App --> Validate[validate]
  App --> S3[s3]
  App --> Jobs[jobs]
  App --> UI[ui_kit]
  Auth --> AuthIO[Web, crypto and SQLite]
  Validate --> Json[Typed JSON]
  S3 --> Http[HTTP and SigV4]
  Jobs --> Sqlite[Actors and SQLite]
  UI --> Html[HTML and Live]
```

Import the package by name from a workspace with these packages under `packages/`. For an external workspace, use a path dependency in `instar.toml`. Run `./instar api libraries/packages/<name>` for the full signatures and `./instar test libraries/packages/<name>` for its tests. See the [MIT license](../../LICENSE).

| Package | Entry points | Behavior |
| --- | --- | --- |
| [auth](auth/src/auth.ins) | `credentials`, `set_password`, `verify_password`, `session_cookie`, `jwt`, `session`, `require_role`, `principal` | Open the credential store with a SQLite handle. Use a random 32-byte cookie key and a `__Host-` cookie name. Pin the issuer and audience for bearer sessions. Register `web::csrf` on state-changing cookie routes. |
| [OAuth](auth/src/oauth.ins) | `auth::oauth::begin`, `auth::oauth::exchange` | Store each attempt server-side with the initiating browser session. Atomically consume it before exchange. Attempts expire after ten minutes and bind to the client, token endpoint, and redirect URI. The helper returns the provider's token JSON. Complete provider-specific identity verification before issuing an app session. |
| [s3](s3/src/s3.ins) | `sign`, `get_object`, `put_object`, `head_object`, `delete_object`, `list_objects`, `presign` | Pass raw keys and query components. Use the bucket region for AWS, `auto` for R2, and the configured region for MinIO. Set `path_style` for an R2 account endpoint or a path-style MinIO deployment. Pass `next_token` back unmodified. Object bodies use the stdlib's 64 MiB buffered HTTP limit. |
| [jobs](jobs/src/jobs.ins) | `open`, `enqueue`, `claim`, `finish`, `dead_letters`, `schedule`, `drain` | Supply a worker callback for automatic dispatch, or `None` for manual claims. SQLite stores attempts, scheduled times, and leases. Effects should be repeatable because a worker can finish its work and exit before completion is recorded. |
| [validate](validate/src/validate.ins) | `field`, `errors`, `input<T>`, `json<T>` | Declare field rules, then decode into a typed result. Error paths are lists of field names and zero-based array indexes. Text lengths count Unicode scalars. Rules skip missing or null values unless marked `Required`. Use `IntRange` for exact integer bounds. |
| [ui_kit](ui_kit/src/ui_kit.ins) | `field`, `data_table`, `modal`, `toast`, `nav_bar`, `tabs`, `pagination` | Include `browser_script()` once, or serve `browser_js()` as a script asset. Use unique widget IDs. A Live tab event carries its zero-based index in `payload.value`. Navigation accepts local root-relative URLs. |

Automatic job workers renew leases while running. Manual workers complete within `lease_ms`. Use the same concurrency setting for queue handles sharing one file. Retries double from `retry_ms` up to one hour. `EveryMs`, `DailyUtc`, and `WeeklyUtc` schedules persist across restarts and coalesce missed occurrences into one job. `drain` stops new claims and waits for active work. Pending work stays in SQLite for the next start.

The signer has AWS's published GET, PUT, and presign vectors plus a binary loopback lifecycle test. The auth package exercises the RFC 7636 S256 vector and the public and confidential client token exchanges over loopback. The UI package checks markup, Live events and patches, and keyboard and dialog focus with Chromium. [AWS header signing examples](https://docs.aws.amazon.com/AmazonS3/latest/developerguide/sig-v4-header-based-auth.html) · [AWS presigning example](https://docs.aws.amazon.com/AmazonS3/latest/developerguide/sigv4-query-string-auth.html) · [RFC 7636 Appendix B](https://www.rfc-editor.org/rfc/rfc7636#appendix-B) · [ARIA tabs pattern](https://www.w3.org/WAI/ARIA/apg/patterns/tabs/) · [ARIA modal dialog pattern](https://www.w3.org/WAI/ARIA/apg/patterns/dialog-modal/)

## Wave 4.6 language friction

| What surfaced | How the packages handle it |
| --- | --- |
| A package test that imports its own package gets `L200 import cycle`. Types that are local in that test take their local names, while imported public types and tagged constructors require package qualifiers. | Let the test runner load package sources implicitly. Use `Principal` and `SessionSource::CookieSession` inside auth, and `web::JwtSigningKey::JwtHmacKey` for the imported union. |
| Calling `.unwrap_or` on an `Option` needs `std::option`, even when the optional value comes from an imported stdlib API. A transitive import may hide the dependency until the module is compiled alone. | Import `std::option` directly where the method is used. |
| A bare lambda as an indented function body failed to parse. Bare constructors also work in `call` but fail as `monitor` callbacks. | Give escaping middleware lambdas an expected type or an explicit return. Spell out `\|reason\| JobWorkerDown(reason)` at the monitor boundary. |
| Multiline closures opened with braces still require statement separators. Starting the next line with a tuple can also parse as a call on the preceding expression. | Use semicolons inside the SQL transaction callback and an explicit `return` where a tuple starts a new statement. |
| `monitor` requires an actor body, and `after` is reserved in local bindings. | Register the worker monitor in the runner actor. Use `next_offset` in the S3 parser. |
| Interpolating `CallError` or `ExitReason` requires an explicit conversion. Runtime integer milliseconds also cannot become `Duration` values. | Map error cases to messages. Use literal actor deadlines and monotonic integer time for the drain deadline. |
| Literal braces in regex quantifiers and JavaScript object literals can become interpolation. A numeric regex quantifier may silently compile with the wrong meaning. | Double braces in regex and JavaScript literals. Test the resulting AWS signature and browser behavior. |
| String length is measured in bytes while `text::slice` indexes Unicode scalars. `url::decode_component` treats `+` as a space. | Count UTF-8 lead bytes for validation length and preserve literal plus signs before decoding S3 list keys. |
| There is no stdlib XML reader for S3 lists. | Bound the package parser by size and depth. It handles the ListObjectsV2 element structure and XML entities, and rejects declarations for external entities. |
| `std::html` uses string-based attributes and has no tab or modal interaction helper. | Keep escaping in `std::html`, use native dialog commands, and centralize keyboard tab handling in one browser script. |
