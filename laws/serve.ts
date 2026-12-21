// serve (crates/jev-core/src/serve.rs and crates/jev-fabric/src/jev.rs):
// every accepted request is answered exactly once, and before the session
// exits; no request is answered twice; nothing is accepted once the session
// is ending; a connection runs at most 16 session children and queues at most
// 64 requests per child; the one Jev client is held by one evaluation at a
// time, in arrival order, so a session has one budget; ids are echoed
// verbatim; argv is bounded; and no CLI child or session child is given more
// time than the session has left less the receipt grace; and every child's
// process group is reaped at most once, a child leaves supervision only once
// its group is reaped, and no child survives the session's conclusion. Each
// rule is held to the real Rust code.

import {bool, forall, fun, min, nat, oneOf, rule, when} from 'gdp-wired'
import type {Agreement, Entry} from './kit.ts'
import {mapsHold, rand} from './kit.ts'
import {rustCall} from './rust-oracle.ts'

const G = 2000
const CHILDREN_MAX = 16
const PENDING_MAX = 64
const ARGV_MAX = 57
const CONTROL_MAX = 15000

const KINDS = ['line', 'answer', 'spawn', 'launch', 'reap', 'finish', 'exit', 'queue', 'fed', 'end', 'settle'] as const
type Kind = (typeof KINDS)[number]
type HubBugs = {twice?: boolean; overChildren?: boolean; overPending?: boolean; early?: boolean; late?: boolean; reapTwice?: boolean; orphan?: boolean}

const hubRule = (bug: HubBugs = {}) =>
  rule('serve hub')
    .inputs({kind: oneOf(...KINDS), c: nat})
    .state({open: 0, accepted: 0, answered: 0, running: 0, ending: bool.from(false), concluded: bool.from(false)})
    .maps({Live: 0, Run: 0, Pending: 0, Listed: 0, Reaps: 0})
    .flags(({kind, c, open, running, ending, Live, Run, Pending, Listed, Reaps}) => ({
      accepting: kind.is('line').and(bug.late ? ending.or(ending.not()) : ending.not()),
      answering: kind.is('answer').and(bug.twice ? open.atLeast(0) : open.gt(0)),
      spawning: kind.is('spawn').and(ending.not()).and(Live.at(c).eq(0)).and(Run.at(c).eq(0)).and(bug.overChildren ? running.atLeast(0) : running.lt(CHILDREN_MAX)),
      launching: kind.is('launch').and(Live.at(c).eq(1)).and(Listed.at(c).eq(0)).and(Reaps.at(c).eq(0)),
      reaping: kind.is('reap').and(bug.reapTwice ? Listed.at(c).eq(1).or(Reaps.at(c).eq(1)) : Listed.at(c).eq(1)),
      finishing: kind.is('finish').or(kind.is('exit').and(bug.orphan ? Listed.at(c).atLeast(0) : Listed.at(c).eq(0))).and(Run.at(c).gt(0)),
      exiting: kind.is('exit').and(bug.orphan ? Listed.at(c).atLeast(0) : Listed.at(c).eq(0)),
      queueing: kind.is('queue').and(bug.overPending ? Pending.at(c).atMost(PENDING_MAX) : Pending.at(c).lt(PENDING_MAX)),
      feeding: kind.is('fed').and(Pending.at(c).gt(0)),
      settling: kind.is('settle').and(ending).and(bug.early ? open.atLeast(0) : open.eq(0)).and(Live.sum().eq(0)).and(Pending.sum().eq(0)),
    }))
    .step(({kind, c, open, accepted, answered, running, ending, concluded, Live, Run, Pending, Listed, Reaps, accepting, answering, spawning, launching, reaping, finishing, exiting, queueing, feeding, settling}) => ({
      open: when(accepting, open.plus(1), when(answering, open.minus(1), open)),
      accepted: when(accepting, accepted.plus(1), accepted),
      answered: when(answering, answered.plus(1), answered),
      running: when(spawning, running.plus(1), when(finishing, running.minus(1), running)),
      ending: ending.or(kind.is('end')),
      concluded: concluded.or(settling),
      Live: Live.set(c, when(spawning, 1, when(exiting, 0, Live.at(c)))),
      Run: Run.set(c, when(spawning, 1, when(finishing, 0, Run.at(c)))),
      Pending: Pending.set(c, when(queueing, Pending.at(c).plus(1), when(feeding, Pending.at(c).minus(1), Pending.at(c)))),
      Listed: Listed.set(c, when(launching, 1, when(reaping, 0, Listed.at(c)))),
      Reaps: Reaps.set(c, when(reaping, Reaps.at(c).plus(1), Reaps.at(c))),
    }))

const hubLaws = (r: ReturnType<typeof hubRule>) => ({
  laws: [
    r.law('no request is answered twice: answers and open requests add up to the requests accepted', ({answered, open, accepted}) => answered.plus(open).eq(accepted)),
    r.law('a connection runs at most 16 session children', ({running}) => running.atMost(CHILDREN_MAX)),
    r.law('a session child queues at most 64 writes, closes and stops', ({Pending}) => forall((k) => Pending.at(k).atMost(PENDING_MAX))),
    r.law('the session concludes only once it is ending', ({concluded, ending}) => concluded.implies(ending)),
    r.law('every accepted request is answered before the session exits', ({concluded, answered, accepted}) => concluded.implies(answered.eq(accepted))),
    r.law("a child's group is listed until it is reaped, and reaped at most once", ({Listed, Reaps}) => forall((k) => Listed.at(k).plus(Reaps.at(k)).atMost(1))),
    r.law('a child leaves supervision only once its group is reaped', ({Live, Listed}) => forall((k) => Live.at(k).eq(0).implies(Listed.at(k).eq(0)))),
    r.law('no session child is still supervised once the session has concluded', ({concluded, Live}) => forall((k) => concluded.implies(Live.at(k).eq(0)))),
    r.law('no child survives the conclusion: every group started was reaped exactly once, none is left for the watchdog', ({concluded, Listed}) => forall((k) => concluded.implies(Listed.at(k).eq(0)))),
  ],
  steps: [
    r.stepLaw('nothing is accepted once the session is ending', ({accepted}, after) => after.accepted.eq(accepted), ({ending}) => ending),
    r.stepLaw('an answer is written only for an open request', ({answered, open}, after) => after.answered.gt(answered).implies(open.gt(0))),
    r.stepLaw('the first ending wins: an ending is never undone', ({ending}, after) => ending.implies(after.ending)),
  ],
})
const hubR = hubRule()

const hubHeld = (): Agreement => {
  const r = rand(71)
  let full = 0
  let crowded = 0
  const a = mapsHold(hubR, 400, 0, (s) => {
    s.init({})
    rustCall({op: 'serve.hubReset'})
    const spawned: number[] = []
    let fresh = 0
    const press = r(3)
    for (let i = 0; i < 120; i++) {
      const drawn: Kind = press === 1 && r(4) > 0 ? 'spawn' : press === 2 && r(5) > 0 ? (r(8) === 0 ? 'fed' : 'queue') : KINDS[r(KINDS.length)]!
      const kind: Kind = spawned.length === 0 && ['launch', 'reap', 'finish', 'exit', 'queue', 'fed'].includes(drawn) ? 'line' : drawn
      const c = kind === 'spawn' ? fresh : spawned.length === 0 ? 0 : press === 2 ? spawned[0]! : spawned[r(spawned.length)]!
      const dir = `d${c}`
      const res = rustCall<{
        rejected: boolean
        open: number
        accepted: number
        answered: number
        running: number
        ending: boolean
        concluded: boolean
        listedLen: number
        children: {dir: string; live: boolean; finished: boolean; pending: number; listed: boolean; reaped: boolean}[]
      }>({op: 'serve.hubStep', kind, dir})
      if (kind === 'spawn' && !res.rejected && res.children.some((x) => x.dir === dir)) {
        if (!spawned.includes(c)) {
          spawned.push(c)
          fresh++
        }
      }
      const byDir = new Map(res.children.map((x) => [x.dir, x]))
      const cells = (f: (x: {live: boolean; finished: boolean; pending: number; listed: boolean; reaped: boolean}) => number) =>
        new Map(spawned.map((k) => [k, f(byDir.get(`d${k}`)!)]))
      const failure = s.step(
        {kind, c},
        {
          open: res.open,
          accepted: res.accepted,
          answered: res.answered,
          running: res.running,
          ending: res.ending ? 1 : 0,
          concluded: res.concluded ? 1 : 0,
        },
        {
          Live: cells((x) => (x.live ? 1 : 0)),
          Run: cells((x) => (x.live && !x.finished ? 1 : 0)),
          Pending: cells((x) => x.pending),
          Listed: cells((x) => (x.listed ? 1 : 0)),
          Reaps: cells((x) => (x.reaped ? 1 : 0)),
        },
      )
      if (failure) return failure
      if (res.listedLen !== spawned.filter((k) => byDir.get(`d${k}`)!.listed).length) return 'Hub.listed disagrees with the children'
      if (res.concluded && res.listedLen !== 0) return 'concluded with a group still listed'
      if (res.running === CHILDREN_MAX) crowded++
      if (res.children.some((x) => x.pending === PENDING_MAX)) full++
    }
    return undefined
  })
  if (!a.failure && (full === 0 || crowded === 0)) return {...a, failure: `the runs never reached a bound (16 children: ${crowded} steps, 64 queued: ${full} steps)`}
  return a
}

const jevRule = (race = false) =>
  rule('serve jev client')
    .inputs({kind: oneOf('arrive', 'return')})
    .state({holding: 0, waiting: 0, arrived: 0, returned: 0})
    .flags(({kind, holding}) => ({
      starts: kind.is('arrive').and(race ? holding.atLeast(0) : holding.eq(0)),
      queues: kind.is('arrive').and(race ? holding.lt(0) : holding.gt(0)),
      returns: kind.is('return').and(holding.gt(0)),
    }))
    .step(({holding, waiting, arrived, returned, starts, queues, returns}) => ({
      holding: when(starts, holding.plus(1), when(returns.and(waiting.eq(0)), holding.minus(1), holding)),
      waiting: when(queues, waiting.plus(1), when(returns.and(waiting.gt(0)), waiting.minus(1), waiting)),
      arrived: when(starts.or(queues), arrived.plus(1), arrived),
      returned: when(returns, returned.plus(1), returned),
    }))
const jevLaws = (r: ReturnType<typeof jevRule>) => ({
  laws: [
    r.law('one evaluation holds the session client at a time', ({holding}) => holding.atMost(1)),
    r.law('no evaluation waits while the client is free', ({holding, waiting}) => holding.eq(0).implies(waiting.eq(0))),
    r.law('every evaluation that arrived runs once, in turn', ({arrived, returned, holding, waiting}) => arrived.eq(returned.plus(holding).plus(waiting))),
  ],
  steps: [r.stepLaw('a request arriving while the client is held waits its turn', ({holding}, after) => after.holding.eq(holding), ({kind, holding}) => kind.is('arrive').and(holding.gt(0)))],
})
const jevR = jevRule()

function jevHeld(): Agreement {
  const g = jevR.compiled()
  const r = rand(73)
  let checked = 0
  for (let t = 0; t < 30; t++) {
    rustCall({op: 'serve.jevReset'})
    let failure: string | undefined
    const ps = jevR.encodeParams({})
    let st = g.init(ps)
    const trace: string[] = []
    for (let i = 0; i < 40 && !failure; i++) {
      const kind = r(2) === 0 ? 'arrive' : 'return'
      trace.push(kind)
      const real = rustCall<{holding: number; waiting: number; arrived: number; returned: number; error: string}>({op: 'serve.jevStep', kind})
      if (real.error) failure = real.error
      st = g.step(ps, st, jevR.encodeInput({kind}))
      checked++
      const want = jevR.decode(st) as Record<string, number>
      for (const k of ['holding', 'waiting', 'arrived', 'returned'] as const) {
        if (want[k] !== real[k]) failure ??= `${k} is ${want[k]} in the rule, ${real[k]} in Rust JevSession, after ${trace.join(',')}`
      }
    }
    rustCall({op: 'serve.jevCleanup'})
    if (failure) return {checked, failure}
  }
  return {checked}
}

const ID_KINDS = ['str', 'num', 'other', 'absent'] as const
const idFun = (sloppy = false) =>
  fun('id echo')
    .inputs({kind: oneOf(...ID_KINDS), length: nat})
    .returns(({kind, length}) => ({
      echoed: kind.is('str').or(kind.is('num')),
      refused: kind.is('other').or(kind.is('str').and(length.gt(sloppy ? 129 : 128))),
    }))
const idLaws = (f: ReturnType<typeof idFun>) => [
  f.law('a string or number id is echoed verbatim', ({kind}) => [kind.is('str').or(kind.is('num'))], ({echoed}) => echoed),
  f.law('any other id, or none, is answered as null', ({kind}) => [kind.is('other').or(kind.is('absent'))], ({echoed}) => echoed.not()),
  f.law('an id of more than 128 characters is refused', ({kind, length}) => [kind.is('str'), length.gt(128)], ({refused}) => refused),
  f.law('an id of at most 128 characters is never refused for its id', ({kind, length}) => [kind.is('str'), length.atMost(128)], ({refused}) => refused.not()),
]
const idValue = (kind: (typeof ID_KINDS)[number], length: number, variant: number): unknown => {
  if (kind === 'absent') return undefined
  if (kind === 'str') return ['x', 'é', '🙂'][variant % 3]!.repeat(length)
  if (kind === 'num') return [0, -3, 1.5, 1000, length][variant % 5]!
  return [null, true, [], {a: 1}][variant % 4]!
}
function idHeld(): Agreement {
  let checked = 0
  for (const kind of ID_KINDS)
    for (let length = 0; length <= 140; length++)
      for (let variant = 0; variant < 4; variant++) {
        const id = idValue(kind, length, variant)
        const value: Record<string, unknown> = id === undefined ? {op: 'capabilities'} : {id, op: 'capabilities'}
        const want = idFun().run({kind, length}) as {echoed: boolean; refused: boolean}
        const got = rustCall<{echo: unknown; reqOk: boolean}>({op: 'serve.idAndRequest', value})
        const echoed = id !== undefined && got.echo !== null
        if (echoed !== want.echoed || !got.reqOk !== want.refused) return {checked, failure: `${kind} id of ${length}: echoed ${echoed}, refused ${!got.reqOk}`}
        checked++
      }
  return {checked, exhaustive: true}
}

const argvFun = (sloppy = false) =>
  fun('argv bounds')
    .inputs({count: nat, empty: bool})
    .returns(({count, empty}) => ({accepted: count.atLeast(1).and(count.atMost(sloppy ? ARGV_MAX + 1 : ARGV_MAX)).and(empty.not())}))
const argvLaws = (f: ReturnType<typeof argvFun>) => [
  f.law('a command with no argv is refused', ({count}) => [count.eq(0)], ({accepted}) => accepted.not()),
  f.law('more than 57 entries are refused (64 per child, less the CLI prefix)', ({count}) => [count.gt(ARGV_MAX)], ({accepted}) => accepted.not()),
  f.law('an empty command name is refused', ({empty}) => [empty], ({accepted}) => accepted.not()),
  f.law('1..57 entries naming a command are accepted', ({count, empty}) => [count.atLeast(1), count.atMost(ARGV_MAX), empty.not()], ({accepted}) => accepted),
]
function argvHeld(): Agreement {
  let checked = 0
  for (let count = 0; count <= 64; count++)
    for (const empty of [false, true]) {
      if (count === 0 && empty) continue
      const want = argvFun().run({count, empty}) as {accepted: boolean}
      const gotOk = rustCall<{reqOk: boolean}>({
        op: 'serve.idAndRequest',
        value: {op: 'exec', argv: Array.from({length: count}, (_, i) => (i === 0 && empty ? '' : 'x'))},
      }).reqOk
      if (gotOk !== want.accepted) return {checked, failure: `argv of ${count} (empty first: ${empty})`}
      checked++
    }
  return {checked, exhaustive: true}
}

const cutFun = (sloppy = false) =>
  fun('deadline cut')
    .inputs({requested: nat, remaining: nat})
    .returns(({requested, remaining}) => {
      const left = sloppy ? remaining : when(remaining.gt(G), remaining.minus(G), 0)
      const ms = min(requested, left)
      return {ms, expired: ms.eq(0), timeout: ms.plus(G)}
    })
const cutLaws = (f: ReturnType<typeof cutFun>) => [
  f.law('a child step and its receipt grace fit in what the session has left', (_i, {expired}) => [expired.not()], ({timeout}, {remaining}) => timeout.atMost(remaining)),
  f.law('a request is never cut while the session has time for it', ({requested, remaining}) => [requested.plus(G).atMost(remaining)], ({ms}, {requested}) => ms.eq(requested)),
  f.law('with no time left past the grace, no child is started', ({requested, remaining}) => [requested.gt(0), remaining.atMost(G)], ({expired}) => expired),
]
function cutHeld(): Agreement {
  let checked = 0
  const values = [0, 1, 2, 1000, 1999, 2000, 2001, 2500, 3999, 4000, 30000, 3599999, 3600000]
  for (const requested of values.filter((v) => v > 0))
    for (const remaining of values) {
      const want = cutFun().run({requested, remaining}) as {ms: number; expired: boolean; timeout: number}
      const got = rustCall<{ms: number; expired: boolean; timeout: number}>({op: 'serve.innerTimed', requested, fallback: 30000, remaining})
      if (got.ms !== want.ms || got.expired !== want.expired || got.timeout !== want.timeout) return {checked, failure: `inner(${requested}, ${remaining}) = ${JSON.stringify(got)}`}
      checked++
    }
  return {checked, exhaustive: true}
}

const controlFun = (sloppy = false) =>
  fun('control step')
    .inputs({remaining: nat})
    .returns(({remaining}) => ({expired: remaining.atMost(G), timeout: sloppy ? remaining : min(remaining, CONTROL_MAX)}))
const controlLaws = (f: ReturnType<typeof controlFun>) => [
  f.law('status, events, stop, list and a start handshake wait at most 15 s', ({remaining}) => [remaining.atLeast(0)], ({timeout}) => timeout.atMost(CONTROL_MAX)),
  f.law('and never past the session', ({remaining}) => [remaining.atLeast(0)], ({timeout}, {remaining}) => timeout.atMost(remaining)),
]
function controlHeld(): Agreement {
  let checked = 0
  for (const remaining of [0, 1, 1999, 2000, 2001, 14999, 15000, 15001, 3600000]) {
    const want = controlFun().run({remaining}) as {expired: boolean; timeout: number}
    const call = rustCall<{ok: boolean; timeout: number}>({op: 'serve.control', remaining})
    if (call.ok === want.expired || (call.ok && call.timeout !== want.timeout)) return {checked, failure: `control(${remaining})`}
    checked++
  }
  return {checked, exhaustive: true}
}

const lifetimeFun = (sloppy = false) =>
  fun('session child lifetime')
    .inputs({given: bool, requested: nat, left: nat})
    .returns(({given, requested, left}) => ({lifetime: when(given, sloppy ? requested : min(requested, left), left)}))
const lifetimeLaws = (f: ReturnType<typeof lifetimeFun>) => [
  f.law('a session child never outlives its connection less the receipt grace', ({left}) => [left.atLeast(0)], ({lifetime}, {left}) => lifetime.atMost(left)),
  f.law('a child without its own timeoutMs lives for the rest of the connection', ({given}) => [given.not()], ({lifetime}, {left}) => lifetime.eq(left)),
]
function lifetimeHeld(): Agreement {
  let checked = 0
  for (const given of [false, true])
    for (const requested of [1, 300, 5000, 86400000])
      for (const left of [1, 299, 300, 50000, 86398000]) {
        const want = lifetimeFun().run({given, requested, left}) as {lifetime: number}
        const got = rustCall<{lifetime: number}>({op: 'serve.childLifetime', given, requested, left}).lifetime
        if (got !== want.lifetime) return {checked, failure: `childLifetime(${given ? requested : null}, ${left})`}
        checked++
      }
  return {checked, exhaustive: true}
}

export const entries: Entry[] = [
  {
    area: 'serve',
    rule: hubR,
    ...hubLaws(hubR),
    broken: [
      {what: 'a hub that writes an answer with no open request', rule: hubRule({twice: true}), ...hubLaws(hubRule({twice: true}))},
      {what: 'a hub that spawns a 17th child', rule: hubRule({overChildren: true}), ...hubLaws(hubRule({overChildren: true}))},
      {what: 'a hub that queues a 65th write', rule: hubRule({overPending: true}), ...hubLaws(hubRule({overPending: true}))},
      {what: 'a hub that exits with a request in flight', rule: hubRule({early: true}), ...hubLaws(hubRule({early: true}))},
      {what: 'a hub that accepts lines after its ending', rule: hubRule({late: true}), ...hubLaws(hubRule({late: true}))},
      {what: 'a hub that reaps a group twice', rule: hubRule({reapTwice: true}), ...hubLaws(hubRule({reapTwice: true}))},
      {what: 'a hub that lets a child go with its group unreaped (and concludes over it)', rule: hubRule({orphan: true}), ...hubLaws(hubRule({orphan: true}))},
    ],
    held: [{against: 'jev_core::serve::Hub (accept, answer, starting, spawned, reaped, finished, exited, queue, fed, end, conclude) over 120-event runs, some pressing on the bounds', run: hubHeld}],
  },
  {
    area: 'serve',
    rule: jevR,
    ...jevLaws(jevR),
    broken: [{what: 'a session that lets a second evaluation take the client', rule: jevRule(true), ...jevLaws(jevRule(true))}],
    held: [{against: 'the real Rust JevSession (each evaluation handed the client the last returned)', run: jevHeld}],
  },
  {
    area: 'serve',
    decisions: idLaws(idFun()),
    broken: [{what: 'a 129-character id accepted', decision: idLaws(idFun(true))[2]!}],
    held: [{against: 'Core.id and Core.request on every id kind and length 0..140', run: idHeld, exhaustive: true}],
  },
  {
    area: 'serve',
    decisions: argvLaws(argvFun()),
    broken: [{what: 'a 58-entry argv accepted', decision: argvLaws(argvFun(true))[1]!}],
    held: [{against: 'Core.request on argv of 0..64 entries', run: argvHeld, exhaustive: true}],
  },
  {
    area: 'serve',
    decisions: cutLaws(cutFun()),
    broken: [{what: 'a cut that forgets the receipt grace', decision: cutLaws(cutFun(true))[0]!}],
    held: [{against: 'Core.inner and Core.timed', run: cutHeld, exhaustive: true}],
  },
  {
    area: 'serve',
    decisions: controlLaws(controlFun()),
    broken: [{what: 'a control step with no 15 s bound', decision: controlLaws(controlFun(true))[0]!}],
    held: [{against: 'Core.control', run: controlHeld, exhaustive: true}],
  },
  {
    area: 'serve',
    decisions: lifetimeLaws(lifetimeFun()),
    broken: [{what: 'a session child that keeps its own timeoutMs past the connection', decision: lifetimeLaws(lifetimeFun(true))[0]!}],
    held: [{against: 'Core.childLifetime', run: lifetimeHeld, exhaustive: true}],
  },
]
