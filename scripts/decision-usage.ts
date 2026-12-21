// Offline only. Never print request content, identifiers or raw responses.
import {createInterface} from 'node:readline'
import {createHash} from 'node:crypto'

const BYTES_MAX = 16_777_216
const digest = (s: string) => createHash('sha256').update(s).digest('hex')

function isObj(v: unknown): v is Record<string, unknown> {
  return v !== null && typeof v === 'object' && !Array.isArray(v)
}

function get(v: unknown, ...keys: string[]): unknown {
  let item: unknown = v
  for (const key of keys) {
    if (!isObj(item)) return undefined
    item = item[key]
  }
  return item
}

function counter(v: unknown): bigint | undefined {
  if (typeof v !== 'number') return undefined
  if (Number.isSafeInteger(v) && v >= 0) return BigInt(v)
  return undefined
}

export class DecisionUsage {
  private requests = new Set<string>()
  private questions = new Set<string>()
  private summary = {requests: 0, repeatedRequests: 0, stateBytes: 0, questionBytes: 0, repeatedQuestionBytes: 0, skipped: 0}
  private totals = new Map<string, {responses: number; unknown: number; input: bigint; output: bigint; cacheReports: number; reads: bigint; writes: bigint}>()

  add(line: string) {
    try {
      if (Buffer.byteLength(line) > BYTES_MAX) {
        this.summary.skipped++
        return
      }
      const row: unknown = JSON.parse(line)
      const op = get(row, 'op')
      const msg = get(row, 'request') ?? get(row, 'result') ?? get(row, 'decisionUsage') ?? row
      if (op !== undefined && (typeof op !== 'string' || !['decide', 'jev'].includes(op))) return
      if (isObj(msg) && isObj(msg.questions) && 'state' in msg) {
        const state = JSON.stringify(msg.state)
        const questions = JSON.stringify(msg.questions)
        const key = digest(JSON.stringify(msg))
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
      const name = typeof api === 'string' ? api : get(msg, 'answers') !== undefined && get(msg, 'model') !== undefined ? 'jev' : ''
      if (!name || get(msg, 'usage') === undefined) {
        if (get(row, 'ready') === undefined) this.summary.skipped++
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
      const read = counter(
        name === 'google'
          ? get(msg, 'raw', 'usageMetadata', 'cachedContentTokenCount')
          : name === 'anthropic'
            ? get(msg, 'raw', 'usage', 'cache_read_input_tokens')
            : name === 'gemini-decisions'
              ? get(msg, 'raw', 'usage', 'total_cached_tokens')
              : get(msg, 'raw', 'usage', 'input_tokens_details', 'cached_tokens'),
      )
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
  console.log(JSON.stringify(audit.report(), (_, v) => (typeof v === 'bigint' ? String(v) : v), 2))
}
