Native process orchestration with typed, explicit Jev decisions.

## Changes in 0.14.0

- **100% Native ISO C23 + FTLC rewrite**: Replaced the Rust workspace with pure ISO C23 (`c/core/`, `c/driver/`, `c/laws/`), built with [FTLC](https://rysana.com/ftlc) on Linux/macOS arm64 (~0.5 s cold builds, ~1.3 MB standalone binary) and portable Clang on macOS x64/universal and Windows x64/arm64.
- **Embedded pooled HTTP/1.1 + TLS 1.2/1.3**: Vendored pure-C mbedTLS 3.6.2 + embedded Mozilla root CAs with warm keep-alive connection pooling, `CURL_CA_BUNDLE` support, strict timeouts, and bounded streaming reads.
- **All 328 native C23 `gdp-wired 0.78.0` formal laws**: Ported all 9 formal law suites (193 laws, 76 broken variants refused, 59 differential checks) to `gdp-wired`'s pure-C23 zero-solver-trust kernel (`c/laws/`), plus whole-program `ftlc -O0 --facts` purity auditing across all 521 core functions (0 forbidden syscalls) and full Clang ASan+UBSan CI verification.
- **Full compatibility preserved**: Protocol 2, store format 1, every CLI verb, `serve` JSONL protocol, and bidirectional on-disk store compatibility with 0.13.x remain unchanged.

## Changes in 0.13.2

- Recheck all native process and decision laws with [gdp-wired v0.78.0](https://github.com/monotykamary/gdp-wired/tree/v0.78.0).

## Changes in 0.13.1

- Recheck all native process and decision laws with [gdp-wired v0.77.1](https://github.com/monotykamary/gdp-wired/tree/v0.77.1).

## Changes in 0.13.0

- **In-flight decision cancellation (`op: "cancel"`, feature `decision-cancel`)**: `jev-fabric -- serve` now accepts `{"op":"cancel","targetId":<id>}` to cancel an in-flight `decide` or `jev` request without poisoning the rest of the session’s warm connection pool or remaining budget.
- **Speculative / non-poisoning decision mode (`speculative: true`)**: Opt-in `speculative: true` on `decide` still strictly consumes evaluations from `max-evaluations` and charges any known token usage against `max-tokens`, while allowing transient transport failures or cancellations to leave the warm session alive for subsequent interactive/voice turns.
- **Raised session child I/O caps (feature `wide-io`)**: Raised `write` limit to 1 MiB (`1_048_576` chars), `read` `max` limit to 4 MiB (`4_194_304` bytes; default stays `65_536`), and added opt-in `spoolBytes` (`1_048_576..=16_777_216`, default `1_048_576`) on `spawn` for large JSON/image bridges.
- **Native `gdp-wired` formal proofs**: Added kernel-checked `SpeculativeCancelBudget` laws held in-process against `jev_core::ConcurrentBudget`.

## Changes in 0.12.2

- Recheck all 321 native process and decision laws with [gdp-wired v0.77.0](https://github.com/monotykamary/gdp-wired/tree/v0.77.0) (with `reflex-v2-champion` and `DagCert` v1.2 solver/kernel upgrades; ~3% faster full law suite on Linux x86_64: 7.83 s vs 8.08 s median).

## Changes in 0.12.1

- Recheck all 321 native process and decision laws with [gdp-wired v0.76.0](https://github.com/monotykamary/gdp-wired/tree/v0.76.0).

## Changes in 0.12.0

- **Opt-in concurrent decision execution (`--decision-concurrency N`)**: `jev-fabric -- serve` now accepts `--decision-concurrency N` (`1..32`, default `1`, feature `decision-concurrency`, TypeScript `decisionConcurrency`, Python `decision_concurrency`). Default `N = 1` remains 100% backwards-compatible and strictly serialized.
- **Strict call-count enforcement & exhaustion gating**: When `N > 1`, up to `N` `decide` / `jev` calls execute concurrently with atomic pre-dispatch `max-evaluations` reservation (no call-count overshoot) and gating of new dispatches on `budget.exhausted`, `tokens_used >= max_tokens`, or `unknown-usage` / transport errors (up to `N - 1` already-in-flight calls may complete after token exhaustion or unknown usage).
- **Pooled keep-alive HTTPS reuse for `decide`**: Reuses `ureq` + `rustls` + `ring` keep-alive connection pools sized to `--decision-concurrency` across `decide` and `jev` calls (including with `CURL_CA_BUNDLE`), preserving TLS verification, no-redirect/no-proxy SSRF boundaries, per-request credential isolation, atomic JSONL framing, 16 MiB caps, and lossless exact-decimal `rawJson`.
- **Native `gdp-wired` formal proofs (321 rows)**: Added kernel-checked `DecisionConcurrencyBounds` and `ConcurrentDecisionSession` laws held in-process against `jev-core` (`ConcurrentBudget`) alongside unit, conformance, TypeScript, and Python client tests.

## Changes in 0.11.6

- Build with Rust 1.101.0 and Cargo. Cross-build and audit all six targets with cargo-portable 0.11.0. Source builds no longer require Prism Forge.
- Report the compiler version used for the executable and check all 303 laws with gdp-wired 0.75.1.

## Changes in 0.11.5

- Recheck the native process and decision laws with [gdp-wired v0.75.0](https://github.com/monotykamary/gdp-wired/tree/v0.75.0).

## Changes in 0.11.4

- Update the native Rust proof suite to [gdp-wired v0.74.0](https://github.com/monotykamary/gdp-wired/tree/v0.74.0).

## Changes in 0.11.3

- Updated [`gdp-wired`](https://github.com/monotykamary/gdp-wired) to `v0.73.0` and re-proved all 303 laws (`bun run laws`).
- Source builds with `scripts/build-rust.mjs` now require [Prism Forge](https://forge.prismsdk.dev/) on macOS and Linux x86-64, with LLVM fallback disabled. Set `JEV_FABRIC_RUST_BUILDER=cargo` to build with Cargo. Forge stays optional under `CI=true`, and a cross-target that Forge cannot build falls back to `cargo-portable`.

## Changes in 0.11.2

- **100% Native Rust `gdp-wired` laws (`crates/jev-laws`)**: Migrated all 303 formal policy law rows to [`gdp-wired` `v0.72.2`](https://github.com/monotykamary/gdp-wired)'s Native Rust SDK (`gdp_rule!`, `gdp_fun!`, `#[derive(GdpChoice)]`, and `RuleBuilder` with ghost map sums), verified with zero solver trust by `gdp-wired-kernel` and held directly in-process against `crates/jev-core` and `crates/jev-fabric`.
- **Removed all Rust↔TypeScript bridge residue**: Deleted `crates/jev-oracle/` (the `cdylib`/stdio FFI bridge), `laws/*.ts`, `scripts/laws-doc.ts`, `--oracle` in `scripts/build-rust.mjs`, and `gdp-wired` / `gdp-wired-cli` npm devDependencies. `docs/laws.md` is now generated directly from Rust (`cargo run --release -p jev-laws -- --doc`).
- **Ported `examples/native/*.ts`**: Updated all 7 native example scripts to drive `jev-fabric -- serve` via `clients/typescript/jev-fabric.ts` (`Fabric`).

## Changes in 0.11.1

- Scoped the Windows npm platform packages under `@monotykamary/jev-fabric-win32-x64` and `@monotykamary/jev-fabric-win32-arm64` with npm Trusted Publishing (OIDC) so all 6 npm packages publish cleanly alongside GitHub Releases.

## Changes in 0.11.0

`jev-fabric` is now **100% native Rust**, built into a ~1.5–2.4 MB standalone executable with [Prism Forge](https://forge.prismsdk.dev/) and [`cargo-portable`](https://github.com/messense/cargo-portable). The ~90 MB Bun-compiled TypeScript runtime (`src/`) is gone.

- **Unchanged wire & store contract**: Protocol 2, Store Format 1, every CLI verb (except dropped `run`), exit code, JSON receipt, `serve` JSONL protocol, legacy `jev`, and all 15 multi-provider `decide` presets.
- **Native Windows support**: Full `win32-x64` and `win32-arm64` executables (UCRT-only `+crt-static`), Job Objects (`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`), Win32 file locking, and npm platform packages (`jev-fabric-win32-x64`, `jev-fabric-win32-arm64`).
- **Static musl Linux**: `linux-x64` and `linux-arm64` are static musl binaries with zero glibc version floor.
- **Size & latency**: 1.50 MB on macOS arm64 (~60× smaller than 0.10.x), ~12 ms `exec /bin/echo` round trip (~2.9× faster), ~2.4 MB `serve` idle RSS.
- **Compiler-enforced `#![no_std]` pure core & 303/303 native `gdp-wired` laws**: `crates/jev-core` has zero external dependencies; all 303 law rows are proven natively in `gdp-wired` and held step-for-step against compiled Rust via `libjev_oracle` across macOS, Linux, and Windows.
- **Breaking change — `run` removed**: The embedded Bun `run` verb and Bun-only `src/lib.ts` library have been removed (`jev-fabric -- run ...` exits 2 with a pointer to `serve`). Drive multi-step loops over `jev-fabric -- serve` using `clients/typescript/jev-fabric.ts` (`jev-fabric/client`) or `clients/python/jev_fabric.py`.

## Changes in 0.10.2

- Gemini Decisions now defaults to `gemini-decision-2`. Existing Google AI Studio keys work. Set `model` to `gemini-decision-1` to retain the previous model.
- Decision 2 supports probabilities from 0 through 1 and changes score confidence. Review thresholds using [Google’s migration guidance](https://aistudio.google.com/docs/decisions-api#calibration-migration).

## Changes in 0.10.1

- Anthropic generated decisions accept opt-in ephemeral prompt caching with a 5-minute or 1-hour lifetime. Existing requests remain unchanged.
- Audit repeated requests, repeated question sets and provider token counts offline, including Gemini Decisions and Reflex guard logs. With Bun installed, run `bun scripts/decision-usage.js < decisions.jsonl` from the extracted release or npm package. No model calls are made.

## Changes in 0.10.0

- **Gemini Decisions (`provider: "gemini"`, `api: "gemini-decisions"`)**: native support for Google's `gemini-decision-1` endpoint (`POST https://generativelanguage.googleapis.com/v1beta/decisions`) with `x-goog-api-key` auth (`GEMINI_API_KEY`, fallback `GOOGLE_API_KEY`), calibrated `noul`/`choice`/`score` (2..255 levels), `prompt_feedback` refusal expansion, and zero-output token usage accounting (`total_input_tokens` / `total_output_tokens`). Aliases `gemini-decisions` and `google-decisions` canonicalize to `gemini`; `google` remains the generated `generateContent` preset (`allowGenerated: true`).
- **Multimodal `media` input (feature `decision-media`)**: additive `media` array supporting `image`, `audio`, `video`, and `document` blocks (inline base64 `data` or HTTPS `uri`, `resolution`, `processing`, `channels`, `sampleRate`, `name`) for `gemini-decisions`, plus image `media` URIs and `detail` (`low`/`high`/`auto`/`original`) for direct `openai-decisions`.
- **OpenAI Decisions GA (`gpt-6-luna`)**: added `providerOptions` for `prompt_cache_key` (up to 64 chars), `prompt_cache_options` (`mode`, `ttl`), opt-in `inputJson` (`input_json` state parts), raised `safety_identifier` limit to 128 chars, per-question `images`, image `detail`, and enforced the 2-option minimum on `choice` questions.
- **TypeSafe Jev 1.14**: fixed `box` answers when TypeSafe returns `"confidence": null`, and allowed `media` image items with `ref` alongside `images`.
- Appended `gemini-decisions` and `decision-media` to `capabilities.features` (protocol 2, store format 1, and all legacy `jev` behavior unchanged).
- Updated `gdp-wired` and `gdp-wired-cli` to `0.66.0` and re-proved all pure-core laws (`bun run laws`).

## Changes in 0.9.1

- Updated `gdp-wired` and `gdp-wired-cli` to `0.64.0` and re-proved all 303 pure-core laws (`bun run laws`).
- Unchanged: every CLI verb, its arguments, exit codes and JSON; the `serve`
  protocol (2); the store format (1).

## Changes in 0.9.0

jev-fabric is now TypeScript on Bun, compiled to one executable with
`bun build --compile`. Bend is gone from the build, the release and the repo.

- Unchanged: every CLI verb, its arguments, exit codes and JSON; the `serve`
  protocol (2); the store format (1). Stores and jobs are shared both ways with
  0.8.1: either binary lists, reads, writes to and stops jobs the other started.
- The pure policy core's laws are proven with
  [gdp-wired](https://www.npmjs.com/package/gdp-wired) and held to the code that
  runs (`bun run laws`; [docs/laws.md](docs/laws.md) lists them).
- `jev-fabric -- run program.ts` runs TypeScript or JavaScript with the Bun
  inside the executable; `import {Scope, Session, Job, Jev, exec} from 'jev-fabric'`
  needs no `node_modules`. Bend programs are no longer supported: see
  [Bend to TypeScript](docs/bend-to-typescript.md).
- `+RTS`, `-RTS` and `--RTS` are no longer runtime options: they reach your
  command as ordinary arguments (a leading `--RTS` is still dropped).
- Performance against 0.8.1, on an M-series Mac:
  - faster: `exec` (about 11 ms vs 14.5), `serve` throughput (2000 requests in
    30 ms vs 166), a `serve` child's spawn (about 2 ms vs 9);
  - slower to start: a bare command (`--version`, `status`) takes about 6 ms vs
    2, and `start` + `wait` about 48 ms vs 38;
  - idle jobs use less CPU than before.
- `serve` session children are supervised inside the `serve` process, with one
  small shell watchdog per session that still stops them if `serve` is killed.
  16 idle children take about 15 MB (0.8.1: about 32 MB).
- Each durable job's worker is a Bun process: about 4 MB of system memory per
  idle job on Linux and about 8 MB on macOS (0.8.1: about 2 MB). The executable
  is about 90 MB (0.8.1: 5 MB).
- The executable ignores `.env` and `bunfig.toml` in the directory it runs from.
- Linux builds need glibc 2.17 or newer (was 2.28); x64 builds run on CPUs
  without AVX2.
- npm: `jev-fabric` also ships the library as TypeScript source. Under Bun,
  `import ... from 'jev-fabric'` is the library plus `binaryPath()`; under Node
  it is the locator, as before (`jev-fabric/locate` either way).

## Install

```sh
curl -fsSL https://raw.githubusercontent.com/fabric-runtime/jev-fabric/main/install.sh | sh
npx skills add fabric-runtime/jev-fabric
```

| Archive | Platform |
| --- | --- |
| `jev-fabric-darwin-arm64.tar.gz` | macOS 11+, Apple silicon |
| `jev-fabric-darwin-x64.tar.gz` | macOS 11+, Intel |
| `jev-fabric-darwin-universal.tar.gz` | macOS 11+, universal |
| `jev-fabric-linux-x64.tar.gz` | Linux x86_64, static (FTLC) |
| `jev-fabric-linux-arm64.tar.gz` | Linux aarch64, static (FTLC) |
| `jev-fabric-win32-x64.tar.gz` | Windows x64 (Clang) |
| `jev-fabric-win32-arm64.tar.gz` | Windows arm64 (Clang) |

The installer picks the archive for your Mac's architecture and falls back to
the universal one for releases that lack it. Update later with
`jev-fabric -- update`, which reruns the installer.

Each archive holds the `jev-fabric` executable, single-file Python and
TypeScript clients (`clients/`) for `jev-fabric -- serve` sessions, the
examples, the docs, the agent skill and `BUILD-PROVENANCE` (commit, Rust
version, build run, the executable's SHA-256). Verify with `SHA256SUMS`; the
installer does this for you.
