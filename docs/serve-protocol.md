# The serve protocol

`jev-fabric -- serve` is a JSONL session over stdin and stdout for callers in any
language. One session holds one Jev client (its call and token budget, its
cached legacy credential and warm pooled HTTPS connection), one deadline, and
the session children it spawned. Additive `decide` shares the evaluation/token
budget and pooled keep-alive HTTPS transport (with per-request ephemeral
credentials and full TLS/SSRF isolation).
Every other operation reuses the CLI's contracts: the receipts, job records and
monitor records are the same JSON the CLI prints.

The protocol is the contract. [`clients/python/jev_fabric.py`](../clients/python/jev_fabric.py)
and [`clients/typescript/jev-fabric.ts`](../clients/typescript/jev-fabric.ts) are
thin convenience wrappers around it, and `test/conformance/serve.test.ts` and
`test/conformance/sessions.test.ts` check it against the executable. The shared
vocabulary (lifetimes, verbs, records) is in [Shell composition](composition.md).

## Session

```sh
jev-fabric -- serve [--timeout-ms N] [--decision-concurrency N] [max-evaluations [max-tokens]]
```

| Option | Default | Meaning |
| --- | --- | --- |
| `--timeout-ms N` | `JEV_FABRIC_TIMEOUT_MS`, else 1 hour | Deadline for the whole session, 1..86400000 ms (24 hours) |
| `--decision-concurrency N` | 1 | Opt-in concurrent `decide`/`jev` slots in this session, 1..32 (feature `decision-concurrency`). Omitted from `ready` at default 1; reported as `decisionConcurrency` when `> 1` |
| `max-evaluations` | 1 | Shared `jev` + `decide` evaluations for the whole session. `0` disables both |
| `max-tokens` | 100000 | Shared reported token budget; `0` prevents evaluation dispatch |

The budgets are explicit and session-wide. They are not renewed per request, and
failed dispatches still count. Invalid options, a malformed timer environment or
an invalid provider configuration exit (code 2 or 1) before the banner.

The first output line is the banner. Read it before sending requests:

```json
{"ready":{"protocol":2,"version":"0.5.1-native","timeoutMs":3600000,"maxEvaluations":1,"maxTokens":100000,
 "store":1,"platform":"darwin-arm64","features":["follow","list","label","start-24h","serve-24h",
 "serve-concurrent","sessions","cwd","durable-input","read","jev-request-credential","decisions"]}}
```

`protocol`, `store`, `platform` and `features` are what `jev-fabric -- capabilities`
prints. A client requires a protocol major and the features it uses; features are
only ever added within a major.

The session ends when stdin closes (exit 0). It also ends when its deadline has
passed (exit 124), when a partial line grows beyond 16 MiB (exit 2), or after
16,777,216 reads of stdin (exit 1). Ending waits for every request in flight to
answer and stops the session children (see [Session children](#session-children)).
Jobs started with `start` keep running after it ends.

## Requests and responses

Each request is one line of strict JSON (UTF-8, at most 16 MiB, no duplicate
keys), terminated by `\n`. `decide`/`validateDecision` use the new 16 MiB request
cap; ordinary operations still enforce a 1 MiB encoded/schema cap. The wider
framing ceiling does not widen legacy `Codec` or `jev`. A trailing `\r` is
ignored, blank lines are skipped, and an unterminated last line is answered at
end of input.

```json
{"id":1,"op":"exec","argv":["/bin/echo","hi"]}
```

`id` is optional: a string of at most 128 characters or a number, echoed verbatim.
`op` selects the operation. **Unknown fields are rejected**, so a misspelled option
never goes unnoticed.

Each request gets exactly one response line:

```json
{"id":1,"ok":true,"result":{...}}
{"id":2,"ok":false,"error":{"code":2,"message":"unknown request field: timeout"}}
```

A line that is not strict JSON is answered with `"id":null`. A failed request
never ends the session. Only the deadline, an oversized line or end of input do.

### Ordering

Protocol 2 answers requests concurrently. **Responses may arrive in any order;
match them by `id`.** Give every request that is in flight at the same time a
distinct `id`.

- Every response is written as one whole line; lines never interleave. Decision
  results have a 16 MiB encoded cap (including raw-data duplication/escaping);
  ordinary CLI-child captures remain capped at 1 MiB.
- A request that blocks (`wait`, `watch`, `events` or `read` with `waitMs`, `exec`,
  `jev`, `decide`, a slow `start` or `spawn`) never holds up another request.
- `write` and `closeInput` for an interactive durable job are queued by the
  session as they arrive, so they too apply in arrival order; the job's worker
  drains its queue as it is appended to (at most 100 ms later).
- `write` and `closeInput` for one session child are applied in the order they
  arrived: a write starts only after the previous write to that child has been
  accepted by its stdin. A `stop` of that child takes effect after every write and
  close that arrived before it has started, without waiting for a write the child
  is not reading (that write then fails).
- `jev` and `decide` share the session's one client and budget. By default
  (`--decision-concurrency 1`), they run one at a time, in arrival order. When
  opted in with `--decision-concurrency N` (`2..32`, feature
  `decision-concurrency`), up to `N` `decide` / `jev` evaluations execute
  concurrently: `max-evaluations` is reserved atomically before dispatch (no
  call-count overshoot), and new dispatches are gated on `budget.exhausted`,
  `tokens_used >= max_tokens`, or `unknown-usage`/transport errors (up to
  `N - 1` already-in-flight calls may still complete after token exhaustion or
  unknown usage). Other requests never wait for them.
- `validate`, `validateDecision`, `decisionProviders` and `capabilities` are
  offline operations answered at once, in arrival order.
- There is no other ordering between requests. A client that sends one request
  and waits for its response before the next sees exactly the protocol 1 behaviour.

A session child accepts at most 64 queued writes, closes and stops; more are
refused (code 1) until earlier ones complete. Output is backpressured: if the
client stops reading stdout, serve stops answering once the pipe is full.

Error codes follow the CLI:

| Code | Meaning |
| --- | --- |
| 2 | Malformed request: unknown op or field, missing field, out-of-range value |
| 22 | Rejected value: invalid JSON limits, invalid Jev request, unsafe job access, unknown session child, storage home of a newer format |
| 124 | The session deadline has passed |
| 1 | Anything else, for example `Jev budget exhausted` or a write to a finished child |
| other | The exit code of a failing CLI step |

## Operations

| `op` | Fields | Result |
| --- | --- | --- |
| `exec` | `argv`, `stdin?`, `timeoutMs?`, `cwd?` | Process receipt, as `exec` |
| `start` | `argv`, `timeoutMs?`, `label?`, `cwd?`, `input?` | `{"id": job}`, as `start` |
| `spawn` | `argv`, `stdin?`, `timeoutMs?`, `label?`, `cwd?`, `spoolBytes?` | The session child's running state |
| `write` | `job`, `text` | Write record |
| `closeInput` | `job` | Write record |
| `read` | `job`, `stream`, `offset?`, `max?`, `waitMs?`, `encoding?` | Read record |
| `status` | `job` | Running state or final receipt |
| `events` | `job`, `after?`, `waitMs?` | Array of retained events with a sequence above `after` |
| `wait` | `job`, `timeoutMs?` | Final receipt, or the running state once `timeoutMs` passes |
| `stop` | `job` | Receipt or running state after a cooperative stop |
| `watch` | `job`, `literal`, `timeoutMs?` | Array of `monitor.batch`, `monitor.loss` and `monitor.end` records |
| `list` | `scope?` | `{"jobs": [...], "truncated": bool}` |
| `capabilities` | none | As `jev-fabric -- capabilities` |
| `validate` | `request` | The validated Jev request, offline |
| `jev` | `request`, `timeoutMs?`, `provider?`, `credential?` | The validated legacy Jev answer: `model`, `answers`, `usage` |
| `validateDecision` | `request` | Structurally validated additive decision request, offline |
| `decide` | `request`, `timeoutMs?`, `credential?`, `speculative?` | Lossless decision result; inspect `status` and `budget` |
| `cancel` | `targetId` | `{"cancelled": bool, "targetId": ...}` — aborts an in-flight `decide`/`jev` request without poisoning the session |
| `decisionProviders` | none | Registered preset definitions, offline; not live model discovery |
| `resolveDecision` | `request` | Resolved target and adapter preflight, offline; requires `decision-targets` |

- `argv` is a literal array of 1..57 strings (the 64-entry process limit less the
  CLI prefix). Each entry is at most 4096 UTF-8 bytes. `argv[0]` must be non-empty.
  No shell is involved unless you name one.
- `stdin` is buffered input for `exec`, at most 128 KiB, closed after writing. For
  `spawn` it is `"pipe"` (the default: stdin stays open for `write`) or `"null"`.
- `input` is `"null"` (the default) or `"pipe"`, as `start --input pipe`: the
  job's stdin stays open for `write`, fed through its private queue.
- `cwd` is an absolute directory, at most 4096 bytes, in which the command starts.
  It must exist (code 2 otherwise). It never moves the storage home, which stays
  `JEV_FABRIC_HOME` or `.jev-fabric-native` in serve's own directory.
- `timeoutMs` is an integer. `watch` accepts 1..300000, `start` and `spawn`
  1..86400000 (24 hours, the child's own lifetime), the others 1..3600000.
  Defaults: `exec` runs until the session deadline; `start` uses the work
  default (1 hour) for the job's own lifetime; `spawn` lives until the session
  ends; `wait` and `watch` use `JEV_FABRIC_WAIT_MS` (30 s) and
  `JEV_FABRIC_WATCH_MS` (5 s); `jev` and `decide` use the client's `JEV_FABRIC_JEV_TIMEOUT_MS`
  (30 s).
- `label` is 1..120 printable Unicode characters on one line, as `start --label`.
  It is reported as `"label"` by `status`, `wait`, `stop` and `list`.
- `job` is an id returned by `start`, or an `s-` id returned by `spawn` on this
  connection. It must not be empty or start with `-`. Every job operation accepts
  both. `write` and `closeInput` need a session child or a job started with
  `"input":"pipe"`. Another connection's `s-` id is refused (code 22).
- `after` is an event sequence number, default 0.
- `waitMs` makes `events` or `read` a long poll, 1..300000 ms: the response comes
  as soon as there is something to return (an event above `after` or a terminal
  receipt; bytes past `offset` or the end of the stream), and otherwise once
  `waitMs` passes, empty. Without it, both answer at once. The CLI's streaming
  `follow` has no serve op, since a request gets exactly one response; loop
  `events` with `after` set to the last sequence seen and `waitMs` instead. A
  skipped sequence means the ring evicted events.
- `text` is at most 1048576 Unicode characters, written to the child's stdin as UTF-8.
- `stream` is `"stdout"` or `"stderr"`; `offset` is a byte offset (default 0);
  `max` is 1..4194304 bytes (default 65536); `encoding` is `"text"` (default) or
  `"base64"`. `spawn` accepts optional `spoolBytes` (1048576..16777216, default 1048576).
- `scope` is `"store"` (the default: the storage root's jobs, as the CLI's `list`)
  or `"session"` (this connection's session children, each with
  `"lifetime":"session"`). The store listing never includes session children.
- `request` for `jev`/`validate` is validated as `jev-fabric -- validate`. For
  `decide`/`validateDecision`, use the [additive decision schema](decisions.md#request).
- `provider` (`"typesafe"`, `"openrouter"`, `"vercel"` or `"subq"`) and `credential` (a
  non-empty string) apply to one `jev` request only; see [Jev](#jev).

A nonzero exit is a receipt with `"state":"failed"`, not an error. Errors mean the
operation itself could not run, for example a missing executable or an unknown job.

## Session children

`spawn` starts a child whose lifetime is `"session"`: it belongs to this
connection and ends with it. Its id is `s-` followed by 32 hex digits. It uses
the same receipt and event shapes as a job, with `"lifetime":"session"`:

```json
→ {"id":1,"op":"spawn","argv":["/bin/cat"],"label":"echo"}
← {"id":1,"ok":true,"result":{"schemaVersion":1,"id":"s-9c…","label":"echo","lifetime":"session","state":"running","spoolLimitBytes":1048576}}
→ {"id":2,"op":"read","job":"s-9c…","stream":"stdout","waitMs":5000}
→ {"id":3,"op":"write","job":"s-9c…","text":"hello\n"}
← {"id":3,"ok":true,"result":{"id":"s-9c…","written":6,"closed":false}}
← {"id":2,"ok":true,"result":{"id":"s-9c…","stream":"stdout","offset":0,"bytes":6,"omittedBytes":0,"text":"hello\n","next":6,"eof":false,"state":"running"}}
```

- Its stdin is a pipe held by the connection: a write reaches the child at once.
  `written` counts UTF-8 bytes. `closeInput` sends end of input and is
  idempotent; a write after it, or to a child that has exited, is an error.
- Each stream keeps a **rolling window** of the latest 1 MiB. Offsets count every
  byte the child wrote and never reset. A read below the window returns the
  oldest retained bytes and discloses the gap in `omittedBytes`. `text` is
  decoded UTF-8 (malformed bytes become U+FFFD), and a partial character at the
  end is held for the next read; with `"encoding":"base64"`, `data` holds the
  exact bytes instead. `eof` is true once the child has finished and nothing
  past `next` remains. A read never moves anything: any number of readers can
  read the same bytes.
- `status`, `wait`, `events` and `watch` work as for jobs; `stop` stops the
  child's process group (`SIGTERM`, then `SIGKILL` after 500 ms) and answers its
  receipt.
- A connection may have 16 running session children. Each is supervised inside
  the serve process, which holds its lease and writes its job files as a job's
  worker does, so the CLI and other processes see it as they see a job (by its
  directory); a child's receipt stays readable until the connection ends. Each
  child leads a session and process group of its own.
- When the connection ends (end of input, its deadline, an oversized line, the
  read limit), serve closes the children's stdin and stops their process groups,
  then forces any that remain after 3 seconds, and finally removes their
  directories. `SIGTERM` or `SIGINT` to serve stops every child as `stop` does
  (each receipt says `cancelled`, exit 143); the session goes on, but no later
  child starts. If serve itself is killed, a small watchdog it started with its
  first child (`/bin/sh`) sees it go at once, stops each child's process group
  (`SIGTERM`, then `SIGKILL` after 500 ms) and publishes each one's cancelled
  receipt; the directories stay.

`timeoutMs` bounds a session child's own lifetime, and the connection bounds it
too: a child never outlives the session deadline less the two-second receipt grace.

## Deadlines

The session deadline is checked before each request. Once less than two seconds
remain, requests are refused with code 124 and the session ends. The two seconds
are a receipt grace: `exec`, `wait`, `watch`, and `events` and `read` with
`waitMs` get the requested (or default) time, cut to the remaining session time
less that grace, so their child always has time to report. `status`, `events`,
`stop`, `list` and `start`'s readiness handshake each get at most 15 seconds. A
job's own lifetime is not bounded by the session.

A request that is running is never interrupted by later input. Timers are
ceilings, not delays: completion returns immediately.

## How requests run

The session's reader frames stdin into lines and hands them to one coordinating
hub, which owns the Jev client and the session children. It answers
`validate`, `validateDecision`, `decisionProviders` and `capabilities` itself
and starts a task for every other
request; each task prints its own response. Each response line is written
whole, in one write, so lines never interleave.

`jev` runs inside the session process on the session's client and shared budget.
Its credential is resolved on the first call and cached in that client, and
HTTPS keeps pooled keep-alive TLS connections (`rustls` + `ring`) between calls.
`decide` shares the same evaluation/token budget and pooled keep-alive HTTPS
transport (sized to `--decision-concurrency`), while resolving its own
ephemeral per-request credential and preserving no-redirect, no-proxy, and
strict TLS/loopback rules. By default (`--decision-concurrency 1`), `jev` and
`decide` serialize 1-by-1; with `--decision-concurrency N` (`2..32`), up to `N`
calls run in parallel with atomic pre-dispatch `max-evaluations` reservation.

`read`, `write`, `closeInput`, `list` with `"scope":"session"` and `spawn` run in
process (for durable jobs as for session children): `read` opens its own reader on the child's rolling spool, so it never
shares a handle with the writer. Every other process and job operation runs the
same executable as a child (`jev-fabric -- exec …`, `-- start …`, …) under a
deadline, and relays its JSON output. So a command that cannot launch costs one
error response, never the session. It also means those operations pay one extra
process start (tens of milliseconds). Children inherit the session's
environment, including `JEV_FABRIC_HOME`, so job ids work across sessions and
the CLI. One serve process runs at most 32 supervised children at once, session
children included; a request beyond that fails with an error response (a
`spawn`, "session child did not start").

## Jev

`provider` and `credential` let a host keep its own login state authoritative.
They apply to that request only: the credential is used for that evaluation and
then dropped, never cached in the session's client, echoed in a response,
written to a log, or passed to a child. `provider` alone uses that provider's
key variable (or `JEV_CREDENTIAL_COMMAND`); `credential` alone uses the
session's provider. The request is validated before the credential is used, the
call and token budget stay session-wide, and a malformed credential is refused
with the same fixed message as any other (`Invalid private credential`).

## Decision targets

Feature `decision-targets` adds `resolveDecision`, request `profile` selection,
and the portable profile document described in [decision targets](decision-targets.md).
`resolveDecision` uses the same routing and adapter checks as dispatch but never
retrieves credentials or spends the evaluation/token budget. Its result contains
`target`, `credential: {env, resolved:false}`, `imageSupport`, `generated`, and
optional `profile`, not the input state, images or request body.

Profiles come from explicit `DECISION_PROFILES` JSON or
`DECISION_PROFILES_FILE`; no repository file is auto-discovered. Named client
views bind a resolved target on first successful use, then reuse the same
connection and remaining budget. Invalid defaults/profiles fail closed.

## Additive decisions

Feature `decisions` adds `decide`, `validateDecision` and `decisionProviders`;
legacy `jev` remains strict about distributions and requires both usage
counters. Decision routing (`provider`, `api`, `model`, `endpoint`, opt-ins and
provider options) goes **inside `request`**. `credential`, if supplied, is a
nonempty private per-request string alongside it, never cached.

```json
{"id":1,"op":"decisionProviders"}
{"id":2,"op":"validateDecision","request":{"provider":"typesafe","state":"Tests passed","questions":{"ready":{"type":"boolean","instructions":"Ready to proceed?"}}}}
{"id":3,"op":"decide","timeoutMs":30000,"request":{"provider":"typesafe","state":"Tests passed","questions":{"ready":{"type":"boolean","instructions":"Ready to proceed?"}}}}
```

The last line is an explicit model call. `validateDecision` checks the request
schema only, not provider availability, credentials or every adapter constraint.
Discovery returns registered definitions, not an account-specific model list.

Two success layers matter: preflight/credential/HTTP failures produce `ok:false`
(client methods throw), but malformed successful provider responses produce
`ok:true` with `result.status:"error"`, error details, raw provider text and
usage. Local multi-request readouts also retain post-dispatch failures in error
results. Inspect `result.status` before using answers. `rawJson` preserves
provider numeric spelling even when a client's JSON parser rounds `raw`.
Per-question refusals retain successful siblings; absent distributions and
confidence are never fabricated.

Accounting happens before answer validation. Missing/invalid usage and uncertain
dispatch conservatively exhaust the remaining **shared** budget. A reported
token overshoot returns the original result marked
`budget:{exhausted:true,reason:'reported-token-limit'}`, then blocks later
`jev` and `decide` calls. Zero limits, invalid preflight and credential failures
do not dispatch. No automatic HTTP retries occur; explicit gateway fallback
options can bill multiple stages.

Methods: TypeScript `Fabric.decide`, `validateDecision`, `decisionProviders`;
Python `Fabric.decide`, `validate_decision`, `decision_providers`. See
[Lossless decisions](decisions.md) for requests, provider options, image limits,
transport prerequisites and exact-number readers.

## Boundaries

- Trusted native execution, not a sandbox. `serve` runs commands with the
  caller's privileges, like the CLI.
- Nothing calls a model implicitly: only explicit `jev` or `decide` requests do.
- Output is bounded exactly as in the CLI (32 KiB receipt tails, 64 retained
  events, `watch` limits, 1 MiB rolling windows for session children). Each CLI
  step's stdout is also capped at 1 MiB.
- stdin may be a pipe, a socket (as Node, Bun and libuv children get), a
  terminal or a file: `serve` reads a duplicate of its inherited descriptor.
