#!/usr/bin/env node
/**
 * Build the native Rust `jev-fabric` executable using Prism Forge (zero-LLVM
 * backend) + `cargo-portable` (cross-compilation + ABI audit), modeled on
 * `pi-fabric`'s proven build pipeline across all 6 targets:
 * darwin/linux/win32 x arm64/x64.
 *
 * Usage:
 *   node scripts/build-rust.mjs --host-only
 *   node scripts/build-rust.mjs --all-targets --audit
 *   node scripts/build-rust.mjs --target win32-x64 --audit
 *
 * Prism Forge is required for local builds on macOS and Linux x86-64: a missing
 * Forge or a failed Forge build for the host stops here, with LLVM fallback
 * disabled. A cross-target Forge cannot build falls back to cargo-portable.
 * JEV_FABRIC_RUST_BUILDER selects the compiler:
 *   auto (default)  the rule above; under CI=true and on other hosts, Forge when
 *                   it is installed and works, otherwise Cargo
 *   cargo           never Forge (also --no-forge or JEV_FABRIC_NO_FORGE=1)
 *   forge           the rule above on every macOS and Linux host, CI included
 * Windows targets always build with cargo-portable's LLVM toolchain.
 */
import { spawnSync } from "node:child_process";
import { accessSync, chmodSync, constants, copyFileSync, existsSync, mkdirSync, statSync } from "node:fs";
import { homedir } from "node:os";
import { delimiter, dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { parseArgs } from "node:util";

const root = resolve(dirname(fileURLToPath(import.meta.url)), "..");

const ALL_TARGETS = [
  { id: "darwin-arm64", triple: "aarch64-apple-darwin", ext: "", forgeSupported: true, rustflags: "" },
  { id: "darwin-x64", triple: "x86_64-apple-darwin", ext: "", forgeSupported: true, rustflags: "" },
  { id: "linux-x64", triple: "x86_64-unknown-linux-musl", ext: "", forgeSupported: true, rustflags: "" },
  { id: "linux-arm64", triple: "aarch64-unknown-linux-musl", ext: "", forgeSupported: true, rustflags: "" },
  // +crt-static links libunwind statically so Windows PE binaries import only built-in OS/UCRT DLLs.
  { id: "win32-x64", triple: "x86_64-pc-windows-gnullvm", ext: ".exe", forgeSupported: false, rustflags: "-C target-feature=+crt-static" },
  { id: "win32-arm64", triple: "aarch64-pc-windows-gnullvm", ext: ".exe", forgeSupported: false, rustflags: "-C target-feature=+crt-static" },
];

const { values: options } = parseArgs({
  options: {
    outdir: { type: "string", default: "build/rust" },
    "all-targets": { type: "boolean", default: false },
    "host-only": { type: "boolean", default: false },
    target: { type: "string", multiple: true },
    audit: { type: "boolean", default: false },
    "no-forge": { type: "boolean", default: false },
  },
});

const outdir = resolve(root, options.outdir);
mkdirSync(outdir, { recursive: true });

function resolveExecutable(name) {
  const pathEnv = process.env.PATH || "";
  const exts = process.platform === "win32" ? [".exe", ".cmd", ".bat", ""] : [""];
  for (const dir of pathEnv.split(delimiter)) {
    if (!dir) continue;
    for (const ext of exts) {
      const candidate = join(dir, `${name}${ext}`);
      try {
        accessSync(candidate, process.platform === "win32" ? constants.F_OK : constants.X_OK);
        if (statSync(candidate).isFile()) return candidate;
      } catch {
        // skip
      }
    }
  }
  return undefined;
}

function commandVersion(cmdPath, args = ["--version"]) {
  if (!cmdPath) return undefined;
  const res = spawnSync(cmdPath, args, { encoding: "utf8" });
  if (res.error || res.status !== 0) return undefined;
  return (res.stdout || res.stderr || "").trim().split(/\r?\n/)[0] || "ok";
}

function fail(message, status = 1) {
  console.error(message);
  process.exit(status);
}

const isWin = process.platform === "win32";

function resolveBuilderMode() {
  if (options["no-forge"] || process.env.JEV_FABRIC_NO_FORGE === "1") return "cargo";
  const mode = process.env.JEV_FABRIC_RUST_BUILDER || "auto";
  if (!["auto", "cargo", "forge"].includes(mode)) {
    fail(`JEV_FABRIC_RUST_BUILDER must be auto, cargo or forge (got ${JSON.stringify(mode)})`, 2);
  }
  if (mode === "forge" && isWin) {
    fail("JEV_FABRIC_RUST_BUILDER=forge is not supported on Windows hosts; use cargo or auto", 2);
  }
  return mode;
}

function resolvePrismForge() {
  const installed = join(process.env.FORGE_HOME || join(homedir(), ".forge"), "bin");
  const candidates = [
    resolveExecutable("rforge"),
    resolveExecutable("forge"),
    join(installed, "rforge"),
    join(installed, "forge"),
  ];
  for (const bin of candidates) {
    if (!bin || !existsSync(bin)) continue;
    // Foundry also ships a `forge`; only Prism Forge answers --forge-version.
    const res = spawnSync(bin, ["--forge-version"], { encoding: "utf8" });
    if (!res.error && res.status === 0 && /forge/i.test(res.stdout || res.stderr || "")) {
      const version = (res.stdout || res.stderr || "").trim().split(/\r?\n/)[0] || "forge";
      return { bin, version };
    }
  }
  return undefined;
}

/** The Forge to build with, or undefined for Cargo. Exits if a required Forge is missing. */
function selectForge(mode, required) {
  if (mode === "cargo" || isWin) return undefined;
  const found = resolvePrismForge();
  if (!found && required) {
    fail(`Prism Forge is required to build jev-fabric on ${process.platform}-${process.arch}, and was not found
on PATH or in \${FORGE_HOME:-~/.forge}/bin.

Install it (https://forge.prismsdk.dev), then run this again:
  curl --proto '=https' --tlsv1.2 -fsSL https://raw.githubusercontent.com/0xtlt/forge/main/install.sh | sh
${process.platform === "darwin" && process.arch === "x64" ? "Intel Macs have no prebuilt Forge: build it from source (https://github.com/0xtlt/forge#from-source).\n" : ""}
Or build with Cargo instead:
  JEV_FABRIC_RUST_BUILDER=cargo bun run build`);
  }
  return found;
}

function cargoPortableEnv(cargoExec, triple) {
  // Evaluate through POSIX sh so PATH/variable expansions and shell quoting
  // emitted by `cargo portable env` resolve identically to interactive shells.
  const res = spawnSync(
    "sh",
    ["-c", 'eval "$("$1" portable env --target "$2")" && env -0', "_", cargoExec, triple],
    {
      cwd: root,
      encoding: "utf8",
    },
  );
  if (res.error || res.status !== 0) return undefined;
  const env = {};
  for (const entry of (res.stdout || "").split("\0")) {
    if (!entry) continue;
    const eq = entry.indexOf("=");
    if (eq <= 0) continue;
    env[entry.slice(0, eq)] = entry.slice(eq + 1);
  }
  return env;
}

function copyArtifact(src, dst, isExe) {
  copyFileSync(src, dst);
  if (!isExe && process.platform !== "win32") {
    chmodSync(dst, 0o755);
  }
}

const cargoBin = resolveExecutable("cargo");
if (!cargoBin) fail("cargo not found on PATH");
const builderMode = resolveBuilderMode();
const inCi = Boolean(process.env.CI) && !["0", "false"].includes(process.env.CI);
const forgeRequired =
  builderMode === "forge" ||
  (builderMode === "auto" &&
    !inCi &&
    (process.platform === "darwin" || (process.platform === "linux" && process.arch === "x64")));
const cargoPortableBin = resolveExecutable("cargo-portable");
const cargoPortableVersion = cargoPortableBin ? commandVersion(cargoBin, ["portable", "--version"]) : undefined;
const rustcVersion = commandVersion(resolveExecutable("rustc"), ["--version"]);
const cargoTargetDir = process.env.CARGO_TARGET_DIR || join(root, "target");

const pkgArgs = ["-p", "jev-fabric"];

if (options["host-only"] || (!options["all-targets"] && !(options.target && options.target.length > 0))) {
  const hostExt = isWin ? ".exe" : "";
  const args = ["build", "--release", ...pkgArgs];
  const hostEnv = { ...process.env, CARGO_TARGET_DIR: cargoTargetDir };
  let forge = selectForge(builderMode, forgeRequired);
  if (forge) {
    const res = spawnSync(forge.bin, args, {
      cwd: root,
      env: { ...hostEnv, FORGE_NO_LLVM_FALLBACK: "1" },
      stdio: "inherit",
    });
    if (res.error || res.status !== 0) {
      if (forgeRequired) {
        fail("forge build failed; set JEV_FABRIC_RUST_BUILDER=cargo to build with Cargo instead", res.status ?? 1);
      }
      console.warn("forge build failed; falling back to cargo build");
      forge = undefined;
    }
  }
  if (!forge) {
    const res = spawnSync(cargoBin, args, { cwd: root, env: hostEnv, stdio: "inherit" });
    if (res.error || res.status !== 0) process.exit(res.status ?? 1);
  }

  const builtBin = join(cargoTargetDir, "release", `jev-fabric${hostExt}`);
  const outBin = join(outdir, `jev-fabric${hostExt}`);
  copyArtifact(builtBin, outBin, isWin);
  const sizeKb = (statSync(outBin).size / 1024).toFixed(1);
  console.log(`jev-fabric ready (${forge?.version ?? rustcVersion ?? "cargo"}, host-only): ${outBin} (${sizeKb} KiB)`);
  process.exit(0);
}

const requested = options["all-targets"]
  ? ALL_TARGETS
  : (options.target || []).map((id) => {
      const found = ALL_TARGETS.find((t) => t.id === id || t.triple === id);
      if (!found) {
        console.error(`unknown target: ${id} (expected one of: ${ALL_TARGETS.map((t) => t.id).join(", ")})`);
        process.exit(2);
      }
      return found;
    });

if (!cargoPortableVersion) {
  fail(`cargo-portable is required for cross-target builds and was not found on PATH.

Install it (https://github.com/messense/cargo-portable), then run this again:
  cargo install --locked cargo-portable`);
}
const prismForge = requested.some((t) => t.forgeSupported) ? selectForge(builderMode, forgeRequired) : undefined;

const hostId = `${process.platform}-${process.arch}`;
const summary = [];
for (const target of requested) {
  const targetOutDir = join(outdir, target.id);
  mkdirSync(targetOutDir, { recursive: true });
  const targetArtifact = join(cargoTargetDir, target.triple, "release", `jev-fabric${target.ext}`);
  const outBin = join(targetOutDir, `jev-fabric${target.ext}`);

  let usedBackend = "cargo-portable";
  let compiled = false;
  const mustUseForge = forgeRequired && target.id === hostId;

  if (prismForge && target.forgeSupported) {
    const portableEnv = cargoPortableEnv(cargoBin, target.triple);
    if (portableEnv) {
      const forgeRes = spawnSync(
        prismForge.bin,
        ["build", "--release", "--target", target.triple, "-p", "jev-fabric"],
        {
          cwd: root,
          env: { ...portableEnv, CARGO_TARGET_DIR: cargoTargetDir, FORGE_NO_LLVM_FALLBACK: "1" },
          stdio: "inherit",
        },
      );
      if (!forgeRes.error && forgeRes.status === 0 && existsSync(targetArtifact)) {
        compiled = true;
        usedBackend = `${prismForge.version}+cargo-portable`;
      } else if (mustUseForge) {
        fail(
          `forge build failed for ${target.id}; set JEV_FABRIC_RUST_BUILDER=cargo to build with cargo-portable alone`,
          forgeRes.status || 1,
        );
      } else {
        console.warn(`forge build failed for ${target.id}; falling back to cargo portable build`);
      }
    } else if (mustUseForge) {
      fail(`cargo portable env failed for ${target.id}`);
    } else {
      console.warn(`cargo portable env failed for ${target.id}; falling back to cargo portable build`);
    }
  }

  if (!compiled) {
    const env = { ...process.env, CARGO_TARGET_DIR: cargoTargetDir };
    if (target.rustflags) {
      env.RUSTFLAGS = env.RUSTFLAGS ? `${env.RUSTFLAGS} ${target.rustflags}` : target.rustflags;
    }
    const res = spawnSync(
      cargoBin,
      ["portable", "build", "--release", "--target", target.triple, "-p", "jev-fabric"],
      {
        cwd: root,
        env,
        stdio: "inherit",
      },
    );
    if (res.error || res.status !== 0 || !existsSync(targetArtifact)) {
      console.error(`cargo portable build failed for ${target.id}`);
      process.exit(res.status ?? 1);
    }
  }

  if (options.audit) {
    const auditRes = spawnSync(cargoBin, ["portable", "audit", targetArtifact, "--target", target.triple], {
      cwd: root,
      stdio: "inherit",
    });
    if (auditRes.error || auditRes.status !== 0) {
      console.error(`cargo portable audit failed for ${target.id}`);
      process.exit(auditRes.status ?? 1);
    }
  }

  copyArtifact(targetArtifact, outBin, Boolean(target.ext));
  summary.push(`${target.id} [${usedBackend}] (${(statSync(outBin).size / 1024).toFixed(1)} KiB)`);
}

console.log(`jev-fabric cross-build complete: ${summary.join(", ")}`);
