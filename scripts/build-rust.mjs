#!/usr/bin/env node
/**
 * Build the native Rust `jev-fabric` executable using Prism Forge (zero-LLVM
 * backend) + `cargo-portable` (cross-compilation + ABI audit), modeled on
 * `pi-fabric`'s proven build pipeline.
 *
 * Usage:
 *   node scripts/build-rust.mjs --host-only
 *   node scripts/build-rust.mjs --all-targets --audit
 *   node scripts/build-rust.mjs --target linux-x64 --audit
 *
 * Toolchain priority:
 *   1. Cross-compilation: `cargo portable env --target <triple>` + `forge build --release`
 *      when Prism Forge supports the target, falling back cleanly to
 *      `cargo portable build --release`, then `cargo portable audit` when enabled.
 *   2. Host-only local dev: `forge build --release` (preferred) or `cargo build --release`.
 */
import { spawnSync } from "node:child_process";
import { accessSync, chmodSync, constants, copyFileSync, existsSync, mkdirSync, statSync } from "node:fs";
import { delimiter, dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { parseArgs } from "node:util";

const root = resolve(dirname(fileURLToPath(import.meta.url)), "..");

const ALL_TARGETS = [
  { id: "darwin-arm64", triple: "aarch64-apple-darwin", forgeSupported: true },
  { id: "darwin-x64", triple: "x86_64-apple-darwin", forgeSupported: true },
  { id: "linux-x64", triple: "x86_64-unknown-linux-musl", forgeSupported: true },
  { id: "linux-arm64", triple: "aarch64-unknown-linux-musl", forgeSupported: true },
];

const { values: options } = parseArgs({
  options: {
    outdir: { type: "string", default: "build/rust" },
    "all-targets": { type: "boolean", default: false },
    "host-only": { type: "boolean", default: false },
    target: { type: "string", multiple: true },
    audit: { type: "boolean", default: false },
    "no-forge": { type: "boolean", default: false },
    "oracle": { type: "boolean", default: false },
  },
});

const outdir = resolve(root, options.outdir);
mkdirSync(outdir, { recursive: true });

function resolveExecutable(name) {
  const pathEnv = process.env.PATH || "";
  for (const dir of pathEnv.split(delimiter)) {
    if (!dir) continue;
    const candidate = join(dir, name);
    try {
      accessSync(candidate, constants.X_OK);
      if (statSync(candidate).isFile()) return candidate;
    } catch {
      // skip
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

function resolvePrismForge() {
  if (options["no-forge"] || process.env.JEV_FABRIC_NO_FORGE === "1") return undefined;
  for (const name of ["rforge", "forge"]) {
    const bin = resolveExecutable(name);
    if (!bin) continue;
    const res = spawnSync(bin, ["--forge-version"], { encoding: "utf8" });
    if (!res.error && res.status === 0 && /forge/i.test(res.stdout || res.stderr || "")) {
      const version = (res.stdout || res.stderr || "").trim().split(/\r?\n/)[0] || "forge";
      return { bin, version };
    }
  }
  return undefined;
}

function hostTarget() {
  const osTag = process.platform === "darwin" ? "darwin" : process.platform === "linux" ? "linux" : undefined;
  const archTag = process.arch === "arm64" ? "arm64" : process.arch === "x64" ? "x64" : undefined;
  if (!osTag || !archTag) return undefined;
  return ALL_TARGETS.find((t) => t.id === `${osTag}-${archTag}`);
}

function cargoPortableEnv(cargoExec, triple) {
  const res = spawnSync(cargoExec, ["portable", "env", "--target", triple], {
    cwd: root,
    encoding: "utf8",
  });
  if (res.error || res.status !== 0) return undefined;
  const env = { ...process.env };
  for (const line of (res.stdout || "").split(/\r?\n/)) {
    const trimmed = line.trim();
    if (!trimmed || trimmed.startsWith("#")) continue;
    const stripped = trimmed.startsWith("export ") ? trimmed.slice(7) : trimmed;
    const eq = stripped.indexOf("=");
    if (eq <= 0) continue;
    const key = stripped.slice(0, eq).trim();
    let val = stripped.slice(eq + 1).trim();
    if ((val.startsWith("'") && val.endsWith("'")) || (val.startsWith("\"") && val.endsWith("\""))) {
      val = val.slice(1, -1);
    }
    env[key] = val;
  }
  return env;
}

const cargoBin = resolveExecutable("cargo");
if (!cargoBin) {
  console.error("cargo not found on PATH");
  process.exit(1);
}
const prismForge = resolvePrismForge();
const cargoPortableBin = resolveExecutable("cargo-portable");
const cargoPortableVersion = cargoPortableBin ? commandVersion(cargoBin, ["portable", "--version"]) : undefined;
const rustcVersion = commandVersion(resolveExecutable("rustc"), ["--version"]);
const cargoTargetDir = process.env.CARGO_TARGET_DIR || join(root, "target");

const pkgArgs = options.oracle ? ["-p", "jev-fabric", "-p", "jev-oracle"] : ["-p", "jev-fabric"];

if (options["host-only"] || (!options["all-targets"] && !(options.target && options.target.length > 0))) {
  const builder = prismForge
    ? { bin: prismForge.bin, label: prismForge.version }
    : { bin: cargoBin, label: rustcVersion || "cargo" };

  const args = ["build", "--release", ...pkgArgs];
  const res = spawnSync(builder.bin, args, {
    cwd: root,
    env: { ...process.env, CARGO_TARGET_DIR: cargoTargetDir },
    stdio: "inherit",
  });
  if (res.error || res.status !== 0) {
    process.exit(res.status ?? 1);
  }

  const builtBin = join(cargoTargetDir, "release", "jev-fabric");
  const outBin = join(outdir, "jev-fabric");
  copyFileSync(builtBin, outBin);
  chmodSync(outBin, 0o755);
  const sizeKb = (statSync(outBin).size / 1024).toFixed(1);
  console.log(`jev-fabric ready (${builder.label}, host-only): ${outBin} (${sizeKb} KiB)`);

  if (options.oracle) {
    const builtOracle = join(cargoTargetDir, "release", "jev-oracle");
    const outOracle = join(outdir, "jev-oracle");
    copyFileSync(builtOracle, outOracle);
    chmodSync(outOracle, 0o755);
    const libName = process.platform === "darwin" ? "libjev_oracle.dylib" : "libjev_oracle.so";
    const builtLib = join(cargoTargetDir, "release", libName);
    const outLib = join(outdir, libName);
    copyFileSync(builtLib, outLib);
    console.log(`jev-oracle ready: ${outOracle}, ${outLib}`);
  }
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
  console.error("`cargo-portable` is required for cross-target builds");
  process.exit(1);
}

const summary = [];
for (const target of requested) {
  const targetOutDir = join(outdir, target.id);
  mkdirSync(targetOutDir, { recursive: true });
  const targetArtifact = join(cargoTargetDir, target.triple, "release", "jev-fabric");
  const outBin = join(targetOutDir, "jev-fabric");

  let usedBackend = "cargo-portable";
  let compiled = false;

  if (prismForge && target.forgeSupported) {
    const portableEnv = cargoPortableEnv(cargoBin, target.triple);
    if (portableEnv) {
      const forgeRes = spawnSync(
        prismForge.bin,
        ["build", "--release", "--target", target.triple, "-p", "jev-fabric"],
        {
          cwd: root,
          env: { ...portableEnv, CARGO_TARGET_DIR: cargoTargetDir },
          stdio: "inherit",
        },
      );
      if (!forgeRes.error && forgeRes.status === 0 && existsSync(targetArtifact)) {
        compiled = true;
        usedBackend = `${prismForge.version}+cargo-portable`;
      } else {
        console.warn(`forge build failed for ${target.id}; falling back to cargo portable build`);
      }
    }
  }

  if (!compiled) {
    const res = spawnSync(
      cargoBin,
      ["portable", "build", "--release", "--target", target.triple, "-p", "jev-fabric"],
      {
        cwd: root,
        env: { ...process.env, CARGO_TARGET_DIR: cargoTargetDir },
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

  copyFileSync(targetArtifact, outBin);
  chmodSync(outBin, 0o755);
  summary.push(`${target.id} [${usedBackend}] (${(statSync(outBin).size / 1024).toFixed(1)} KiB)`);
}

console.log(`jev-fabric cross-build complete: ${summary.join(", ")}`);
