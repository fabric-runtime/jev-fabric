// Wikirace: follow article links from a start page to a target page. Jev choice
// supports up to 255 options, so larger link sets run as a tournament: one
// choice per chunk of 255, then a final choice among the chunk winners.
//
// Opt-in network demo: reads Wikipedia with curl + jq and makes billed Jev calls
// (at most 120). Usage: bun examples/native/wikirace.ts <from> <to>
import { Fabric, FabricError } from '../../clients/typescript/jev-fabric.ts'

const FETCH = [
  'set -eu',
  "curl -fsS --max-time 15 --get https://en.wikipedia.org/w/api.php -A 'jev-fabric-wikirace-demo/0.1' " +
    '--data-urlencode action=parse --data-urlencode format=json --data-urlencode formatversion=2 ' +
    '--data-urlencode prop=links --data-urlencode redirects=1 --data-urlencode "page=$1" ' +
    "| jq -r '[.parse.links[] | select(.ns == 0 and .exists) | .title] | unique | .[]'",
].join('\n')

/** The article's existing main-namespace links, through a bounded exec receipt. */
async function links(fabric: Fabric, title: string): Promise<string[]> {
  const r = await fabric.exec(['/bin/sh', '-c', FETCH, 'sh', title], { timeoutMs: 20000 })
  if (r.exitCode !== 0 || r.timedOut || r.cancelled || r.truncated.stdout || r.truncated.stderr) {
    throw new FabricError(r.exitCode ?? 1, 'link fetch failed')
  }
  return r.stdout.split('\n').filter((line) => line !== '')
}

const shown = (value: unknown) => (value === undefined ? '?' : JSON.stringify(value))

async function ask(fabric: Fabric, target: string, context: string, options: string[]): Promise<string> {
  const started = performance.now()
  const value = await fabric.jev({
    state: context,
    questions: {
      next: {
        type: 'choice',
        instructions: `Which of these Wikipedia links is most likely to reach the article "${target}" in the fewest further clicks? Pick the target itself if present; otherwise prefer a closely related or broad hub article.`,
        criteria: Object.fromEntries(options.map((title) => [title, null])),
      },
    },
  })
  const next = value.answers?.next
  console.log(`    jev: ${shown(next?.choice)} of ${options.length} (confidence ${shown(next?.confidence)}, ${Math.round(performance.now() - started)}ms)`)
  if (next === undefined) throw new FabricError(22, 'Jev answer had no choice')
  if (typeof next.choice !== 'string') throw new FabricError(22, 'Jev choice was not text')
  return next.choice
}

async function choose(fabric: Fabric, target: string, context: string, options: string[]): Promise<string> {
  const winners: string[] = []
  for (let i = 0; i < options.length; i += 255) winners.push(await ask(fabric, target, context, options.slice(i, i + 255)))
  return winners.length === 1 ? winners[0]! : ask(fabric, target, context, winners)
}

async function race(fabric: Fabric, target: string, path: string[]): Promise<string> {
  for (let clicks = 12; clicks > 0; clicks--) {
    const current = path[path.length - 1]!
    let titles: string[]
    try {
      titles = await links(fabric, current)
    } catch (e) {
      return `could not read "${current}": ${(e as Error).message}`
    }
    if (titles.includes(target)) {
      path.push(target)
      return 'reached'
    }
    const options = titles.filter((title) => !path.includes(title))
    if (!options.length) return 'dead end: every link was already visited'
    console.log(`  ${current}: ${options.length} unvisited links`)
    const context = `Wikipedia race. Target article: "${target}". Current article: "${current}". Path so far: ${path.join(' -> ')}.`
    try {
      path.push(await choose(fabric, target, context, options))
    } catch (e) {
      return `stopped: ${(e as Error).message}`
    }
  }
  return 'click limit reached'
}

const [source, target] = process.argv.slice(2)
if (source === undefined || target === undefined) {
  console.error('usage: bun examples/native/wikirace.ts <start article> <target article>')
  process.exit(2)
}
const fabric = await Fabric.open({ maxEvaluations: 120, maxTokens: 2000000 })
try {
  const started = performance.now()
  console.log(`race: ${source} -> ${target}`)
  const path = [source]
  const outcome = await race(fabric, target, path)
  console.log(`${outcome} in ${path.length - 1} clicks, ${Math.round(performance.now() - started)}ms`)
  console.log(path.join(' -> '))
} finally {
  await fabric.close()
}
