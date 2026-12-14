// Offline only. Never print request content, identifiers or raw responses.
import {createInterface} from 'node:readline'
import {createHash} from 'node:crypto'
import * as Codec from '../src/codec/codec.ts'
import {field, type Json} from '../src/codec/json.ts'
import {unwrap} from '../src/codec/result.ts'
import {BYTES_MAX, validateRequest} from '../src/decision/wire.ts'

const encode = (v: Json) => unwrap(Codec.encodeWithLimit(v, BYTES_MAX))
const digest = (s: string) => createHash('sha256').update(s).digest('hex')
function get(v: Json, ...keys: string[]) {
  let item: Json | undefined = v
  for (const key of keys) item = item?.t === 'obj' ? field(item, key) : undefined
  return item
}
function counter(v?: Json) {
  if (v?.t !== 'num') return
  const n = Number(v.lex)
  if (Number.isSafeInteger(n) && n >= 0) return BigInt(n)
}

export class DecisionUsage {
  private requests = new Set<string>()
  private questions = new Set<string>()
  private summary = {requests: 0, repeatedRequests: 0, stateBytes: 0, questionBytes: 0, repeatedQuestionBytes: 0, skipped: 0}
  private totals = new Map<string, {responses: number, unknown: number, input: bigint, output: bigint, cacheReports: number, reads: bigint, writes: bigint}>()

  add(line: string) {
    try {
      const row = unwrap(Codec.readWithLimit(line, BYTES_MAX))
      const op = get(row, 'op')
      const msg = get(row, 'request') ?? get(row, 'result') ?? get(row, 'decisionUsage') ?? row
      if (op && (op.t !== 'str' || !['decide', 'jev'].includes(op.v))) return
      if (get(msg, 'questions')) {
        const req = unwrap(validateRequest(msg))
        const state = encode(field(req, 'state')!)
        const questions = encode(field(req, 'questions')!)
        const key = digest(encode(req))
        const rubric = digest(questions)
        this.summary.requests++
        this.summary.stateBytes += Buffer.byteLength(state)
        this.summary.questionBytes += Buffer.byteLength(questions)
        if (this.requests.has(key)) this.summary.repeatedRequests++
        if (this.questions.has(rubric)) this.summary.repeatedQuestionBytes += Buffer.byteLength(questions)
        this.requests.add(key)
        this.questions.add(rubric)
        return
      }
      const api = get(msg, 'api')
      const name = api?.t === 'str' ? api.v : get(msg, 'answers') && get(msg, 'model') ? 'jev' : ''
      if (!name || !get(msg, 'usage')) {
        if (!get(row, 'ready')) this.summary.skipped++
        return
      }
      if (!/^[a-z0-9-]{1,64}$/.test(name)) {
        this.summary.skipped++
        return
      }
      const t = this.totals.get(name) ?? {responses: 0, unknown: 0, input: 0n, output: 0n, cacheReports: 0, reads: 0n, writes: 0n}
      t.responses++
      const input = counter(get(msg, 'usage', 'input_tokens'))
      const output = counter(get(msg, 'usage', 'output_tokens'))
      if (input === undefined || output === undefined) t.unknown++
      t.input += input ?? 0n
      t.output += output ?? 0n
      const read = counter(name === 'google' ? get(msg, 'raw', 'usageMetadata', 'cachedContentTokenCount')
        : name === 'anthropic' ? get(msg, 'raw', 'usage', 'cache_read_input_tokens')
        : name === 'gemini-decisions' ? get(msg, 'raw', 'usage', 'total_cached_tokens')
        : get(msg, 'raw', 'usage', 'input_tokens_details', 'cached_tokens'))
      const write = name === 'anthropic' ? counter(get(msg, 'raw', 'usage', 'cache_creation_input_tokens')) : undefined
      if (read !== undefined || write !== undefined) t.cacheReports++
      t.reads += read ?? 0n
      t.writes += write ?? 0n
      this.totals.set(name, t)
    } catch {
      this.summary.skipped++
    }
  }

  report() {
    return {...this.summary, byApi: Object.fromEntries(this.totals)}
  }
}

if (import.meta.main) {
  const audit = new DecisionUsage()
  for await (const line of createInterface({input: process.stdin})) if (line.trim()) audit.add(line)
  console.log(JSON.stringify(audit.report(), (_, v) => typeof v === 'bigint' ? String(v) : v, 2))
}
