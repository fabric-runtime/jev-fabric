// Top-level CLI surface: version, help, capabilities, the `--` spelling,
// unknown commands, `run` argument errors and `update`.
import { afterAll, describe, expect, test } from 'bun:test';
import { mkdirSync, readFileSync } from 'node:fs';
import { join } from 'node:path';
import { FEATURES, Fixture, JOB_USAGE, expectOut, run, script, vary } from './harness.ts';

const fx = new Fixture('cli');
afterAll(() => fx.cleanup());

describe.concurrent('cli', () => {
  test('capabilities is one JSON line: version, protocol 2, store 1, platform, features', async () => {
    const s = fx.store();
    const r = await s.run(['capabilities']);
    expect(r.code, r.err).toBe(0);
    expect(r.err).toBe('');
    expectOut(r.out, [{
      version: vary.text(/^\d+\.\d+\.\d+-native$/),
      protocol: 2,
      store: 1,
      platform: vary.text(/^(darwin|linux|win32)-(arm64|x64)$/),
      features: vary.where('the 0.8.1 features, in order, then only additions',
        v => Array.isArray(v) && FEATURES.every((f, i) => v[i] === f)),
    }]);
    const caps = JSON.parse(r.out);
    expect(caps.platform).toBe(`${process.platform}-${process.arch === 'arm64' ? 'arm64' : 'x64'}`);
    // capabilities never touches the store.
    expect(await Bun.file(join(s.home, '.jev-fabric-store.json')).exists()).toBe(false);
    const extra = await s.run(['capabilities', 'x']);
    expect([extra.code, extra.out, extra.err]).toEqual([2, '', `${JOB_USAGE}\n`]);
  });

  test('--version prints the capabilities version on one line and touches no store', async () => {
    const s = fx.store();
    const caps = JSON.parse((await s.run(['capabilities'])).out);
    const r = await s.run(['--version']);
    expect(r.code).toBe(0);
    expect(r.err).toBe('');
    const match = /^(\S+)( \([^\n]+\))?\n$/.exec(r.out);
    expect(match?.[1]).toBe(caps.version);
    const extra = await s.run(['--version', 'x']);
    expect([extra.code, extra.out, extra.err]).toEqual([2, '', `${JOB_USAGE}\n`]);
  });

  test('--help lists every verb and the timer configuration, exit 0', async () => {
    const s = fx.store();
    const r = await s.run(['--help']);
    expect(r.code).toBe(0);
    for (const verb of ['exec', 'validate', 'jev', 'decide', 'validate-decision', 'resolve-decision',
      'decision-providers', 'start', 'status', 'list', 'events', 'follow', 'watch', 'wait', 'stop', 'serve',
      'capabilities', 'update', '--timeout-ms', '--label', '--cwd', '--stdin',
      'JEV_FABRIC_TIMEOUT_MS', 'JEV_FABRIC_JEV_TIMEOUT_MS', 'JEV_FABRIC_WAIT_MS', 'JEV_FABRIC_WATCH_MS']) {
      expect(r.out, verb).toContain(verb);
    }
    // A malformed timer environment does not break help.
    expect((await s.run(['--help'], { env: { JEV_FABRIC_TIMEOUT_MS: 'invalid' } })).code).toBe(0);
  });

  test("'jev-fabric -- <command>' and 'jev-fabric <command>' are the same call", async () => {
    const s = fx.store();
    const commands = [
      ['--version'],
      ['capabilities'],
      ['exec', '2000', '/bin/echo', '--', 'a', '--', 'b'],
      ['exec', '--timeout-ms', '2000', '--', '/bin/echo', '--timeout-ms'],
      ['status', '../escape'],
      ['no-such-command'],
      ['list'],
    ];
    for (const args of commands) {
      const dashed = await s.run(args);
      const bare = await s.run(args, { bare: true });
      expect({ ...bare, ms: 0 }, args.join(' ')).toEqual({ ...dashed, ms: 0 });
    }
    expectOut((await s.run(['exec', '2000', '/bin/echo', '--', 'a', '--', 'b'])).out, [{
      schemaVersion: 1, state: 'exited', exitCode: 0, timedOut: false, cancelled: false,
      stdout: '-- a -- b\n', stderr: '', truncated: { stdout: false, stderr: false },
    }]);
    // A durable job started either way runs the same literal argv through its worker.
    for (const bare of [false, true]) {
      const r = await s.run(['start', '/bin/echo', '--', 'job'], { bare });
      const { id } = JSON.parse(r.out);
      s.started.add(id);
      expect((await s.json(['wait', id], { bare })).stdout).toBe('-- job\n');
    }
  });

  test('an unknown command is a usage error (2); no command at all prints help (0)', async () => {
    const s = fx.store();
    expect(await s.run(['no-such-command'])).toMatchObject({ code: 2, out: '', err: `${JOB_USAGE}\n` });
    const help = await s.run(['--help']);
    for (const bare of [false, true]) {
      expect(await s.run([], { bare })).toMatchObject({ code: 0, out: help.out, err: '' });
    }
  });

  test('run is cleanly removed in the native Rust binary with exit 2 pointing to serve clients', async () => {
    const s = fx.store();
    for (const args of [['run'], ['run', 'examples/native/pipeline.ts'], ['run', '--timeout-ms', '1000', 'x.ts']]) {
      const r = await s.run(args);
      expect(r.code).toBe(2);
      expect(r.out).toBe('');
      expect(r.err).toContain('run has been removed');
      expect(r.err).toContain('serve');
    }
  });

  test('update shows and runs the curl installer, relaying its output and exit status', async () => {
    const bin = join(fx.root, 'update-bin');
    const record = join(fx.root, 'update-curl-args');
    mkdirSync(bin, { recursive: true });
    script(join(bin, 'curl'),
      `printf '%s\\n' "$@" > '${record}'`,
      `printf '%s\\n' 'echo "installed $FAKE_RELEASE"' 'echo "installer note" >&2' 'exit "$FAKE_EXIT"'`);
    const command = 'curl -fsSL https://raw.githubusercontent.com/fabric-runtime/jev-fabric/main/install.sh | sh';
    const env = { PATH: `${bin}:/usr/bin:/bin`, FAKE_RELEASE: 'v9.9.9', FAKE_EXIT: '0' };
    const ok = await run(['update'], { env });
    expect(ok).toMatchObject({ code: 0, out: 'installed v9.9.9\n', err: `${command}\ninstaller note\n` });
    expect(readFileSync(record, 'utf8')).toBe('-fsSL\nhttps://raw.githubusercontent.com/fabric-runtime/jev-fabric/main/install.sh\n');
    const failed = await run(['update'], { env: { ...env, FAKE_EXIT: '3' } });
    expect(failed).toMatchObject({ code: 3, out: 'installed v9.9.9\n' });
    const extra = await run(['update', 'now'], { env });
    expect(extra.code).toBe(2);
    expect(extra.out).toBe('');
  });
});
