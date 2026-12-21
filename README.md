<img src="https://raw.githubusercontent.com/fabric-runtime/jev-fabric/main/static/banner-ink.svg" alt="jev-fabric" width="100%" />

# jev-fabric 🧵

Run and monitor processes, keep bounded logs, and ask a model for a typed
decision **only when you tell it to**. Process commands work without a model or
API key.

**Why the name?** `jev-fabric` takes its name from
[Jev](https://typesafe.ai/blog/introducing-system-one-models-and-jev), but the
CLI has outgrown the name. Use [`decide`](#choosing-a-decision-provider) with
OpenAI, Gemini, Typesafe Jev, SubQ Snap, local llama.cpp servers and
[other providers](docs/decisions.md#registered-presets-and-routing).
The original `jev` command still works for existing scripts.

Written in Rust (`#![no_std]` pure policy core in `crates/jev-core`, native
driver in `crates/jev-fabric`) and built into a ~1.5 MB standalone executable
with [Forge](https://forge.prismsdk.dev/) and `cargo-portable`, with every law
of its pure core proven by [gdp-wired](https://github.com/monotykamary/gdp-wired)
and held step-for-step against the compiled Rust code. No Node, Bun, Python or
daemon at runtime. Independent of Pi, Codex, Claude or any other harness.

```text
● agent: starts a dev server, a test run, a game bridge
│
● jev-fabric owns each one: process group, deadline, bounded logs
│
● agent watches for "ready", reads a bounded receipt, not 40 MB of logs
│
● need a judgment? call decide with your provider and a typed question
│
✓ typed answer → a branch you already wrote          no hidden inference
```

<img src="https://raw.githubusercontent.com/fabric-runtime/jev-fabric/main/static/demo.svg" alt="jev-fabric racing Wikipedia and playing Doom with typed Jev choices" width="100%" />

## Give it to your agent

Paste this into Codex, Claude Code or any coding agent:

```text
Install jev-fabric with `curl -fsSL https://raw.githubusercontent.com/fabric-runtime/jev-fabric/main/install.sh | sh`, add its skill with `npx skills add fabric-runtime/jev-fabric`, then verify with `jev-fabric -- exec /bin/echo ready`. Only make model calls when I explicitly ask.
```

That's it. The agent installs a checksum-verified release, learns the workflow
from the skill, and proves the binary runs.

## Install it yourself

```sh
curl -fsSL https://raw.githubusercontent.com/fabric-runtime/jev-fabric/main/install.sh | sh
npx skills add fabric-runtime/jev-fabric        # or: bunx skills add fabric-runtime/jev-fabric
```

Releases ship macOS (arm64, x64 and universal), static musl Linux (x64, arm64)
and Windows (x64, arm64) binaries. The installer picks the one for your machine,
verifies `SHA256SUMS`, installs to `~/.local/bin/jev-fabric`, and puts the
clients, examples and skill under `~/.local/share/jev-fabric/current`. Set
`JEV_FABRIC_VERSION=v0.1.0` to pin a release or `JEV_FABRIC_PREFIX` to change
the prefix.

The CLI, `serve`, the store and its formats stay compatible (protocol 2, store
format 1). Compared to the earlier Bun-compiled TypeScript build (~90 MB), the
native Rust executable is ~1.5 MB, starts in a few milliseconds, runs on any
Linux distribution (static musl, no glibc version floor), and adds native
Windows support. The embedded `run` verb has been removed — drive multi-step
loops over `serve` with `clients/typescript/jev-fabric.ts` or
`clients/python/jev_fabric.py`.

Update any time with `jev-fabric -- update`. It prints and runs the same
`curl … | sh`, and the variables above still apply.

From npm, with no install script or download at install time:

```sh
npx jev-fabric -- --version                    # or: npm install -g jev-fabric
```

npm installs only the matching `jev-fabric-darwin`, `jev-fabric-linux-x64`,
`jev-fabric-linux-arm64`, `@monotykamary/jev-fabric-win32-x64` or
`@monotykamary/jev-fabric-win32-arm64` package. Hosts that embed jev-fabric call `require("jev-fabric").binaryPath()`
(or import `jev-fabric/locate`) and spawn the executable directly; the `serve`
clients ship in the package too (`jev-fabric/client` exports the TypeScript
`serve` client). Pi Fabric prefers your own compatible install and falls back to
this package.

<details>
<summary>Build from source</summary>

Requires Rust (stable toolchain).

```sh
cargo build --release -p jev-fabric     # → target/release/jev-fabric
# Or with Forge:
node scripts/build-rust.mjs             # → build/rust/jev-fabric
build/rust/jev-fabric -- --help
# All 6 targets with Forge + cargo-portable, each artifact audited:
node scripts/build-rust.mjs --all-targets --audit
```

On macOS and Linux x86-64 the script requires [Prism Forge](https://forge.prismsdk.dev/)
and stops with install instructions when it is missing. Set
`JEV_FABRIC_RUST_BUILDER=cargo` to build with Cargo instead. With `CI=true`,
Forge is optional.

</details>

## A handful of verbs. Every process.

```sh
jev-fabric -- exec /bin/echo hello                        # literal argv, bounded receipt
printf 'hi\n' | jev-fabric -- exec --stdin /bin/cat         # forward stdin

id=$(jev-fabric -- start --label dev /bin/sh -c 'npm run dev' | jq -r .id)   # survives its launcher
jev-fabric -- watch "$id" ready                            # live, filtered, bounded lines
jev-fabric -- follow "$id"                                 # live JSONL events until it ends
jev-fabric -- events "$id"                                 # bounded JSONL replay
jev-fabric -- wait "$id"                                   # waiting never cancels
jev-fabric -- stop "$id"                                   # idempotent, never signals a stale PID
jev-fabric -- list                                         # every job in this storage root
jev-fabric -- read "$id" stdout 0                          # raw bytes by offset
jev-fabric -- exec --cwd /srv/app /bin/ls                  # start in another directory
jev-fabric -- capabilities                                 # protocol, store format, features
```

A single leading `--` is optional: jev-fabric drops it, so `jev-fabric -- exec ...`
and `jev-fabric exec ...` are the same call. Every other word reaches the child
literally: `+RTS` and `-RTS` are no longer runtime options, and only a leading
`--RTS` (how jev-fabric re-enters itself) is dropped. Shell syntax only happens
when you invoke a shell. Every child gets its own process group and a
deadline; receipts keep 32 KiB tails, spools keep the first 1 MiB per stream,
jobs keep their latest 64 events, and any loss is disclosed, never silent.

**Timers are optional ceilings, not delays.** Work defaults to one hour, model calls to
30 s, `wait` and `follow` to 30 s and `watch` to 5 s. Override per call with
`--timeout-ms N` before the command, or once with `JEV_FABRIC_TIMEOUT_MS`,
`JEV_FABRIC_JEV_TIMEOUT_MS`, `JEV_FABRIC_WAIT_MS` and `JEV_FABRIC_WATCH_MS`.
A `start` job alone may be given up to 24 hours (`--timeout-ms 86400000`), for
dev servers and other long-lived work; its default stays the work default.

**Interactive jobs.** `start --input pipe` keeps a job's stdin open: `write` and
`close-input` feed it from any process, through a bounded private queue its
worker drains every 25 ms, and `read` returns its output by byte offset.

```sh
id=$(jev-fabric -- start --input pipe -- python3 -u -i | jq -r .id)
printf 'print(6 * 7)\n' | jev-fabric -- write "$id" --stdin
jev-fabric -- read --wait-ms 5000 "$id" stdout      # {"text":"42\n","next":3,...}
```

**Jobs are durable, not tied to one harness.** Any process that shares a storage
root (`JEV_FABRIC_HOME`, or `.jev-fabric-native/` in the working directory) can
`list` its jobs, `follow` one as it runs, or pick it up again after a restart.
`follow` prints each retained event as the worker publishes it, discloses
evicted events with a `follow.loss` record, and ends with one `follow.end`
carrying the final receipt. A default root is created with a `.gitignore`.
Every root records its format (`.jev-fabric-store.json`), so different
jev-fabric versions share it safely: a root written by a newer format is
refused, never rewritten.

## Choosing a decision provider

Start with `decide` for new scripts. Pick a provider with `--provider`, put it
in the request, or save a [named profile](docs/decision-targets.md).

| Decision source | Provider presets |
| --- | --- |
| Native decision APIs | `openai`, `gemini`, `typesafe`, `subq` |
| Hosted routes | `openrouter`, `vercel`, `vercel-evaluate`, `vercel-decisions`, `cloudflare-workers-ai`, `opencode` |
| Local System One or token log probabilities | `llama-system-one`, `llama.cpp` |
| Generated estimates (opt in with `allowGenerated`) | `anthropic`, `google` |

Try the same question with two providers **offline**. `resolve-decision` shows
the model, endpoint and credential variable without sending the request.

```sh
jev-fabric -- decision-providers
cat > request.json <<'JSON'
{
  "state": {"tests": "passed"},
  "questions": {
    "healthy": {"type": "boolean", "instructions": "Did the tests pass?"}
  }
}
JSON
jev-fabric -- resolve-decision --provider gemini request.json
jev-fabric -- resolve-decision --provider openai request.json
```

When you're ready to make a **billable call**, set the
[provider's API key](docs/decisions.md#registered-presets-and-routing) and
run, for example, `jev-fabric -- decide --provider gemini request.json 10000`.

Check `status` before using the answer. A `boolean` question returns a
probability, so your code chooses the threshold. Results preserve the original
provider JSON, refusals and how each answer was obtained. See
[Lossless decisions](docs/decisions.md) for image support, custom endpoints,
exact numbers and client examples. In a session, `decide` and `jev` share one
call and token budget.

## Legacy `jev` command

Use `jev` for scripts that expect the original `choice`, `noul` and `score`
answer format. This example calls Typesafe Jev.

```sh
export JEV_PROVIDER=typesafe
export JEV_CREDENTIAL_COMMAND='["pass","show","typesafe"]'   # or TYPESAFE_API_KEY
jev-fabric -- validate examples/native/request.json          # offline
jev-fabric -- jev examples/native/request.json 10000         # one billed call
```

```json
{"model":"jev-1.13.0","answers":{
  "healthy":{"type":"noul","noul":0.95},
  "next":{"type":"choice","choice":"verify","confidence":1.0,"probabilities":{"verify":1.0,"repair":0.0}},
  "confidence":{"type":"score","score":1.0,"confidence":1.0,"probabilities":{"0":0.0,"1":1.0},"legend":{"0":"Low","1":"High"}}},
  "usage":{"input_tokens":380,"output_tokens":61}}
```

- **Nothing calls Jev implicitly.** No output, match or exit code triggers a model call.
- **Strict both ways.** Requests and answers pass strict JSON/UTF-8 and complete
  choice/noul/score validation: a `choice` is always one of your keys,
  probabilities sum to one, unknown fields are stripped.
- **Private credentials.** Keys come from the provider variable or a literal argv
  resolver, and never enter argv, logs or receipts.
- **Budgets and no retries.** Clients bound calls and reported tokens. Failed
  dispatches still count, and nothing is retried automatically.
- **Warm connections.** HTTPS runs in-process via `ureq` + `rustls` (`ring`)
  with pooled TLS connections: verified certificates, no redirects, no proxies,
  1 MiB bound. `JEV_FABRIC_HTTP=exec` forces a fresh `curl` process per request.

[SubQ Snap](https://docs.subq.ai/) is a System One model with the same contract:
`JEV_PROVIDER=subq` and `SUBQ_API_KEY` send the same request to
`subq-snap-preview`. Through `decide` (`"provider": "subq"`) it also takes images.

## Sessions from Python or TypeScript

`jev-fabric -- serve` keeps one process open and speaks JSONL on stdin/stdout:
one request per line, one response per line, matched by `id`. Requests run
concurrently, so a long poll never holds up the next request. The session holds
one Jev client, so its call and token budget covers the whole session, its
credential resolves once, and its TLS connection stays warm. Each job request
runs the CLI as a child, so a failing command costs one error response, never
the session.

It also owns **session children**: interactive processes that live as long as
the connection, with stdin you `write` to and output you `read` by byte offset.
A write-then-read round trip through a `cat` child takes about 3 ms.

```text
→ {"id":1,"op":"spawn","argv":["python3","-u","-i"]}
← {"id":1,"ok":true,"result":{"id":"s-9c…","lifetime":"session","state":"running",…}}
→ {"id":2,"op":"read","job":"s-9c…","stream":"stdout","waitMs":5000}
→ {"id":3,"op":"write","job":"s-9c…","text":"print(6 * 7)\n"}
← {"id":3,"ok":true,"result":{"id":"s-9c…","written":13,"closed":false}}
← {"id":2,"ok":true,"result":{"id":"s-9c…","stream":"stdout","offset":0,"bytes":3,"omittedBytes":0,"text":"42\n","next":3,"eof":false,"state":"running"}}
```

Each stream keeps a rolling window of the latest 1 MiB; offsets never reset and
a read below the window discloses the gap as `omittedBytes`. Closing the
connection stops its children. The shared vocabulary for lifetimes, verbs and
records is in [Shell composition](docs/composition.md).

```python
from jev_fabric import Fabric                     # clients/python, stdlib only

with Fabric(max_evaluations=20) as fabric:        # explicit session budget
    job = fabric.start(["/bin/sh", "-c", "npm run dev"])
    fabric.watch(job, "ready", timeout_ms=30000)
    answer = fabric.jev(request)                  # typed, validated, warm connection

    repl = fabric.spawn(["python3", "-u", "-i"])["id"]   # ends with the session
    fabric.write(repl, "print(6 * 7)\n")
    print(fabric.read(repl, "stdout", wait_ms=5000)["text"])
```

```ts
import { Fabric } from './jev-fabric.ts';         // clients/typescript, node: built-ins only

const fabric = await Fabric.open({ maxEvaluations: 20 });
const receipt = await fabric.exec(['make', 'test'], { timeoutMs: 600000 });
await fabric.close();
```

Both clients are single files with no dependencies, installed at
`~/.local/share/jev-fabric/current/clients/`. They only frame JSON; budgets,
deadlines, credentials and validation stay in the binary. Any other language can
speak the [protocol](docs/serve-protocol.md) directly. See
[`examples/clients/`](examples/clients/) for runnable versions.

## Multi-step loops via `serve`

When a loop needs more than one request at a time (persistent interactive child
sessions, concurrent calls, shared budgets), drive `jev-fabric -- serve` from
TypeScript (`clients/typescript/jev-fabric.ts`) or Python
(`clients/python/jev_fabric.py`): one Jev client, one warm TLS connection, and
in-process `spawn` children with millisecond round trips.

```ts
import { Fabric } from 'jev-fabric/client';

const fabric = await Fabric.open({ maxEvaluations: 1, maxTokens: 10000 });
try {
  const answer = await fabric.jev({
    state: 'lint and tests are about to run',
    questions: { go: { type: 'noul', instructions: 'Is it safe to run them now?' } },
  });
  console.log(answer);
  const [a, b] = await Promise.all([
    fabric.exec(['make', 'lint']),
    fabric.exec(['make', 'test']),
  ]);
  console.log(a, b);
} finally {
  await fabric.close();
}
```

## Boundaries

- **Trusted native execution, not a sandbox.** Commands run with your privileges.
- **`exited` is not success.** A zero exit is an observation; verify the work.
- **Bounded observations, not a lossless protocol.** No reboot resume,
  exactly-once execution or rollback.
- **Proven policy core.** Pure policy modules import nothing that does IO, and
  `bun run laws` proves their rules with gdp-wired, refuses a broken variant of
  each and holds each rule to the code that ships. This is
  [scoped proof coverage](docs/laws.md), not whole-program verification.

## Develop

```sh
bun install --frozen-lockfile
bun run typecheck                # tests, scripts, examples, and the TypeScript client
bun run test:unit                # cargo test -p jev-core -p jev-fabric
bun run laws                     # cargo run --release -p jev-laws (303 native Rust gdp-wired laws)
bun run test:conformance         # builds Rust binary, then runs the full black-box suite
bun run test                     # all of the above + docs/laws.md freshness check
```

More: [architecture](docs/architecture.md), [shell composition](docs/composition.md),
[serve protocol](docs/serve-protocol.md), [laws](docs/laws.md),
[testing](docs/testing.md), [Bend to TypeScript](docs/bend-to-typescript.md).

## License

MIT
