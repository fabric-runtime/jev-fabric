// Vertical-slice conformance tests for the native Rust `jev-fabric` binary:
// verifies CLI surface (including `run` removal), store format/adoption/refusal,
// `.gitignore` on default root, `validate`, `list`, `update`, and TLS init.
// `test/conformance/exec.test.ts` covers the full `exec` contract separately.
import { afterAll, describe, expect, test } from 'bun:test';
import { existsSync, mkdirSync, readFileSync, readdirSync, statSync, writeFileSync } from 'node:fs';
import { join } from 'node:path';
import { FEATURES, Fixture, JOB_USAGE, expectOut, run, script, vary } from '../conformance/harness.ts';

const fx = new Fixture('rust-vertical');
afterAll(() => fx.cleanup());

const marker = (dir: string) => join(dir, '.jev-fabric-store.json');
const MARKER = '{"store":1}\n';
const NEWER = (n: number) =>
  `storage home uses store format ${n}; this jev-fabric supports store format 1 (upgrade jev-fabric to use it)\n`;

describe.concurrent('rust vertical slice', () => {
  test('capabilities, --version, --help, bare spelling, and unknown command', async () => {
    const s = fx.store();
    const capsRes = await s.run(['capabilities']);
    expect([capsRes.code, capsRes.err]).toEqual([0, '']);
    expectOut(capsRes.out, [{
      version: vary.text(/^\d+\.\d+\.\d+-native$/),
      protocol: 2,
      store: 1,
      platform: vary.text(/^(darwin|linux|win32)-(arm64|x64)$/),
      features: vary.where('0.8.1 features in order, then additions',
        (v) => Array.isArray(v) && FEATURES.every((f, i) => v[i] === f)),
    }]);
    const caps = JSON.parse(capsRes.out);
    expect(caps.platform).toBe(`${process.platform}-${process.arch === 'arm64' ? 'arm64' : 'x64'}`);
    expect(existsSync(marker(s.home))).toBe(false);

    const ver = await s.run(['--version']);
    expect(ver.code).toBe(0);
    expect(ver.out).toMatch(new RegExp(`^${caps.version} \\(Rust [^)]+\\)\\n$`));

    const bareVer = await s.run(['--version'], { bare: true });
    expect({ ...bareVer, ms: 0 }).toEqual({ ...ver, ms: 0 });

    const help = await s.run(['--help']);
    expect(help.code).toBe(0);
    expect(help.out).toContain('jev-fabric native (Rust)');
    expect(help.out).toContain('exec [--timeout-ms N]');
    expect(await s.run([], { bare: true })).toMatchObject({ code: 0, out: help.out, err: '' });

    expect(await s.run(['no-such-command'])).toMatchObject({ code: 2, out: '', err: `${JOB_USAGE}\n` });
  });

  test('run is cleanly removed with exit 2 pointing to serve clients', async () => {
    const s = fx.store();
    const r = await s.run(['run', 'examples/native/pipeline.ts']);
    expect(r.code).toBe(2);
    expect(r.out).toBe('');
    expect(r.err).toContain('run has been removed in the native Rust binary');
    expect(r.err).toContain('serve');
  });

  test('validate checks strict JSON and Jev wire contract', async () => {
    const s = fx.store();
    const ok = await s.run(['validate', 'examples/native/request.json']);
    expect([ok.code, ok.err]).toEqual([0, '']);
    expect(JSON.parse(ok.out)).toHaveProperty('questions');

    const dup = join(fx.root, 'dup.json');
    writeFileSync(dup, '{"state":{},"questions":{"q":{"type":"noul","instructions":"x"}},"state":{}}');
    const bad = await s.run(['validate', dup]);
    expect(bad.code).toBe(22);
    expect(bad.err).toContain('duplicate JSON key');
  });

  test('store format: creates marker, leaves unmarked read-only home untouched, refuses newer/unreadable', async () => {
    // Fresh home created by list gets {"store":1}
    const fresh = fx.store();
    expectOut(await fresh.ok(['list']), [{ jobs: [], truncated: false }]);
    expect(readFileSync(marker(fresh.home), 'utf8')).toBe(MARKER);
    expect(statSync(marker(fresh.home)).mode & 0o777).toBe(0o600);
    expect(statSync(fresh.home).mode & 0o777).toBe(0o700);
    expect(readdirSync(fresh.home)).toEqual(['.jev-fabric-store.json']);

    // Existing unmarked home is NOT modified by read-only `list`
    const existing = fx.store();
    mkdirSync(existing.home, { mode: 0o700 });
    expectOut(await existing.ok(['list']), [{ jobs: [], truncated: false }]);
    expect(existsSync(marker(existing.home))).toBe(false);

    // Newer store format refused (22) and untouched
    const newer = fx.store();
    mkdirSync(newer.home, { mode: 0o700 });
    const newerContent = '{"store":2,"note":"future"}\n';
    writeFileSync(marker(newer.home), newerContent, { mode: 0o600 });
    const refused = await newer.run(['list']);
    expect([refused.code, refused.out, refused.err]).toEqual([22, '', NEWER(2)]);
    expect(readFileSync(marker(newer.home), 'utf8')).toBe(newerContent);
    expect((await newer.run(['exec', '/bin/echo'])).code).toBe(0);

    // Unreadable marker refused (22) and untouched
    for (const content of ['not json', '{"store":"1"}', '{}', '{"store":0}', '{"store":1.0}']) {
      const bad = fx.store();
      mkdirSync(bad.home, { mode: 0o700 });
      writeFileSync(marker(bad.home), content, { mode: 0o600 });
      const r = await bad.run(['list']);
      expect(r.code).toBe(22);
      expect(r.err).toBe('storage home marker .jev-fabric-store.json is not readable by this jev-fabric\n');
      expect(readFileSync(marker(bad.home), 'utf8')).toBe(content);
    }
  });

  test('default .jev-fabric-native root creates private .gitignore and format marker', async () => {
    const cwd = join(fx.root, 'fresh-project');
    mkdirSync(cwd);
    const env = { PATH: `${fx.guard}:/usr/bin:/bin` };
    expectOut((await run(['list'], { env, cwd })).out, [{ jobs: [], truncated: false }]);
    const store = join(cwd, '.jev-fabric-native');
    expect(statSync(store).mode & 0o777).toBe(0o700);
    expect(readFileSync(join(store, '.gitignore'), 'utf8')).toBe('*\n');
    expect(statSync(join(store, '.gitignore')).mode & 0o777).toBe(0o600);
    expect(readFileSync(marker(store), 'utf8')).toBe(MARKER);
  });

  test('update shows and runs the curl installer', async () => {
    const bin = join(fx.root, 'update-bin');
    const record = join(fx.root, 'update-curl-args');
    mkdirSync(bin, { recursive: true });
    script(
      join(bin, 'curl'),
      `printf '%s\\n' "$@" > '${record}'`,
      `printf '%s\\n' 'echo "installed $FAKE_RELEASE"' 'echo "installer note" >&2' 'exit "$FAKE_EXIT"'`,
    );
    const command = 'curl -fsSL https://raw.githubusercontent.com/fabric-runtime/jev-fabric/main/install.sh | sh';
    const env = { PATH: `${bin}:/usr/bin:/bin`, FAKE_RELEASE: 'v9.9.9', FAKE_EXIT: '0' };
    const ok = await run(['update'], { env });
    expect(ok).toMatchObject({ code: 0, out: 'installed v9.9.9\n', err: `${command}\ninstaller note\n` });
    expect(readFileSync(record, 'utf8')).toBe(
      '-fsSL\nhttps://raw.githubusercontent.com/fabric-runtime/jev-fabric/main/install.sh\n',
    );
  });

  test('rustls + ring HTTP client initializes cleanly', async () => {
    const s = fx.store();
    const r = await s.run(['__probe-http-init']);
    expect([r.code, r.err]).toEqual([0, '']);
  });
});
