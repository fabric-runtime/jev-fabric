// Jev drives a browser through a persistent bridge process (examples/browser/).
// Each step the bridge renders the page's guarded candidates as one Jev request
// with speculative operation/target/text questions; this orchestrator makes the
// typed decision and writes the whole validated evaluation back.
//
// Opt-in network demo: each step is one billed Jev call (at most 40 here).
// Node 24+ runs the TypeScript bridge; BROWSER_HARNESS_SDK points at browser-harness-js.
//   bun examples/native/browse.ts
import { Fabric, FabricError } from '../../clients/typescript/jev-fabric.ts'

const bridge = ['/bin/sh', '-c', 'exec "${BROWSE_NODE:-node}" "${BROWSE_BRIDGE:-examples/browser/bridge.ts}"']

interface LineCursor {
  offset: number
  buf: string
}

/** The next complete line from the session child's stdout using long-polling reads. */
async function nextLine(fabric: Fabric, job: string, cursor: LineCursor): Promise<string> {
  const deadline = Date.now() + 30000
  while (true) {
    const end = cursor.buf.indexOf('\n')
    if (end >= 0) {
      const line = cursor.buf.slice(0, end)
      cursor.buf = cursor.buf.slice(end + 1)
      return line
    }
    const left = deadline - Date.now()
    if (left <= 0) throw new FabricError(124, 'bridge produced no line')
    const chunk = await fabric.read(job, 'stdout', { offset: cursor.offset, waitMs: left })
    cursor.offset = chunk.next
    if (chunk.text) cursor.buf += chunk.text
    else if (chunk.eof) throw new FabricError(1, 'bridge closed stdout before producing a line')
  }
}

const stats = { decisions: 0, totalMs: 0, maxMs: 0 }
const shown = (value: unknown) => (value === undefined ? '?' : JSON.stringify(value))

async function play(fabric: Fabric, job: string): Promise<string> {
  const cursor: LineCursor = { offset: 0, buf: '' }
  for (let fuel = 40; fuel > 0; fuel--) {
    let message: Record<string, unknown>
    try {
      const line = await nextLine(fabric, job, cursor)
      message = JSON.parse(line) as Record<string, unknown>
    } catch (e) {
      return e instanceof SyntaxError ? `bridge sent invalid JSON: ${e.message}` : `bridge read failed: ${(e as Error).message}`
    }
    if (message.done !== undefined) return `done ${shown(message.done)}`
    if (message.request === undefined) return `bridge: ${shown(message)}`
    console.log(`  ${shown(message.log)}`)
    const started = performance.now()
    let answer
    try {
      answer = await fabric.jev(message.request as Record<string, unknown>)
    } catch (e) {
      return `Jev failed: ${(e as Error).message}`
    }
    const ms = Math.round(performance.now() - started)
    const action = answer.answers?.operation
    if (typeof action?.choice !== 'string') return 'Jev answer had no operation'
    console.log(`step ${shown(message.step)} -> ${action.choice} confidence=${shown(action.confidence)} ${ms}ms`)
    stats.decisions++
    stats.totalMs += ms
    stats.maxMs = Math.max(stats.maxMs, ms)
    try {
      await fabric.write(job, `${JSON.stringify(answer)}\n`)
    } catch {
      return 'bridge write failed'
    }
  }
  return 'decision fuel exhausted'
}

const fabric = await Fabric.open({ maxEvaluations: 40, maxTokens: 1000000 })
try {
  const child = await fabric.spawn(bridge)
  console.log(await play(fabric, child.id))
  console.log(`jev decisions=${stats.decisions} mean_ms=${Math.floor(stats.totalMs / Math.max(1, stats.decisions))} max_ms=${stats.maxMs}`)
  await fabric.wait(child.id).catch(() => {})
  console.log('bridge exited')
} finally {
  await fabric.close()
}
