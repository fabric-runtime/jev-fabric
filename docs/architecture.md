# Architecture

One native Rust executable owns processes, observations, Jev and multi-provider
decisions. It is built as a single standalone binary (~1.5 MB) with
[Forge](https://forge.prismsdk.dev/) and `cargo-portable` across macOS
(arm64/x64/universal), static musl Linux (x64/arm64), and Windows (x64/arm64):
there is no daemon, no Node, Bun or Python to install, and no dependency on a
particular agent harness.

```text
 shell / agent tool call              Python / TypeScript / any language
          │                                           │
 jev-fabric -- <verb>                      jev-fabric -- serve (JSONL)
          │                                           │
          └─────────────────────┬─────────────────────┘
                                │
             processes, jobs, watches & decision stack
         (owned process groups / Job Objects, deadlines,
          bounded receipts, spools, events, pooled HTTPS)
```

## Two ways in

- **CLI verbs** (`exec`, `start`, `status`, `events`, `watch`, `follow`, `wait`,
  `stop`, `list`, `write`, `close-input`, `read`, `validate`, `jev`, `decide`,
  `resolve-decision`, `validate-decision`, `decision-providers`, `capabilities`)
  print JSON and exit; `follow` streams JSONL until its job finishes or its
  ceiling passes. Anything that can run a process can drive them. Each `jev`
  invocation is a fresh client: one call budget, one TLS handshake.
- **`serve`** is a session. One JSONL request per line, one response per line,
  over one process, answered concurrently and matched by id. It threads a single
  Jev client through every `jev` and `decide` request, so budgets are
  session-wide and the legacy Jev TLS connection stays warm. It owns **session
  children** (`spawn`), interactive processes that end with it and are driven by
  `write`, `closeInput` and `read`. Other process and job operations re-enter
  the executable as CLI children, so they share the CLI's exact receipts and a
  failing command cannot end the session. See the [protocol](serve-protocol.md),
  the shared [vocabulary](composition.md) and the thin clients in `clients/`.

## Workspace crates

Each concern splits cleanly into a `#![no_std]` + `alloc` pure policy crate
(`crates/jev-core`, zero external dependencies) and an IO driver crate
(`crates/jev-fabric`), verified directly in-process by a dev-only native Rust
formal-proof crate (`crates/jev-laws`) using
[gdp-wired](https://github.com/monotykamary/gdp-wired)'s Rust SDK (`gdp_rule!`,
`gdp_fun!`, `#[derive(GdpChoice)]`).

| Concern | Pure policy (`crates/jev-core`) | Driver (`crates/jev-fabric`) |
| --- | --- | --- |
| Arguments and timers | `cli`, `time` | `cli`, `main` |
| JSON, UTF-8, Jev wire | `codec` (strict JSON, wire, text) | |
| Jev client, HTTPS, credentials | `jev_core`, `jev_client`, `jev_http` | `jev` (`ureq` + `rustls` + `ring`) |
| Decisions | `decision/` (`config`, `profiles`, `wire`, `generated`, `local_core`, `http_core`, `targets_core`, `decision_core`, `cli_core`, `w`) | `decision/` (`decision`, `http`, `local`, `targets`, `math`, `cli`) |
| Processes and sessions | `proc_report` | `proc/{unix,win}`, `session`, `watchdog` |
| Durable jobs, `list`, `follow` | `jobs`, `streams` | `jobs` |
| Storage format & locks | `store` | `store/{unix,win}` |
| Reads by byte offset, rolling spools | `spool` | `spool` |
| Watches | `monitor` | `monitor` |
| JSONL sessions and session children | `serve` (`ServeCore`, `Hub`, `Feeder`) | `serve` |

Because `crates/jev-core` is `#![no_std]` with zero dependencies, the Rust
compiler enforces purity structurally: policy code cannot perform IO, read
clocks, touch the filesystem, or spawn threads.
`cargo run --release -p jev-laws` (also `bun run laws`) proves all 303 pure
policy laws natively in Rust with
[gdp-wired](https://github.com/monotykamary/gdp-wired) (`gdp-wired-solver` +
zero-solver-trust `gdp-wired-kernel`), refutes broken variants, and checks
every rule directly in-process against `crates/jev-core` and `crates/jev-fabric`;
see [laws](laws.md) for what is and isn't proven.

## Execution

- Every child gets its own POSIX process group (on Unix, via `fork`/`setpgid`/
  `execvp`) or Windows Job Object (`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`) and a
  deadline. Deadlines kill the entire process tree; a stop or signal sends
  SIGTERM then SIGKILL after 500 ms on Unix (or terminates the Job Object on
  Windows); failures clean up owned groups.
- Every verb that touches the storage root checks its format marker first, and
  refuses a root written by a newer format.
- `start` spawns a detached worker that re-enters the executable, holds an
  advisory lease on a private job directory, spools the first 1 MiB per stream
  and keeps the latest 64 events. Its lifetime may reach 24 hours. Controls
  address the private job id, never a PID, so any process sharing the storage
  root can `list`, `follow` and stop its jobs.
- `start --input pipe` gives the worker a stdin pipe and a feeder that drains a
  private input queue into it every tick; `write` appends to that queue under an
  advisory lock, from any process.
- `serve`'s `spawn` supervises the child inside the serve process (no worker
  process per child): the connection writes the same job files the worker
  writes, holds the child's lease, gives it a pipe as stdin and a rolling spool
  of the latest 1 MiB per stream. `read` opens its own reader on that spool; the
  header the supervisor publishes (bytes written, stream ended) makes loss and
  `eof` exact. On Unix, a lightweight watchdog cleans up children and publishes
  cancelled receipts via `__session-reaper` even if `serve` is killed with
  SIGKILL; on Windows, Job Objects guarantee tree termination on handle close.
- Inside `serve`, a reader thread frames stdin, one hub owns the session (Jev
  client, children, counts), each blocking request runs on a worker thread, and
  a feeder per session child owns its stdin so writes apply in order.
- `follow` polls retained events every 25 ms and prints each new one once, with
  a loss record for any eviction, then one `follow.end` with the receipt.
- `watch` polls retained events and emits bounded, deduplicated line batches
  with explicit loss records.
- Jev requests are validated before credentials are resolved. Budgets are
  reserved before dispatch, answers are validated completely, and nothing is
  retried.

## Boundaries

- Trusted code, not a security sandbox.
- No restart recovery, action replay, rollback or exactly-once claim. A crashed
  worker is reported failed, not resumed.
- Output, events and watches are bounded observations; loss is disclosed.
- Nothing calls Jev implicitly. A typed answer selects a branch the caller
  wrote, and an executed action still needs verification.

Design lineage: Pi Fabric's Jev and background-shell semantics informed this
independent implementation. There is no runtime dependency on Pi Fabric.
