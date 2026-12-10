// Ported from native/tests/decision-config.test.ts and decision-config.bend:
// the same cases, driving src/decision/config.ts in process.
import {expect, test} from 'bun:test'
import * as Codec from '../codec/codec.ts'
import * as C from './config.ts'

// The fixture's output: providers JSON, a settings object, or "error:code:message".
function run(args: string[]): string {
  if (args[0] === 'providers') {
    const r = Codec.encode(C.providers())
    if (!r.ok) throw new Error(r.error.message)
    return r.value
  }
  const [text, provider, model, endpoint, account] = args as [string, string, string, string, string]
  const v = Codec.readWithLimit(text, 16777216)
  const r = v.ok ? C.resolve(v.value, provider, model, endpoint, account) : v
  if (!r.ok) return `error:${r.error.code}:${r.error.message}`
  const s = r.value
  return JSON.stringify({provider: s.provider, api: s.api, endpoint: s.endpoint, model: s.model, key_env: s.keyEnv, auth: s.auth, allow_local: s.allowLocal})
}
function config(request: object | string = {}, provider = '', model = '', endpoint = '', account = ''): any {
  const out = run([typeof request === 'string' ? request : JSON.stringify(request), provider, model, endpoint, account]);
  return out.startsWith('error:') ? out : JSON.parse(out);
}
const account = '0123456789abcdef0123456789abcdef';

test('canonical presets, verified defaults and pure 15-provider discovery', () => {
  const providers = JSON.parse(run(['providers']));
  expect(providers).toHaveLength(15);
  expect(new Set(providers.map((p: any) => p.provider)).size).toBe(15);
  expect(providers.some((p: any) => p.provider === 'vercel-ai-gateway')).toBe(false);
  expect(providers.some((p: any) => p.provider === 'gemini-decisions')).toBe(false);
  for (const p of providers) {
    expect(Object.keys(p).sort()).toEqual(['api', 'credentialEnv', 'defaultModel', 'endpoint', 'generated', 'imageSupport', 'provider'].sort());
    expect(['supported', 'model-dependent', 'unsupported']).toContain(p.imageSupport);
    expect(typeof p.generated).toBe('boolean');
    if (p.provider === 'custom') continue;
    const settings = config({ allowLocal: true, allowGenerated: true }, p.provider, '', '', account);
    expect(settings.api).toBe(p.api);
    expect(settings.model).toBe(p.defaultModel);
    expect(settings.key_env).toBe(p.credentialEnv);
  }
  expect(config()).toMatchObject({ provider: 'typesafe', model: 'jev-latest', auth: 'bearer' });
  expect(config({}, 'openrouter').endpoint).toBe('https://openrouter.ai/api/v1/systemone');
  expect(config({}, 'vercel-evaluate').endpoint).toBe('https://ai-gateway.vercel.sh/v1/evaluate');
  expect(config({}, 'vercel-decisions').model).toBe('openai/gpt-6-luna-decisions');
  expect(config({}, 'openai').model).toBe('gpt-6-luna');
  expect(config({}, 'gemini')).toMatchObject({
    provider: 'gemini',
    api: 'gemini-decisions',
    endpoint: 'https://generativelanguage.googleapis.com/v1beta/decisions',
    model: 'gemini-decision-1',
    key_env: 'GEMINI_API_KEY',
    auth: 'google',
  });
  expect(providers.find((p: any) => p.provider === 'gemini')).toMatchObject({ imageSupport: 'supported', generated: false });
  expect(config({ provider: 'gemini-decisions' }).provider).toBe('gemini');
  expect(config({ provider: 'google-decisions' }).provider).toBe('gemini');
  expect(config({}, 'opencode').model).toBe('jev-1.13');
  expect(config({}, 'openrouter').model).toBe('~typesafe/jev-latest');
  expect(config({}, 'subq')).toMatchObject({ api: 'system-one', endpoint: 'https://api.subq.ai/v1/systemone', model: 'subq-snap-preview', key_env: 'SUBQ_API_KEY', auth: 'bearer' });
  expect(providers.find((p: any) => p.provider === 'subq').imageSupport).toBe('supported');
  expect(providers.find((p: any) => p.provider === 'typesafe').imageSupport).toBe('supported');
  expect(config({ images: [{ data: 'AA==', mimeType: 'image/png' }] }, 'subq').provider).toBe('subq');
  expect(config({ allowLocal: true }, 'llama.cpp').endpoint).toBe('http://127.0.0.1:8080');
  expect(config({ allowLocal: true }, 'llama-system-one').endpoint).toBe('http://127.0.0.1:8080/v1/systemone');
  expect(config({ provider: 'vercel-ai-gateway' }).provider).toBe('vercel');
  expect(config({ allowGenerated: true }, 'anthropic')).toMatchObject({ auth: 'anthropic', model: 'claude-haiku-4-5-20251001' });
  expect(config({ allowGenerated: true }, 'google', 'gemini-test')).toMatchObject({ auth: 'google', endpoint: 'https://generativelanguage.googleapis.com/v1beta/models/gemini-test:generateContent' });
});

test('request/env precedence, explicit custom and overridable model IDs', () => {
  expect(config({ model: 'request' }, '', 'env').model).toBe('request');
  expect(config({}, '', 'env').model).toBe('env');
  expect(config({ endpoint: 'https://example.com/request' }, '', '', 'https://example.com/env').endpoint).toBe('https://example.com/request');
  expect(config({}, '', '', 'https://example.com/env').endpoint).toBe('https://example.com/env');
  expect(config({ provider: 'anthropic', model: 'deployment-specific-model', allowGenerated: true }).model).toBe('deployment-specific-model');
  expect(config({ provider: 'custom', api: 'openai-decisions', endpoint: 'https://example.com/v1/decisions', model: 'example' })).toMatchObject({ key_env: 'DECISION_API_KEY', auth: 'bearer' });
  expect(config({ provider: 'custom', api: 'system-one' }, '', 'env-model', 'https://example.com')).toMatch(/^error:/);
});

test('model names count Unicode scalars without using the HTTP header character policy', () => {
  const model = '😀'.repeat(256);
  expect(config({ model }).model).toBe(model);
  expect(config({}, '', model).model).toBe(model);
  for (const invalid of [model + '😀', 'line\nfeed', 'bad\u007fmodel']) {
    expect(config({ model: invalid })).toMatch(/^error:/);
  }
});

test('invalid config fails purely rather than falling back or discarding capability fields', () => {
  const invalid = [
    [], { provider: 'custom' }, { provider: 'nope' }, { provider: 'anthropropic' },
    { api: 'openai-decisions' }, { api: 'bogus' }, { provider: null }, { model: '' }, { endpoint: '' },
    { allowLocal: 1 }, { allowGenerated: 'true' }, { provider: 'llama.cpp' }, { provider: 'llama-system-one' },
    { provider: 'anthropic' }, { provider: 'google' }, { provider: 'cloudflare-workers-ai' },
    { provider: 'openrouter', model: 'vision-model', images: ['x'] }, { provider: 'opencode', images: ['x'] },
    { provider: 'vercel-decisions', images: ['x'] }, { provider: 'vercel-evaluate', images: ['x'] },
    { provider: 'llama.cpp', allowLocal: true, images: ['x'] }, { images: null }, { temperature: 0.5 },
    { provider: 'llama.cpp', allowLocal: true, temperature: '0.5' }, { provider: 'subq', providerOptions: {} },
    { provider: 'vercel-evaluate', providerOptions: [] },
    { provider: 'anthropic', allowGenerated: true, temperature: 0.5 },
    { endpoint: 'http://example.com', allowLocal: true },
    { provider: 'custom', api: 'openai-decisions', endpoint: 'https://AI-GATEWAY.VERCEL.SH/v1/decisions', model: 'vision', images: ['x'] },
    { provider: 'gemini', providerOptions: {} },
    { provider: 'gemini', temperature: 0.5 },
    { provider: 'openai', media: [{ type: 'audio', uri: 'https://example.com/a.wav', mimeType: 'audio/wav' }] },
    { provider: 'typesafe', media: [{ type: 'document', data: 'AA==', mimeType: 'application/pdf' }] },
    { provider: 'openrouter', media: [{ type: 'image', data: 'AA==', mimeType: 'image/png' }] },
    { provider: 'gemini', questions: { q: { type: 'boolean', instructions: 'x', images: [{ data: 'AA==', mimeType: 'image/png' }] } } },
    { provider: 'vercel-decisions', questions: { q: { type: 'boolean', instructions: 'x', images: [{ data: 'AA==', mimeType: 'image/png' }] } } },
    '{"provider":"typesafe","provider":"openai"}',
  ];
  for (const input of invalid) expect(config(input), JSON.stringify(input)).toMatch(/^error:/);
});

test('implemented image and optional-field capabilities are accepted', () => {
  const valid = [
    { images: [] }, { provider: 'openai', images: ['x'] }, { images: ['x'] }, { providerOptions: { longContext: true } },
    { provider: 'anthropic', allowGenerated: true, images: ['x'], providerOptions: {} },
    { provider: 'google', allowGenerated: true, images: ['x'], providerOptions: {} },
    { provider: 'llama-system-one', allowLocal: true, images: ['x'] },
    { provider: 'llama.cpp', allowLocal: true, temperature: 0.5 },
    { provider: 'openrouter', providerOptions: {} }, { provider: 'vercel-evaluate', providerOptions: {} },
    { provider: 'openai', providerOptions: { safety_identifier: 'test' } },
    { provider: 'openai', media: [{ type: 'image', uri: 'https://example.com/a.png', mimeType: 'image/png' }] },
    { provider: 'openai', questions: { q: { type: 'boolean', instructions: 'x', images: [{ data: 'AA==', mimeType: 'image/png' }] } } },
    { provider: 'gemini', images: ['x'] },
    { provider: 'gemini', media: [{ type: 'audio', uri: 'https://example.com/a.wav', mimeType: 'audio/wav' }] },
    { endpoint: 'http://127.0.0.1:8080/path', allowLocal: true },
  ];
  for (const input of valid) expect(typeof config(input), JSON.stringify(input)).toBe('object');
});

test('Cloudflare wrapper compatibility, direct Clef aliases, account guard and model-specific images', () => {
  expect(config({}, 'cloudflare-workers-ai', '', '', account)).toMatchObject({ model: 'typesafe/jev', endpoint: `https://api.cloudflare.com/client/v4/accounts/${account}/ai/run` });
  for (const model of ['clef', 'clef-flash', '@cf/cloudflare/clef', '@cf/cloudflare/clef-flash']) {
    const canonical = model.split('/').at(-1);
    expect(config({ model, images: ['x'] }, 'cloudflare-workers-ai', '', '', account)).toMatchObject({ model: canonical, endpoint: `https://api.cloudflare.com/client/v4/accounts/${account}/ai/run/@cf/cloudflare/${canonical}` });
  }
  expect(config({}, 'cloudflare-workers-ai', '', '', 'foo/path')).toMatch(/^error:/);
  expect(config({}, 'cloudflare-workers-ai', '', 'https://example.com/cloudflare').endpoint).toBe('https://example.com/cloudflare');
  for (const model of ['typesafe/jev', 'unknown']) {
    expect(config({ provider: 'custom', api: 'cloudflare', endpoint: 'https://example.com', model, images: ['x'] })).toMatch(/^error:/);
  }
});
