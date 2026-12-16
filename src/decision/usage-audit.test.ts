import {test, expect} from 'bun:test'
import {DecisionUsage} from '../../scripts/decision-usage.ts'

test('repeated rubric versus exact repeat preserves numeric lexemes and ignores serve IDs', () => {
  const audit = new DecisionUsage()
  for (const n of ['9007199254740992', '9007199254740993', '9007199254740992'])
    audit.add('{"op":"decide","id":'+n+',"request":{"provider":"gemini","state":{"x":'+n+'},"questions":{"q":{"type":"boolean","instructions":"SECRET"}}}}')
  const r = audit.report()
  expect(r.requests).toBe(3)
  expect(r.repeatedRequests).toBe(1)
  expect(r.repeatedQuestionBytes).toBe(2 * r.questionBytes / 3)
  expect(JSON.stringify(r)).not.toContain('SECRET')
})

test('usage reflects provider totals, never adds cached tokens twice', () => {
  const audit = new DecisionUsage()
  for (const [api, raw] of [['gemini-decisions', {usage:{total_cached_tokens:0}}], ['anthropic', {usage:{cache_read_input_tokens:12,cache_creation_input_tokens:3}}], ['google', {usageMetadata:{cachedContentTokenCount:9}}], ['openai-decisions', {usage:{input_tokens_details:{cached_tokens:8}}}]])
    audit.add(JSON.stringify({result:{api, raw, usage:{input_tokens:20,output_tokens:0}}}))
  audit.add('{"api":"gemini-decisions","usage":{"input_tokens":null}}')
  audit.add('oops')
  const r = audit.report()
  expect(r.skipped).toBe(1)
  expect(r.byApi['gemini-decisions']).toMatchObject({input:20n,unknown:1,cacheReports:1})
  expect(r.byApi.anthropic).toMatchObject({input:20n,reads:12n,writes:3n})
  expect(r.byApi.google?.reads).toBe(9n)
  expect(r.byApi['openai-decisions']?.reads).toBe(8n)
})

test('Reflex gate log rows expose token counts without commands or earlier rows being billed', () => {
  const audit = new DecisionUsage()
  audit.add('{"command":"SECRET","jevMs":103}')
  audit.add('{"command":"SECRET","decisionUsage":{"api":"gemini-decisions","model":"gemini-decision-2","usage":{"input_tokens":321,"output_tokens":0}}}')
  expect(audit.report().byApi['gemini-decisions']).toMatchObject({responses:1, input:321n, output:0n, unknown:0, cacheReports:0})
  expect(audit.report().skipped).toBe(1)
})

test('legacy Jev request and reply use the same report without assuming a gateway', () => {
  const audit = new DecisionUsage()
  audit.add('{"op":"jev","request":{"state":"x","questions":{"ok":{"type":"noul","instructions":"ok?"}}}}')
  audit.add('{"ok":true,"result":{"model":"jev-test","answers":{},"usage":{"input_tokens":4,"output_tokens":2}}}')
  expect(audit.report().requests).toBe(1)
  expect(audit.report().byApi.jev).toMatchObject({input:4n,output:2n})
})
