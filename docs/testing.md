# Testing

Four layers, each checking something the others can't:

```sh
bun install --frozen-lockfile
bun run typecheck          # tsc over test/, scripts/, the TypeScript client, and examples
bun run test:unit          # cargo test -p jev-core -p jev-fabric
bun run laws               # cargo run --release -p jev-laws (303 native Rust gdp-wired laws)
bun run test:conformance   # builds build/rust/jev-fabric, then runs test/conformance against it
bun run test               # all four, plus a check that docs/laws.md is current
```

## Unit tests

Unit tests live alongside the Rust implementation in `crates/jev-core/src/`
(pure `#![no_std]` policy modules) and `crates/jev-fabric/src/` (native IO
drivers, processes, stores, and HTTP). Run them with
`cargo test -p jev-core -p jev-fabric`.

## Laws

`crates/jev-laws/src/<area>.rs` states every pure policy rule natively in Rust
with [`gdp-wired`](https://github.com/monotykamary/gdp-wired) (`gdp_rule!`,
`gdp_fun!`, `#[derive(GdpChoice)]`, and `RuleBuilder`), proves its laws with
`gdp-wired-solver`, checks every proof independently with `gdp-wired-kernel`
(zero solver trust), refuses a broken variant of each, and runs every rule
directly in-process beside the real Rust code in `crates/jev-core` and
`crates/jev-fabric`.

`cargo run --release -p jev-laws` (or `bun run laws`) prints one row per item
and ends with `ALL LAWS PROVEN` only when all 303 rows hold (~6 s).
[Laws](laws.md) lists them; `cargo run --release -p jev-laws -- --doc`
(`bun run laws:doc`) regenerates that page from the same entries, and CI fails
if `docs/laws.md` is stale.

A law is not a reason to delete a test case unless the case's obligation is a
proven law about the code it tested, or the same boundary is already
witnessed elsewhere. The laws don't reach OS process isolation, kernel
scheduling, or TLS, so those keep their integration and conformance tests.

## Conformance

`test/conformance/` is a black-box suite of the executable: every CLI verb,
the `serve` protocol and the on-disk store. `JEV_FABRIC_BIN` names the binary
under test (`bun run test:conformance` sets it to `build/rust/jev-fabric`).
That build requires [Prism Forge](https://forge.prismsdk.dev/) on macOS and
Linux x86-64 unless `CI=true` or `JEV_FABRIC_RUST_BUILDER=cargo` is set.
`test/rust/vertical.test.ts` and `test/rust/windows.test.ts` cover additional
native runtime guarantees across Unix and Windows.

No test reaches the network or uses a real credential: Jev and decision calls
go to a local fake HTTP endpoint on loopback.

## Clients

The Python client has its own offline suite against a built binary:

```sh
JEV_FABRIC_BIN=build/rust/jev-fabric python3 clients/python/test_jev_fabric.py
```

## CI

`.github/workflows/ci.yml` runs typecheck, Rust unit tests, all 303 native Rust
`gdp-wired` laws, `docs/laws.md` freshness, conformance/Windows suites, the
Python client suite, and a 6-target `cargo-portable` cross-build + ABI audit
(`darwin`/`linux`/`win32` × `arm64`/`x64`) on every push and pull request.
