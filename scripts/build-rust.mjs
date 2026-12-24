#!/usr/bin/env node
/**
 * Build the native executable with Cargo. Cross-build and audit with cargo-portable.
 * darwin/linux/win32 x arm64/x64.
 *
 * Usage:
 *   node scripts/build-rust.mjs --host-only
 *   node scripts/build-rust.mjs --all-targets --audit
 *   node scripts/build-rust.mjs --target win32-x64 --audit
 *
 */
import { spawnSync } from "node:child_process";
import { accessSync, chmodSync, constants, copyFileSync, existsSync, mkdirSync, statSync } from "node:fs";
import { delimiter, dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { parseArgs } from "node:util";

const root = resolve(dirname(fileURLToPath(import.meta.url)), "..");

const ALL_TARGETS = [
  { id: "darwin-arm64", triple: "aarch64-apple-darwin", ext: "", rustflags: "" },
  { id: "darwin-x64", triple: "x86_64-apple-darwin", ext: "", rustflags: "" },
  { id: "linux-x64", triple: "x86_64-unknown-linux-musl", ext: "", rustflags: "" },
  { id: "linux-arm64", triple: "aarch64-unknown-linux-musl", ext: "", rustflags: "" },
  // +crt-static links libunwind statically so Windows PE binaries import only built-in OS/UCRT DLLs.
  { id: "win32-x64", triple: "x86_64-pc-windows-gnullvm", ext: ".exe", rustflags: "-C target-feature=+crt-static" },
  { id: "win32-arm64", triple: "aarch64-pc-windows-gnullvm", ext: ".exe", rustflags: "-C target-feature=+crt-static" },
];

const { values: options } = parseArgs({
  options: {
    outdir: { type: "string", default: "build/rust" },
    "all-targets": { type: "boolean", default: false },
    "host-only": { type: "boolean", default: false },
    target: { type: "string", multiple: true },
    audit: { type: "boolean", default: false },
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

function copyArtifact(src, dst, isExe) {
  copyFileSync(src, dst);
  if (!isExe && process.platform !== "win32") {
    chmodSync(dst, 0o755);
  }
}

const cargoBin = resolveExecutable("cargo");
if (!cargoBin) fail("cargo not found on PATH");
const cargoPortableBin = resolveExecutable("cargo-portable");
const cargoPortableVersion = cargoPortableBin ? commandVersion(cargoBin, ["portable", "--version"]) : undefined;
const rustcVersion = commandVersion(resolveExecutable("rustc"), ["--version"]);
const cargoTargetDir = process.env.CARGO_TARGET_DIR || join(root, "target");

const pkgArgs = ["--locked", "-p", "jev-fabric"];

if (options["host-only"] || (!options["all-targets"] && !(options.target && options.target.length > 0))) {
  const hostExt = isWin ? ".exe" : "";
  const args = ["build", "--release", ...pkgArgs];
  const hostEnv = { ...process.env, CARGO_TARGET_DIR: cargoTargetDir };
  const res = spawnSync(cargoBin, args, { cwd: root, env: hostEnv, stdio: "inherit" });
  if (res.error || res.status !== 0) process.exit(res.status || 1);

  const builtBin = join(cargoTargetDir, "release", `jev-fabric${hostExt}`);
  const outBin = join(outdir, `jev-fabric${hostExt}`);
  copyArtifact(builtBin, outBin, isWin);
  const sizeKb = (statSync(outBin).size / 1024).toFixed(1);
  console.log(`jev-fabric ready (${rustcVersion ?? "cargo"}, host-only): ${outBin} (${sizeKb} KiB)`);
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

const summary = [];
for (const target of requested) {
  const targetOutDir = join(outdir, target.id);
  mkdirSync(targetOutDir, { recursive: true });
  const targetArtifact = join(cargoTargetDir, target.triple, "release", `jev-fabric${target.ext}`);
  const outBin = join(targetOutDir, `jev-fabric${target.ext}`);

  const env = { ...process.env, CARGO_TARGET_DIR: cargoTargetDir };
  if (target.rustflags) {
    env.RUSTFLAGS = env.RUSTFLAGS ? `${env.RUSTFLAGS} ${target.rustflags}` : target.rustflags;
  }
  const res = spawnSync(
    cargoBin,
    ["portable", "build", "--release", "--target", target.triple, ...pkgArgs],
    {
      cwd: root,
      env,
      stdio: "inherit",
    },
  );
  if (res.error || res.status !== 0 || !existsSync(targetArtifact)) {
    console.error(`cargo portable build failed for ${target.id}`);
    process.exit(res.status || 1);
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
  summary.push(`${target.id} [cargo-portable] (${(statSync(outBin).size / 1024).toFixed(1)} KiB)`);
}

console.log(`jev-fabric cross-build complete: ${summary.join(", ")}`);
