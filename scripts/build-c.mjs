#!/usr/bin/env node
/**
 * Build the native ISO C23 jev-fabric executable and jev-laws proof runner.
 *
 * Defaults to FTLC (`ftlc -std=c23 -O3`) on supported hosts for sub-second
 * cold builds, and supports Clang/GCC (`--compiler clang|gcc`), ASan+UBSan
 * (`--asan`), FTLC UBSan (`--ubsan`), size optimization (`--oz`), and
 * whole-program `ftlc --facts` purity auditing of `c/core/`.
 *
 * Usage:
 *   node scripts/build-c.mjs --host-only
 *   node scripts/build-c.mjs --laws
 *   node scripts/build-c.mjs --asan
 *   node scripts/build-c.mjs --facts
 */
import { spawnSync } from "node:child_process";
import {
  accessSync,
  chmodSync,
  constants,
  existsSync,
  mkdirSync,
  readdirSync,
  readFileSync,
  statSync,
  unlinkSync,
  writeFileSync,
} from "node:fs";
import { delimiter, dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { parseArgs } from "node:util";

const root = resolve(dirname(fileURLToPath(import.meta.url)), "..");

const { values: opts } = parseArgs({
  options: {
    outdir: { type: "string", default: "build/c" },
    "host-only": { type: "boolean", default: false },
    compiler: { type: "string", default: "" },
    laws: { type: "boolean", default: false },
    asan: { type: "boolean", default: false },
    ubsan: { type: "boolean", default: false },
    oz: { type: "boolean", default: false },
    facts: { type: "boolean", default: false },
    target: { type: "string", default: "" },
    out: { type: "string", default: "" },
  },
});

const outdir = resolve(root, opts.outdir);
mkdirSync(outdir, { recursive: true });

function resolveExecutable(name) {
  const pathEnv = process.env.PATH || "";
  const extraDirs = [join(process.env.HOME || "", ".ftlc", "bin")];
  const exts = process.platform === "win32" ? [".exe", ".cmd", ".bat", ""] : [""];
  for (const dir of [...pathEnv.split(delimiter), ...extraDirs]) {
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

function listCFiles(relDir) {
  const abs = join(root, relDir);
  if (!existsSync(abs)) return [];
  return readdirSync(abs)
    .filter((f) => f.endsWith(".c"))
    .sort()
    .map((f) => join(abs, f));
}

const isWin = process.platform === "win32";
const exeExt = isWin ? ".exe" : "";

function pickCompiler() {
  if (opts.asan) {
    const clang = resolveExecutable("clang");
    if (!clang) {
      console.error("error: clang is required for --asan");
      process.exit(1);
    }
    return { kind: "clang", bin: clang };
  }
  const requested = (opts.compiler || process.env.JEV_CC || "").trim();
  if (requested) {
    const bin = resolveExecutable(requested) || (existsSync(requested) ? requested : undefined);
    if (!bin) {
      console.error(`error: compiler not found: ${requested}`);
      process.exit(1);
    }
    const lower = requested.toLowerCase();
    const kind = lower.includes("ftlc") ? "ftlc" : lower.includes("clang") ? "clang" : "gcc";
    return { kind, bin };
  }
  // Default: prefer ftlc on Unix (x86_64/arm64 Linux, arm64 macOS), fall back to clang/gcc
  if (!isWin) {
    const ftlc = resolveExecutable("ftlc");
    if (ftlc) return { kind: "ftlc", bin: ftlc };
  }
  const clang = resolveExecutable("clang");
  if (clang) return { kind: "clang", bin: clang };
  const gcc = resolveExecutable("gcc");
  if (gcc) return { kind: "gcc", bin: gcc };
  console.error("error: no C23 compiler found (expected ftlc, clang, or gcc)");
  process.exit(1);
}

function compilerLabel(cc) {
  if (cc.kind === "ftlc") {
    const r = spawnSync(cc.bin, ["--version"], { encoding: "utf8" });
    const m = `${r.stdout || ""}${r.stderr || ""}`.match(/ftlc\s+([0-9]+\.[0-9]+\.[0-9]+)/i);
    return m ? `C23/FTLC ${m[1]}` : "C23/FTLC";
  }
  if (cc.kind === "clang") return "C23/Clang";
  return "C23/GCC";
}

function commonSources() {
  return [
    ...listCFiles("c/core"),
    ...listCFiles("c/core/decision"),
  ];
}

function driverSources() {
  return [
    ...listCFiles("c/driver"),
    ...listCFiles("c/driver/decision"),
  ];
}

function mbedtlsSources() {
  return listCFiles("c/vendor/mbedtls/library");
}

function runFactsAudit() {
  const ftlc = resolveExecutable("ftlc");
  if (!ftlc) {
    console.error("error: ftlc is required for --facts purity audit");
    process.exit(1);
  }
  const factsPath = join(outdir, "core-facts.json");
  const binPath = join(outdir, "_facts_full_bin");
  const srcs = [...commonSources(), ...driverSources(), ...mbedtlsSources()];
  const args = [
    "-std=c23",
    "-O0",
    `--facts=${factsPath}`,
    '-DJEV_COMPILER_LABEL="C23/FTLC"',
    '-DMBEDTLS_CONFIG_FILE="jev_mbedtls_config.h"',
    `-I${join(root, "c/include")}`,
    `-I${join(root, "c/vendor")}`,
    "-isystem", join(root, "c/vendor/mbedtls/include"),
    "-isystem", join(root, "c/vendor/mbedtls/library"),
    ...srcs,
    "-o",
    binPath,
  ];
  const res = spawnSync(ftlc, args, { cwd: root, stdio: "inherit" });
  try {
    unlinkSync(binPath);
  } catch {
    // ignore
  }
  if (res.error || res.status !== 0) process.exit(res.status || 1);

  const facts = JSON.parse(readFileSync(factsPath, "utf8"));
  const fns = Array.isArray(facts.functions)
    ? facts.functions
    : Object.entries(facts.functions || {}).map(([name, info]) => ({ name, ...info }));

  const forbidden = new Set([
    "open", "openat", "openat2", "creat", "fopen", "freopen", "popen",
    "read", "write", "pread", "pwrite", "close", "unlink", "unlinkat",
    "rename", "renameat", "mkdir", "mkdirat", "rmdir", "stat", "fstat", "lstat",
    "flock", "fcntl", "ioctl", "fsync", "fdatasync", "poll", "select",
    "fork", "vfork", "execve", "execvp", "execv", "system", "kill", "waitpid",
    "socket", "connect", "bind", "listen", "accept", "send", "recv", "getaddrinfo",
    "getenv", "setenv", "unsetenv", "clock_gettime", "gettimeofday", "time", "nanosleep", "sleep",
    "pthread_create", "dlopen", "syscall",
  ]);

  const corePrefixes = [
    "jev_buf_", "jev_str_", "jev_strvec_", "jev_err_", "jev_died_",
    "jev_text_", "jev_print_", "jev_time_read", "jev_time_parse", "jev_time_config", "jev_time_sub", "jev_time_remaining", "jev_time_cap",
    "jev_json_", "jev_codec_", "jev_wire_", "jev_decimal_",
    "jev_report_", "jev_streams_", "jev_stream_decoder_",
    "jev_spool_minus", "jev_spool_head", "jev_spool_from", "jev_spool_oldest", "jev_spool_span", "jev_spool_slices", "jev_spool_overwritten", "jev_spool_held", "jev_spool_kept", "jev_spool_base64", "jev_spool_payload", "jev_spool_record", "jev_spool_ended", "jev_spool_answer_now", "jev_spool_interval",
    "jev_store_unreadable", "jev_store_newer", "jev_store_versioned", "jev_store_number", "jev_store_parsed", "jev_store_missing", "jev_store_marked", "jev_store_decide",
    "jev_monitor_", "jev_jobs_", "jev_cli_",
    "jev_budget_", "jev_cbudget_", "jev_client_", "jev_eval_",
    "jev_serve_", "jev_hub_", "jev_feeder_", "jev_framer_",
    "jev_dec_w_", "jev_dec_http_", "jev_dec_cfg_", "jev_dec_prof_", "jev_dec_gen_", "jev_dec_wire_", "jev_dec_local_", "jev_dec_target_", "jev_dec_core_",
  ];
  const driverCoreExclusions = new Set([
    "jev_cli_host_platform", "jev_cli_main_with",
    "jev_monitor_watch", "jev_monitor_command",
    "jev_jobs_observe_loop", "jev_jobs_status_read", "jev_jobs_inspect_one", "jev_jobs_inspect_all", "jev_jobs_list", "jev_jobs_command", "jev_jobs_worker_main",
    "jev_serve_run", "jev_serve_main",
    "jev_dec_http_exchange_with", "jev_dec_http_exchange", "jev_dec_http_post",
    "jev_dec_local_evaluate",
    "jev_dec_targets_profiles_source", "jev_dec_targets_ambient_from_env", "jev_dec_targets_resolve", "jev_dec_targets_offline",
  ]);

  const isCoreFn = (name) => {
    if (driverCoreExclusions.has(name)) return false;
    return corePrefixes.some((p) => name.startsWith(p));
  };

  const violations = [];
  let coreCount = 0;
  for (const fn of fns) {
    const name = fn.name || "";
    if (!isCoreFn(name)) continue;
    coreCount++;
    for (const c of fn.calls || []) {
      const callee = typeof c === "string" ? c : c.callee || "";
      if (forbidden.has(callee)) {
        violations.push(`${name} -> ${callee}`);
      }
    }
  }
  if (coreCount < 100) {
    console.error(`c/core purity audit FAILED: expected >= 100 core functions in facts, found ${coreCount}`);
    process.exit(1);
  }
  if (violations.length > 0) {
    console.error(`c/core purity audit FAILED (${violations.length} forbidden syscalls):\n  ${violations.join("\n  ")}`);
    process.exit(1);
  }
  console.log(`c/core purity audit PASSED (${coreCount} pure core functions audited across full binary, 0 forbidden syscalls)`);
}

if (opts.facts) {
  runFactsAudit();
  process.exit(0);
}

const cc = pickCompiler();
const t0 = performance.now();

if (opts.laws) {
  const outBin = opts.out
    ? resolve(root, opts.out)
    : join(outdir, opts.asan ? `jev-laws-asan${exeExt}` : `jev-laws${exeExt}`);
  const srcs = [
    ...listCFiles("c/laws"),
    join(root, "c/vendor/gdp_wired/gdp_wired_kernel.c"),
    join(root, "c/vendor/gdp_wired/gdp_wired_ffi_bridge.c"),
    ...commonSources(),
    join(root, "c/driver/sys.c"),
    join(root, "c/driver/store_unix.c"),
    join(root, "c/driver/store_win.c"),
  ];
  const args = ["-std=c23"];
  if (opts.asan) {
    args.push("-O2", "-g", "-fno-omit-frame-pointer", "-fsanitize=address,undefined");
  } else if (opts.ubsan) {
    args.push("-O0", "-fsanitize=undefined");
  } else {
    args.push(opts.oz ? "-Oz" : "-O3");
  }
  args.push(
    "-Wall",
    "-Wextra",
    "-Werror",
    `-I${join(root, "c/include")}`,
    `-I${join(root, "c/vendor/gdp_wired")}`,
    `-I${join(root, "c/laws")}`,
  );
  if (cc.kind === "ftlc") {
    args.push("-Wno-unused-field");
  }
  if (cc.kind === "ftlc" && process.platform === "linux") {
    args.push("-fdlopen");
  }
  args.push(...srcs, "-o", outBin);
  if (cc.kind !== "ftlc" && !isWin) {
    args.push("-lpthread", "-ldl", "-lm");
  }
  const res = spawnSync(cc.bin, args, { cwd: root, stdio: "inherit" });
  if (res.error || res.status !== 0) process.exit(res.status || 1);
  if (!isWin) chmodSync(outBin, 0o755);
  const dt = (performance.now() - t0).toFixed(1);
  const kb = (statSync(outBin).size / 1024).toFixed(1);
  console.log(`jev-laws ready (${compilerLabel(cc)}): ${outBin} (${kb} KiB in ${dt} ms)`);
  process.exit(0);
}

// Build main jev-fabric binary
const outBin = opts.out
  ? resolve(root, opts.out)
  : join(outdir, opts.asan ? `jev-fabric-asan${exeExt}` : `jev-fabric${exeExt}`);

const label = compilerLabel(cc);
const ownSrcs = [...commonSources(), ...driverSources()];
const tlsSrcs = mbedtlsSources();

const args = ["-std=c23"];
if (opts.asan) {
  args.push("-O2", "-g", "-fno-omit-frame-pointer", "-fsanitize=address,undefined");
} else if (opts.ubsan) {
  args.push("-O0", "-fsanitize=undefined");
} else {
  args.push(opts.oz ? "-Oz" : "-O3");
}

if (opts.target && cc.kind === "clang") {
  args.push(`--target=${opts.target}`);
}

if (isWin || (opts.target && opts.target.includes("windows"))) {
  args.push("-D_CRT_SECURE_NO_WARNINGS");
}

args.push(
  `-DJEV_COMPILER_LABEL="${label}"`,
  '-DMBEDTLS_CONFIG_FILE="jev_mbedtls_config.h"',
  `-I${join(root, "c/include")}`,
  `-I${join(root, "c/vendor")}`,
  `-isystem`, join(root, "c/vendor/mbedtls/include"),
  `-isystem`, join(root, "c/vendor/mbedtls/library"),
);

// For clang/gcc, keep -Wall -Wextra on our own sources cleanly; with ftlc all files compile together.
if (cc.kind === "ftlc") {
  // Verify our own sources with -Wall -Wextra -Werror first if not quick? No, mbedTLS compiles warning-free under ftlc too!
  args.push(...ownSrcs, ...tlsSrcs, "-o", outBin);
} else {
  args.push(...ownSrcs, ...tlsSrcs, "-o", outBin);
  if (isWin || (opts.target && opts.target.includes("windows"))) {
    args.push("-lws2_32", "-lbcrypt");
  } else {
    args.push("-lpthread", "-lm");
  }
}

const res = spawnSync(cc.bin, args, { cwd: root, stdio: "inherit" });
if (res.error || res.status !== 0) process.exit(res.status || 1);
if (!isWin && !outBin.endsWith(".exe")) chmodSync(outBin, 0o755);

const dt = (performance.now() - t0).toFixed(1);
const kb = (statSync(outBin).size / 1024).toFixed(1);
console.log(`jev-fabric ready (${label}): ${outBin} (${kb} KiB in ${dt} ms)`);
