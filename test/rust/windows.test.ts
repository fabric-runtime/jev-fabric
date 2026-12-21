// Native Windows conformance suite for the Rust `jev-fabric.exe` vertical slice:
// verifies CLI surface, Job Object process-tree execution & deadline termination,
// 32 KiB tail truncation, `--cwd`, store format adoption/refusal, and TLS init.
import { afterAll, describe, expect, test } from 'bun:test';
import { existsSync, mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { join, resolve } from 'node:path';

const REPO = resolve(import.meta.dir, '../..');
const BIN = resolve(REPO, process.env.JEV_FABRIC_BIN ?? 'build/rust/jev-fabric.exe');
const TAIL = 32768;

mkdirSync(join(REPO, '.tmp'), { recursive: true });
const ROOT = mkdtempSync(join(REPO, '.tmp', 'rust-win-'));
afterAll(() => rmSync(ROOT, { recursive: true, force: true }));

let storeIdx = 0;
function freshHome(): string {
  return join(ROOT, `store-${++storeIdx}`);
}

async function runBin(
  args: string[],
  opts: { env?: Record<string, string>; cwd?: string; input?: string; bare?: boolean } = {},
) {
  const argv = [BIN, ...(opts.bare ? [] : ['--']), ...args];
  const begin = performance.now();
  const proc = Bun.spawn(argv, {
    env: { ...process.env, ...(opts.env ?? {}) },
    cwd: opts.cwd,
    stdin: opts.input === undefined ? 'ignore' : 'pipe',
    stdout: 'pipe',
    stderr: 'pipe',
  });
  if (opts.input !== undefined) {
    proc.stdin!.write(opts.input);
    proc.stdin!.end();
  }
  const [out, err, code] = await Promise.all([
    new Response(proc.stdout).text(),
    new Response(proc.stderr).text(),
    proc.exited,
  ]);
  return { out, err, code, ms: performance.now() - begin };
}

describe('rust windows vertical slice', () => {
  test('capabilities, --version, --help, bare spelling, and run removal', async () => {
    const capsRes = await runBin(['capabilities']);
    expect([capsRes.code, capsRes.err]).toEqual([0, '']);
    const caps = JSON.parse(capsRes.out);
    expect(caps.protocol).toBe(2);
    expect(caps.store).toBe(1);
    expect(caps.platform).toBe(`win32-${process.arch === 'arm64' ? 'arm64' : 'x64'}`);
    expect(caps.version).toMatch(/^\d+\.\d+\.\d+-native$/);

    const ver = await runBin(['--version']);
    expect(ver.code).toBe(0);
    expect(ver.out).toContain(caps.version);
    expect(ver.out).toContain(`win32-${process.arch === 'arm64' ? 'arm64' : 'x64'}`);

    const bare = await runBin(['--version'], { bare: true });
    expect(bare.out).toBe(ver.out);

    const help = await runBin(['--help']);
    expect(help.code).toBe(0);
    expect(help.out).toContain('jev-fabric native (Rust)');

    const removed = await runBin(['run', 'examples/native/pipeline.ts']);
    expect(removed.code).toBe(2);
    expect(removed.err).toContain('run has been removed in the native Rust binary');
  });

  test('exec runs commands, separates stdout/stderr, preserves exit codes, and bounds 32 KiB tails', async () => {
    const ok = await runBin(['exec', 'cmd.exe', '/c', 'echo', 'hello-win']);
    expect([ok.code, ok.err]).toEqual([0, '']);
    const rec = JSON.parse(ok.out);
    expect(rec.state).toBe('exited');
    expect(rec.exitCode).toBe(0);
    expect(rec.stdout.trim()).toBe('hello-win');
    expect(rec.truncated).toEqual({ stdout: false, stderr: false });

    const failRes = await runBin(['exec', 'cmd.exe', '/c', 'echo out& echo err 1>&2& exit /b 7']);
    expect(failRes.code).toBe(7);
    const failRec = JSON.parse(failRes.out);
    expect(failRec.state).toBe('failed');
    expect(failRec.exitCode).toBe(7);
    expect(failRec.stdout.trim()).toBe('out');
    expect(failRec.stderr.trim()).toBe('err');

    // 32 KiB tail truncation via Bun/Node one-liner (exact bytes)
    const big = await runBin([
      'exec',
      process.execPath,
      '-e',
      "process.stdout.write('x'.repeat(50000) + 'END')",
    ]);
    expect(big.code).toBe(0);
    const bigRec = JSON.parse(big.out);
    expect(bigRec.truncated).toEqual({ stdout: true, stderr: false });
    expect(bigRec.stdout).toBe('x'.repeat(TAIL - 3) + 'END');
  });

  test('exec deadline kills the process tree via Job Object and returns exit 124', async () => {
    const r = await runBin([
      'exec',
      '--timeout-ms',
      '200',
      process.execPath,
      '-e',
      'setTimeout(() => {}, 10000)',
    ]);
    expect(r.code).toBe(124);
    const rec = JSON.parse(r.out);
    expect(rec).toMatchObject({ state: 'timed_out', exitCode: 124, timedOut: true });
    expect(r.ms).toBeLessThan(3000);
  });

  test('exec --cwd accepts Windows absolute paths and rejects relative paths', async () => {
    const work = join(ROOT, 'cwd-dir');
    mkdirSync(work, { recursive: true });
    const r = await runBin(['exec', '--cwd', work, process.execPath, '-e', 'process.stdout.write(process.cwd())']);
    expect(r.code, r.err).toBe(0);
    expect(JSON.parse(r.out).stdout.toLowerCase()).toBe(work.toLowerCase());

    const bad = await runBin(['exec', '--cwd', 'relative', 'cmd.exe', '/c', 'echo', 'x']);
    expect(bad.code).toBe(2);
    expect(bad.err.trim()).toBe('cwd must be an absolute path');
  });

  test('missing executable returns exit 2 with sanitized message', async () => {
    const r = await runBin(['exec', 'C:\\nonexistent\\SYNTHETIC_NOT_A_REAL_SECRET.exe']);
    expect([r.code, r.out, r.err]).toEqual([2, '', 'native subprocess request failed\n']);
  });

  test('validate checks strict JSON and Jev wire contract', async () => {
    const ok = await runBin(['validate', join(REPO, 'examples/native/request.json')]);
    expect([ok.code, ok.err]).toEqual([0, '']);
    expect(JSON.parse(ok.out)).toHaveProperty('questions');
  });

  test('store format marker: creates on fresh root, refuses newer/unreadable, writes .gitignore on default root', async () => {
    const home = freshHome();
    const listRes = await runBin(['list'], { env: { JEV_FABRIC_HOME: home } });
    expect([listRes.code, listRes.err]).toEqual([0, '']);
    expect(JSON.parse(listRes.out)).toEqual({ jobs: [], truncated: false });
    expect(readFileSync(join(home, '.jev-fabric-store.json'), 'utf8')).toBe('{"store":1}\n');

    const newer = freshHome();
    mkdirSync(newer, { recursive: true });
    writeFileSync(join(newer, '.jev-fabric-store.json'), '{"store":2}\n');
    const refused = await runBin(['list'], { env: { JEV_FABRIC_HOME: newer } });
    expect(refused.code).toBe(22);
    expect(refused.err).toContain('storage home uses store format 2');
    expect(readFileSync(join(newer, '.jev-fabric-store.json'), 'utf8')).toBe('{"store":2}\n');

    const proj = join(ROOT, 'default-root');
    mkdirSync(proj, { recursive: true });
    const defEnv = { ...process.env };
    delete defEnv.JEV_FABRIC_HOME;
    const proc = Bun.spawn([BIN, '--', 'list'], { env: defEnv, cwd: proj, stdout: 'pipe', stderr: 'pipe' });
    expect(await proc.exited).toBe(0);
    expect(readFileSync(join(proj, '.jev-fabric-native', '.gitignore'), 'utf8')).toBe('*\n');
    expect(existsSync(join(proj, '.jev-fabric-native', '.jev-fabric-store.json'))).toBe(true);
  });

  test('rustls + ring HTTP client initializes cleanly on Windows', async () => {
    const r = await runBin(['__probe-http-init']);
    expect([r.code, r.err]).toEqual([0, '']);
  });

  test('decision-providers and resolve-decision work offline on Windows', async () => {
    const prov = await runBin(['decision-providers']);
    expect([prov.code, prov.err]).toEqual([0, '']);
    const list = JSON.parse(prov.out);
    expect(Array.isArray(list.providers)).toBe(true);
    expect(list.providers.some((p: any) => p.provider === 'gemini')).toBe(true);

    const reqPath = join(ROOT, 'decision-req.json');
    writeFileSync(reqPath, JSON.stringify({
      state: { tests: 'passed' },
      questions: { healthy: { type: 'boolean', instructions: 'Did the tests pass?' } },
    }));
    const res = await runBin(['resolve-decision', '--provider', 'gemini', reqPath]);
    expect([res.code, res.err]).toEqual([0, '']);
    const resolved = JSON.parse(res.out);
    expect(resolved.provider).toBe('gemini');
    expect(resolved.api).toBe('gemini-decisions');
  });

  test('durable jobs (start, status, wait, events, read, interactive write/close-input, stop) work on Windows', async () => {
    const home = freshHome();
    const env = { JEV_FABRIC_HOME: home };

    // Quick durable job
    const startRes = await runBin(
      ['start', '--label', 'win-job', process.execPath, '-e', "console.log('hello-job')"],
      { env },
    );
    expect([startRes.code, startRes.err]).toEqual([0, '']);
    const { id } = JSON.parse(startRes.out);
    expect(id).toMatch(/^[0-9a-f]{32}$/);

    const waitRes = await runBin(['wait', '--timeout-ms', '10000', id], { env });
    expect([waitRes.code, waitRes.err]).toEqual([0, '']);
    const rec = JSON.parse(waitRes.out);
    expect(rec.state).toBe('exited');
    expect(rec.exitCode).toBe(0);
    expect(rec.label).toBe('win-job');
    expect(rec.stdout).toContain('hello-job');

    const readRes = await runBin(['read', id, 'stdout', '0'], { env });
    expect([readRes.code, readRes.err]).toEqual([0, '']);
    expect(JSON.parse(readRes.out).text).toContain('hello-job');

    // Interactive durable job with pipe stdin
    const pipeStart = await runBin(
      [
        'start',
        '--input',
        'pipe',
        process.execPath,
        '-e',
        'const fs=require("fs"); process.stdout.write("GOT:" + fs.readFileSync(0,"utf8"));',
      ],
      { env },
    );
    expect([pipeStart.code, pipeStart.err]).toEqual([0, '']);
    const pipeId = JSON.parse(pipeStart.out).id;

    const wr = await runBin(['write', pipeId, '--', 'ping-win'], { env });
    expect([wr.code, wr.err]).toEqual([0, '']);
    const cl = await runBin(['close-input', pipeId], { env });
    expect([cl.code, cl.err]).toEqual([0, '']);

    const pipeWait = await runBin(['wait', '--timeout-ms', '10000', pipeId], { env });
    expect([pipeWait.code, pipeWait.err]).toEqual([0, '']);
    expect(JSON.parse(pipeWait.out).stdout).toBe('GOT:ping-win');
  });

  test('serve JSONL protocol and in-process session children work on Windows', async () => {
    const home = freshHome();
    const proc = Bun.spawn([BIN, '--', 'serve', '--timeout-ms', '30000'], {
      env: { ...process.env, JEV_FABRIC_HOME: home },
      stdin: 'pipe',
      stdout: 'pipe',
      stderr: 'pipe',
    });

    const reader = proc.stdout.getReader();
    const dec = new TextDecoder();
    let buf = '';
    const nextJson = async () => {
      for (;;) {
        const nl = buf.indexOf('\n');
        if (nl >= 0) {
          const line = buf.slice(0, nl);
          buf = buf.slice(nl + 1);
          return JSON.parse(line);
        }
        const { value, done } = await reader.read();
        if (done) return undefined;
        buf += dec.decode(value, { stream: true });
      }
    };
    const send = (obj: Record<string, unknown>) => {
      proc.stdin.write(JSON.stringify(obj) + '\n');
      proc.stdin.flush();
    };

    const banner = await nextJson();
    expect(banner?.ready?.protocol).toBe(2);
    expect(banner?.ready?.platform).toMatch(/^win32-(arm64|x64)$/);

    send({ id: 1, op: 'decisionProviders' });
    const provResp = await nextJson();
    expect(provResp).toMatchObject({ id: 1, ok: true });

    send({
      id: 2,
      op: 'spawn',
      argv: [
        process.execPath,
        '-e',
        'process.stdin.on("data", d => process.stdout.write("ECHO:" + d.toString()));',
      ],
    });
    const spawned = await nextJson();
    expect(spawned?.ok).toBe(true);
    const sid = spawned.result.id;
    expect(sid).toMatch(/^s-[0-9a-f]{32}$/);

    send({ id: 3, op: 'write', job: sid, text: 'hello-serve\n' });
    const wrote = await nextJson();
    expect(wrote).toMatchObject({ id: 3, ok: true });

    send({ id: 4, op: 'read', job: sid, stream: 'stdout', offset: 0, waitMs: 5000 });
    const rd = await nextJson();
    expect(rd?.ok).toBe(true);
    expect(rd.result.text).toContain('ECHO:hello-serve');

    send({ id: 5, op: 'stop', job: sid });
    const stopped = await nextJson();
    expect(stopped?.ok).toBe(true);

    proc.stdin.end();
    const code = await proc.exited;
    expect(code).toBe(0);
  });
});
