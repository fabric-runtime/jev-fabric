//! `serve` (`crates/jev-core/src/serve.rs` and `crates/jev-fabric/src/jev.rs`):
//! every accepted request is answered exactly once, and before the session
//! exits; no request is answered twice; nothing is accepted once the session
//! is ending; a connection runs at most 16 session children and queues at most
//! 64 requests per child; the one Jev client is held by one evaluation at a
//! time, in arrival order, so a session has one budget; ids are echoed
//! verbatim; argv is bounded; and no CLI child or session child is given more
//! time than the session has left less the receipt grace; and every child's
//! process group is reaped at most once, a child leaves supervision only once
//! its group is reaped, and no child survives the session's conclusion.

use std::collections::BTreeMap;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{mpsc, Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};

use gdp_wired::ir::{
    init_state, step_state, Cond, Env, Request, RuleBuilder, Sum, Term, when, E,
};
use gdp_wired::kernel::sum_machine;
use gdp_wired::prelude::*;
use jev_core::cli as cli_core;
use jev_core::codec::Json;
use jev_core::decision::decision_core::Usage;
use jev_core::jev_client::{Client as JevClient, Settings as JevSettings};
use jev_core::jev_core as jev_policy;
use jev_core::serve as real;

use crate::kit::{held, held_exhaustive, Agreement, Broken, Entry, Rng};

const G: u64 = 2000;
const CHILDREN_MAX: u64 = 16;
const PENDING_MAX: u64 = 64;
const ARGV_MAX: u64 = 57;
const CONTROL_MAX: u64 = 15_000;

// ---- Serve Hub (with automatic ghost map sums Live.sum(), Pending.sum()) ---

const HUB_KINDS: [&str; 11] = [
    "line", "answer", "spawn", "launch", "reap", "finish", "exit", "queue", "fed", "end", "settle",
];

#[derive(Default, Clone, Copy)]
struct HubBugs {
    twice: bool,
    over_children: bool,
    over_pending: bool,
    early: bool,
    late: bool,
    reap_twice: bool,
    orphan: bool,
}

fn hub_spec(bug: HubBugs) -> (Machine, Vec<Law>, Vec<StepLaw>) {
    let mut r = RuleBuilder::new("serve hub");
    let kind = r.input("kind");
    let c = r.input("c");
    r.assume(kind.at_most(10));

    let open = r.state("open", 0);
    let accepted = r.state("accepted", 0);
    let answered = r.state("answered", 0);
    let running = r.state("running", 0);
    let ending = r.state("ending", 0);
    let concluded = r.state("concluded", 0);

    let live = r.map("Live", 0);
    let run_m = r.map("Run", 0);
    let pending = r.map("Pending", 0);
    let listed = r.map("Listed", 0);
    let reaps = r.map("Reaps", 0);

    let live_sum = Term::var("live_sum");
    let pending_sum = Term::var("pending_sum");

    let is_kind = |idx: u64| kind.eq_to(idx);
    let is_ending = ending.eq_to(1);
    let is_concluded = concluded.eq_to(1);

    let accepting = r.flag(
        "accepting",
        is_kind(0).and(if bug.late {
            Cond::yes()
        } else {
            ending.eq_to(0)
        }),
    );
    let answering = r.flag(
        "answering",
        is_kind(1).and(if bug.twice {
            Cond::yes()
        } else {
            open.gt(0)
        }),
    );
    let spawning = r.flag(
        "spawning",
        is_kind(2)
            .and(ending.eq_to(0))
            .and(live.at(&c).eq_to(0))
            .and(run_m.at(&c).eq_to(0))
            .and(if bug.over_children {
                Cond::yes()
            } else {
                running.lt(CHILDREN_MAX)
            }),
    );
    let launching = r.flag(
        "launching",
        is_kind(3)
            .and(live.at(&c).eq_to(1))
            .and(listed.at(&c).eq_to(0))
            .and(reaps.at(&c).eq_to(0)),
    );
    let reaping = r.flag(
        "reaping",
        is_kind(4).and(if bug.reap_twice {
            listed.at(&c).eq_to(1).or(reaps.at(&c).eq_to(1))
        } else {
            listed.at(&c).eq_to(1)
        }),
    );
    let finishing = r.flag(
        "finishing",
        is_kind(5)
            .or(is_kind(6).and(if bug.orphan {
                Cond::yes()
            } else {
                listed.at(&c).eq_to(0)
            }))
            .and(run_m.at(&c).gt(0)),
    );
    let exiting = r.flag(
        "exiting",
        is_kind(6).and(if bug.orphan {
            Cond::yes()
        } else {
            listed.at(&c).eq_to(0)
        }),
    );
    let queueing = r.flag(
        "queueing",
        is_kind(7).and(if bug.over_pending {
            pending.at(&c).at_most(PENDING_MAX)
        } else {
            pending.at(&c).lt(PENDING_MAX)
        }),
    );
    let feeding = r.flag("feeding", is_kind(8).and(pending.at(&c).gt(0)));
    let settling = r.flag(
        "settling",
        is_kind(10)
            .and(is_ending.clone())
            .and(if bug.early {
                Cond::yes()
            } else {
                open.eq_to(0)
            })
            .and(live_sum.eq_to(0))
            .and(pending_sum.eq_to(0)),
    );

    r.set_state(
        &open,
        when(
            accepting.clone(),
            open.clone() + 1,
            when(answering.clone(), open.clone() - 1, open.clone()),
        ),
    );
    r.set_state(
        &accepted,
        when(accepting.clone(), accepted.clone() + 1, accepted.clone()),
    );
    r.set_state(
        &answered,
        when(answering.clone(), answered.clone() + 1, answered.clone()),
    );
    r.set_state(
        &running,
        when(
            spawning.clone(),
            running.clone() + 1,
            when(finishing.clone(), running.clone() - 1, running.clone()),
        ),
    );
    r.set_state(&ending, when(is_ending.clone().or(is_kind(9)), 1, 0));
    r.set_state(
        &concluded,
        when(is_concluded.clone().or(settling.clone()), 1, 0),
    );

    r.set_map(live.set(
        &c,
        when(spawning.clone(), 1, when(exiting.clone(), 0, live.at(&c))),
    ));
    r.set_map(run_m.set(
        &c,
        when(spawning.clone(), 1, when(finishing.clone(), 0, run_m.at(&c))),
    ));
    r.set_map(pending.set(
        &c,
        when(
            queueing.clone(),
            pending.at(&c) + 1,
            when(feeding.clone(), pending.at(&c) - 1, pending.at(&c)),
        ),
    ));
    r.set_map(listed.set(
        &c,
        when(launching.clone(), 1, when(reaping.clone(), 0, listed.at(&c))),
    ));
    r.set_map(reaps.set(
        &c,
        when(reaping.clone(), reaps.at(&c) + 1, reaps.at(&c)),
    ));

    let k = Term::var("k");
    let laws = vec![
        r.law(
            "no request is answered twice: answers and open requests add up to the requests accepted",
            (answered.clone() + open.clone()).eq_to(&accepted),
        ),
        r.law(
            "a connection runs at most 16 session children",
            running.at_most(CHILDREN_MAX),
        ),
        r.forall_law(
            "a session child queues at most 64 writes, closes and stops",
            "k",
            pending.at(&k).at_most(PENDING_MAX),
        ),
        r.law(
            "the session concludes only once it is ending",
            is_concluded.clone().implies(is_ending.clone()),
        ),
        r.law(
            "every accepted request is answered before the session exits",
            is_concluded.clone().implies(answered.eq_to(&accepted)),
        ),
        r.forall_law(
            "a child's group is listed until it is reaped, and reaped at most once",
            "k",
            (listed.at(&k) + reaps.at(&k)).at_most(1),
        ),
        r.forall_law(
            "a child leaves supervision only once its group is reaped",
            "k",
            live.at(&k).eq_to(0).implies(listed.at(&k).eq_to(0)),
        ),
        r.forall_law(
            "no session child is still supervised once the session has concluded",
            "k",
            is_concluded.clone().implies(live.at(&k).eq_to(0)),
        ),
        r.forall_law(
            "no child survives the conclusion: every group started was reaped exactly once, none is left for the watchdog",
            "k",
            is_concluded.implies(listed.at(&k).eq_to(0)),
        ),
    ];

    let after_accepted = Term::var("accepted'");
    let after_answered = Term::var("answered'");
    let after_ending = Term::var("ending'");
    let steps = vec![
        r.step_law(
            "nothing is accepted once the session is ending",
            Some(is_ending.clone()),
            after_accepted.eq_to(&accepted),
        ),
        r.step_law(
            "an answer is written only for an open request",
            None,
            after_answered.gt(&answered).implies(open.gt(0)),
        ),
        r.step_law(
            "the first ending wins: an ending is never undone",
            None,
            is_ending.implies(after_ending.eq_to(1)),
        ),
    ];

    let mut m = r.build();
    let mut sums = indexmap::IndexMap::new();
    sums.insert(
        "live_sum".into(),
        Sum {
            key: "k".into(),
            term: E::get("Live", E::var("k")),
            reset: None,
        },
    );
    sums.insert(
        "pending_sum".into(),
        Sum {
            key: "k".into(),
            term: E::get("Pending", E::var("k")),
            reset: None,
        },
    );
    m.sums = Some(sums);
    (m, laws, steps)
}

fn hub_held() -> Agreement {
    let (m, _, _) = hub_spec(HubBugs::default());
    let (plain, _) = sum_machine(&m, None, &[]).expect("sum_machine for hub");
    let mut r = Rng::new(71);
    let mut checked = 0usize;
    let mut full = 0usize;
    let mut crowded = 0usize;

    for _ in 0..400 {
        let params = Env::new();
        let mut st = init_state(&plain, &params).expect("init hub state");
        let mut h = real::Hub::new();
        let mut spawned: Vec<u64> = Vec::new();
        let mut fresh = 0u64;
        let press = r.next(3);

        for _ in 0..120 {
            let drawn = if press == 1 && r.next(4) > 0 {
                "spawn"
            } else if press == 2 && r.next(5) > 0 {
                if r.next(8) == 0 {
                    "fed"
                } else {
                    "queue"
                }
            } else {
                HUB_KINDS[r.next(HUB_KINDS.len())]
            };
            let kind = if spawned.is_empty()
                && matches!(drawn, "launch" | "reap" | "finish" | "exit" | "queue" | "fed")
            {
                "line"
            } else {
                drawn
            };
            let c = if kind == "spawn" {
                fresh
            } else if spawned.is_empty() {
                0
            } else if press == 2 {
                spawned[0]
            } else {
                spawned[r.next(spawned.len())]
            };
            let dir = format!("d{c}");

            let mut rejected = false;
            match kind {
                "line" => {
                    if h.serving() {
                        let _ = h.accept();
                    } else {
                        rejected = h.accept().is_err();
                    }
                }
                "answer" => {
                    if h.open > 0 {
                        let _ = h.answer();
                    } else {
                        rejected = h.answer().is_err();
                    }
                }
                "spawn" => {
                    if h.room() && h.serving() {
                        let _ = h.starting(&dir);
                    } else {
                        rejected = h.starting(&dir).is_err();
                    }
                }
                "launch" => {
                    let can = h
                        .get(&dir)
                        .is_some_and(|ch| ch.live && ch.group == real::Group::None);
                    if can {
                        let _ = h.spawned(&dir);
                    } else {
                        rejected = h.spawned(&dir).is_err();
                    }
                }
                "reap" => {
                    let can = h
                        .get(&dir)
                        .is_some_and(|ch| ch.group == real::Group::Listed);
                    if can {
                        let _ = h.reaped(&dir);
                    } else {
                        rejected = h.reaped(&dir).is_err();
                    }
                }
                "finish" => h.finished(&dir),
                "exit" => {
                    let can = h
                        .get(&dir)
                        .is_some_and(|ch| ch.group != real::Group::Listed);
                    if can {
                        let _ = h.exited(&dir);
                    } else {
                        rejected = h.exited(&dir).is_err();
                    }
                }
                "queue" => {
                    let _ = h.queue(&dir);
                }
                "fed" => h.fed(&dir),
                "end" => {
                    let _ = h.end(0, "");
                }
                "settle" => {
                    let _ = h.conclude();
                }
                _ => {}
            }

            if kind == "spawn" && !rejected && h.children.iter().any(|(d, _)| d == &dir) {
                if !spawned.contains(&c) {
                    spawned.push(c);
                    fresh += 1;
                }
            }

            let kind_idx = HUB_KINDS.iter().position(|&k| k == kind).unwrap() as u64;
            let mut scalars = Env::new();
            scalars.insert("kind".into(), kind_idx);
            scalars.insert("c".into(), c);
            let req = Request {
                scalars,
                maps: BTreeMap::new(),
            };
            st = step_state(&plain, &params, &st, &req).expect("step hub").0;
            checked += 1;

            let get_s = |name: &str| *st.scalars.get(name).unwrap_or(&0);
            if get_s("open") != h.open as u64
                || get_s("accepted") != h.accepted as u64
                || get_s("answered") != h.answered as u64
                || get_s("running") != h.running() as u64
                || get_s("ending") != u64::from(h.ending.is_some())
                || get_s("concluded") != u64::from(h.concluded)
            {
                return Agreement::fail(checked, format!("hub scalar mismatch on {kind}"));
            }

            let by_dir: BTreeMap<&str, &real::Child> =
                h.children.iter().map(|(d, ch)| (d.as_str(), ch)).collect();
            for &k in &spawned {
                let d = format!("d{k}");
                let ch = by_dir[d.as_str()];
                let get_m = |mname: &str| {
                    st.maps
                        .get(mname)
                        .and_then(|mm| mm.get(&k))
                        .copied()
                        .unwrap_or(0)
                };
                if get_m("Live") != u64::from(ch.live)
                    || get_m("Run") != u64::from(ch.live && !ch.finished)
                    || get_m("Pending") != ch.pending as u64
                    || get_m("Listed") != u64::from(ch.group == real::Group::Listed)
                    || get_m("Reaps") != u64::from(ch.group == real::Group::Reaped)
                {
                    return Agreement::fail(checked, format!("hub map mismatch at child {k}"));
                }
            }

            let listed_count = spawned
                .iter()
                .filter(|&&k| by_dir[format!("d{k}").as_str()].group == real::Group::Listed)
                .count();
            if h.listed().len() != listed_count {
                return Agreement::fail(checked, "Hub.listed disagrees with the children");
            }
            if h.concluded && !h.listed().is_empty() {
                return Agreement::fail(checked, "concluded with a group still listed");
            }
            if h.running() == CHILDREN_MAX as usize {
                crowded += 1;
            }
            if h.children.iter().any(|(_, ch)| ch.pending == PENDING_MAX as usize) {
                full += 1;
            }
        }
    }

    if full == 0 || crowded == 0 {
        return Agreement::fail(
            checked,
            format!("the runs never reached a bound (16 children: {crowded} steps, 64 queued: {full} steps)"),
        );
    }
    Agreement::ok(checked)
}

// ---- Serve Jev Client serialization ----------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq, serde::Serialize, serde::Deserialize, GdpChoice)]
pub enum JevSessionOp {
    Arrive = 0,
    Return = 1,
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule ServeJevClient {
        inputs { kind: JevSessionOp }
        state { holding: Nat = 0, waiting: Nat = 0, arrived: Nat = 0, returned: Nat = 0 }
        flags {
            starts = kind == JevSessionOp::Arrive && holding == 0;
            queues = kind == JevSessionOp::Arrive && holding > 0;
            returns = kind == JevSessionOp::Return && holding > 0;
        }
        step {
            holding = if starts { holding + 1 } else if returns && waiting == 0 { holding - 1 } else { holding };
            waiting = if queues { waiting + 1 } else if returns && waiting > 0 { waiting - 1 } else { waiting };
            arrived = if starts || queues { arrived + 1 } else { arrived };
            returned = if returns { returned + 1 } else { returned };
        }
        law one_at_a_time("one evaluation holds the session client at a time") {
            holding <= 1
        }
        law no_wait_when_free("no evaluation waits while the client is free") {
            holding == 0 => waiting == 0
        }
        law conservation("every evaluation that arrived runs once, in turn") {
            arrived == returned + holding + waiting
        }
        step_law arrive_waits("a request arriving while the client is held waits its turn") {
            when { kind == JevSessionOp::Arrive && holding > 0 }
            then { after.holding == holding }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule ServeJevClientRace {
        inputs { kind: JevSessionOp }
        state { holding: Nat = 0, waiting: Nat = 0, arrived: Nat = 0, returned: Nat = 0 }
        flags {
            starts = kind == JevSessionOp::Arrive;
            queues = false;
            returns = kind == JevSessionOp::Return && holding > 0;
        }
        step {
            holding = if starts { holding + 1 } else if returns && waiting == 0 { holding - 1 } else { holding };
            waiting = if queues { waiting + 1 } else if returns && waiting > 0 { waiting - 1 } else { waiting };
            arrived = if starts || queues { arrived + 1 } else { arrived };
            returned = if returns { returned + 1 } else { returned };
        }
        law one_at_a_time("one evaluation holds the session client at a time") {
            holding <= 1
        }
    }
}

/// Wait for `counter` to move past `prev`; false if it has not after 10 seconds.
fn moved_past(counter: &AtomicUsize, prev: usize) -> bool {
    let deadline = Instant::now() + Duration::from_secs(10);
    while counter.load(Ordering::SeqCst) == prev {
        if Instant::now() >= deadline {
            return false;
        }
        thread::sleep(Duration::from_micros(50));
    }
    true
}

fn jev_held() -> Agreement {
    let mut r = Rng::new(73);
    let mut checked = 0usize;
    for _ in 0..30 {
        let client = JevClient {
            settings: JevSettings {
                endpoint: String::new(),
                model: String::new(),
                command: String::new(),
                timeout: 1000,
            },
            budget: jev_policy::budget(0, 0),
            key: "0".to_string(),
        };
        let session = Arc::new(jev_fabric::jev::JevSession::new(client));
        let holding = Arc::new(AtomicUsize::new(0));
        let started = Arc::new(AtomicUsize::new(0));
        let returned = Arc::new(AtomicUsize::new(0));
        let latest = Arc::new(AtomicUsize::new(0));
        // Which arrival holds the client. The session's mutex may wake waiters in
        // any order, so a return must release the holder, not the oldest arrival.
        let holder = Arc::new(AtomicUsize::new(0));
        let error: Arc<Mutex<Option<String>>> = Arc::new(Mutex::new(None));
        let mut arrived = 0usize;
        let mut gates: Vec<mpsc::Sender<()>> = Vec::new();
        let mut handles: Vec<thread::JoinHandle<()>> = Vec::new();

        let mut rule = ServeJevClient::new(ServeJevClientParams {}).unwrap();
        let mut failure: Option<String> = None;

        for _ in 0..40 {
            let kind = if r.next(2) == 0 {
                JevSessionOp::Arrive
            } else {
                JevSessionOp::Return
            };
            if kind == JevSessionOp::Arrive {
                let was_idle =
                    holding.load(Ordering::SeqCst) == 0 && arrived == started.load(Ordering::SeqCst);
                let prev_started = started.load(Ordering::SeqCst);
                arrived += 1;
                let (tx, rx) = mpsc::channel::<()>();
                gates.push(tx);
                let sess = Arc::clone(&session);
                let h_a = Arc::clone(&holding);
                let s_a = Arc::clone(&started);
                let r_a = Arc::clone(&returned);
                let l_a = Arc::clone(&latest);
                let who_a = Arc::clone(&holder);
                let id = gates.len() - 1;
                let e_a = Arc::clone(&error);
                handles.push(thread::spawn(move || {
                    sess.use_client(move |mut c| {
                        let expected = l_a.load(Ordering::SeqCst).to_string();
                        if c.key != expected {
                            *e_a.lock().unwrap() = Some(format!(
                                "an evaluation got client {}, not the latest {}",
                                c.key, expected
                            ));
                        }
                        let cur = h_a.fetch_add(1, Ordering::SeqCst) + 1;
                        who_a.store(id, Ordering::SeqCst);
                        s_a.fetch_add(1, Ordering::SeqCst);
                        if cur > 1 {
                            *e_a.lock().unwrap() =
                                Some("two evaluations held the client at once".to_string());
                        }
                        let _ = rx.recv();
                        h_a.fetch_sub(1, Ordering::SeqCst);
                        let next_ver = l_a.fetch_add(1, Ordering::SeqCst) + 1;
                        c.key = next_ver.to_string();
                        r_a.fetch_add(1, Ordering::SeqCst);
                        (c, ())
                    });
                }));
                if was_idle {
                    if !moved_past(&started, prev_started) {
                        failure = Some("an evaluation never got the free client".to_string());
                        break;
                    }
                } else {
                    thread::sleep(Duration::from_micros(100));
                }
            } else if arrived > returned.load(Ordering::SeqCst) {
                let prev_returned = returned.load(Ordering::SeqCst);
                let expect_next = arrived > started.load(Ordering::SeqCst);
                let prev_started = started.load(Ordering::SeqCst);
                let _ = gates[holder.load(Ordering::SeqCst)].send(());
                if !moved_past(&returned, prev_returned) {
                    failure = Some("the holder never returned the client".to_string());
                    break;
                }
                if expect_next && !moved_past(&started, prev_started) {
                    failure = Some("no waiting evaluation got the returned client".to_string());
                    break;
                }
            }

            if let Some(err) = error.lock().unwrap().clone() {
                failure = Some(err);
                break;
            }
            rule.step(ServeJevClientInput { kind }).unwrap();
            checked += 1;
            let st = rule.state();
            let real_h = holding.load(Ordering::SeqCst) as u64;
            let real_w = arrived.saturating_sub(started.load(Ordering::SeqCst)) as u64;
            let real_a = arrived as u64;
            let real_r = returned.load(Ordering::SeqCst) as u64;
            if st.holding != real_h
                || st.waiting != real_w
                || st.arrived != real_a
                || st.returned != real_r
            {
                failure = Some(format!(
                    "JevSession mismatch: rule=({},{},{},{}) real=({real_h},{real_w},{real_a},{real_r})",
                    st.holding, st.waiting, st.arrived, st.returned
                ));
                break;
            }
        }

        for tx in gates.drain(..) {
            let _ = tx.send(());
        }
        // Report a failure without joining: a stuck evaluation would hang the join.
        if let Some(msg) = failure {
            return Agreement::fail(checked, msg);
        }
        for handle in handles.drain(..) {
            let _ = handle.join();
        }
    }
    Agreement::ok(checked)
}

// ---- ID echo ---------------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq, serde::Serialize, serde::Deserialize, GdpChoice)]
pub enum IdKind {
    Str = 0,
    Num = 1,
    Other = 2,
    Absent = 3,
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn IdEcho {
        inputs { kind: IdKind, length: Nat }
        returns {
            echoed: bool = kind == IdKind::Str || kind == IdKind::Num,
            refused: bool = kind == IdKind::Other || (kind == IdKind::Str && length > 128),
        }
        law str_or_num_echoed("a string or number id is echoed verbatim") {
            (kind == IdKind::Str || kind == IdKind::Num) => out.echoed
        }
        law other_or_absent_null("any other id, or none, is answered as null") {
            (kind == IdKind::Other || kind == IdKind::Absent) => !out.echoed
        }
        law over_128_refused("an id of more than 128 characters is refused") {
            (kind == IdKind::Str && length > 128) => out.refused
        }
        law within_128_accepted("an id of at most 128 characters is never refused for its id") {
            (kind == IdKind::Str && length <= 128) => !out.refused
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn IdEchoSloppy {
        inputs { kind: IdKind, length: Nat }
        returns {
            echoed: bool = kind == IdKind::Str || kind == IdKind::Num,
            refused: bool = kind == IdKind::Other || (kind == IdKind::Str && length > 129),
        }
        law over_128_refused("an id of more than 128 characters is refused") {
            (kind == IdKind::Str && length > 128) => out.refused
        }
    }
}

fn id_value(kind: IdKind, length: usize, variant: usize) -> Option<Json> {
    match kind {
        IdKind::Absent => None,
        IdKind::Str => {
            let ch = ["x", "é", "🙂"][variant % 3];
            Some(Json::Str(ch.repeat(length)))
        }
        IdKind::Num => {
            let lex = ["0", "-3", "1.5", "1000"][variant % 4];
            let s = if variant == 3 {
                length.to_string()
            } else {
                lex.to_string()
            };
            Some(Json::Num(s))
        }
        IdKind::Other => Some(match variant % 4 {
            0 => Json::Null,
            1 => Json::Bool(true),
            2 => Json::Arr(Vec::new()),
            _ => Json::Obj(vec![("a".to_string(), Json::Num("1".to_string()))]),
        }),
    }
}

fn id_held() -> Agreement {
    let kinds = [IdKind::Str, IdKind::Num, IdKind::Other, IdKind::Absent];
    let mut checked = 0usize;
    for &kind in &kinds {
        for length in 0..=140usize {
            for variant in 0..4usize {
                let id = id_value(kind, length, variant);
                let mut fields = Vec::new();
                if let Some(ref v) = id {
                    fields.push(("id".to_string(), v.clone()));
                }
                fields.push(("op".to_string(), Json::Str("capabilities".to_string())));
                let val = Json::Obj(fields);
                let want = IdEcho::run(&IdEchoInput {
                    kind,
                    length: length as u64,
                });
                let echo = real::id(&val);
                let echoed = id.is_some() && !matches!(echo, Json::Null);
                let refused = real::request(&val).is_err();
                if echoed != want.echoed || refused != want.refused {
                    return Agreement::fail(
                        checked,
                        format!("{kind:?} id of {length}: echoed {echoed}, refused {refused}"),
                    );
                }
                checked += 1;
            }
        }
    }
    Agreement::exhaustive(checked)
}

// ---- Argv bounds -----------------------------------------------------------

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn ArgvBounds {
        inputs { count: Nat, empty: bool }
        returns {
            accepted: bool = count >= 1 && count <= 57 && !empty,
        }
        law empty_argv_refused("a command with no argv is refused") {
            count == 0 => !out.accepted
        }
        law over_57_refused("more than 57 entries are refused (64 per child, less the CLI prefix)") {
            count > 57 => !out.accepted
        }
        law empty_cmd_refused("an empty command name is refused") {
            empty => !out.accepted
        }
        law valid_accepted("1..57 entries naming a command are accepted") {
            (count >= 1 && count <= 57 && !empty) => out.accepted
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn ArgvBoundsSloppy {
        inputs { count: Nat, empty: bool }
        returns {
            accepted: bool = count >= 1 && count <= 58 && !empty,
        }
        law over_57_refused("more than 57 entries are refused (64 per child, less the CLI prefix)") {
            count > 57 => !out.accepted
        }
    }
}

fn argv_held() -> Agreement {
    let mut checked = 0usize;
    for count in 0..=64usize {
        for empty in [false, true] {
            if count == 0 && empty {
                continue;
            }
            let want = ArgvBounds::run(&ArgvBoundsInput {
                count: count as u64,
                empty,
            })
            .accepted;
            let argv: Vec<Json> = (0..count)
                .map(|i| Json::Str(if i == 0 && empty { "" } else { "x" }.to_string()))
                .collect();
            let val = Json::Obj(vec![
                ("op".to_string(), Json::Str("exec".to_string())),
                ("argv".to_string(), Json::Arr(argv)),
            ]);
            let got = real::request(&val).is_ok();
            if got != want {
                return Agreement::fail(checked, format!("argv of {count} (empty first: {empty})"));
            }
            checked += 1;
        }
    }
    let _ = ARGV_MAX;
    Agreement::exhaustive(checked)
}

// ---- Deadline cut ----------------------------------------------------------

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn DeadlineCut {
        inputs { requested: Nat, remaining: Nat }
        returns {
            ms: Nat = min(requested, if remaining > 2000 { remaining - 2000 } else { 0 }),
            expired: bool = min(requested, if remaining > 2000 { remaining - 2000 } else { 0 }) == 0,
            timeout: Nat = min(requested, if remaining > 2000 { remaining - 2000 } else { 0 }) + 2000,
        }
        law fits_remaining("a child step and its receipt grace fit in what the session has left") {
            !out.expired => out.timeout <= remaining
        }
        law never_cut_unnecessarily("a request is never cut while the session has time for it") {
            requested + 2000 <= remaining => out.ms == requested
        }
        law no_time_past_grace("with no time left past the grace, no child is started") {
            (requested > 0 && remaining <= 2000) => out.expired
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn DeadlineCutSloppy {
        inputs { requested: Nat, remaining: Nat }
        returns {
            ms: Nat = min(requested, remaining),
            expired: bool = min(requested, remaining) == 0,
            timeout: Nat = min(requested, remaining) + 2000,
        }
        law fits_remaining("a child step and its receipt grace fit in what the session has left") {
            !out.expired => out.timeout <= remaining
        }
    }
}

fn cut_held() -> Agreement {
    let values = [
        0u64, 1, 2, 1000, 1999, 2000, 2001, 2500, 3999, 4000, 30_000, 3_599_999, 3_600_000,
    ];
    let mut checked = 0usize;
    for &requested in values.iter().filter(|&&v| v > 0) {
        for &remaining in &values {
            let want = DeadlineCut::run(&DeadlineCutInput {
                requested,
                remaining,
            });
            let ms = real::inner(Some(requested), 30_000, remaining);
            let call = real::timed(vec!["x".to_string()], String::new(), ms, false);
            let (expired, timeout) = match call {
                Ok(c) => (false, c.timeout),
                Err(_) => (true, ms + real::GRACE),
            };
            if ms != want.ms || expired != want.expired || timeout != want.timeout {
                return Agreement::fail(checked, format!("inner({requested}, {remaining})"));
            }
            checked += 1;
        }
    }
    let _ = G;
    Agreement::exhaustive(checked)
}

// ---- Control step ----------------------------------------------------------

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn ControlStep {
        inputs { remaining: Nat }
        returns {
            expired: bool = remaining <= 2000,
            timeout: Nat = min(remaining, 15000),
        }
        law capped_15s("status, events, stop, list and a start handshake wait at most 15 s") {
            out.timeout <= 15000
        }
        law within_session("and never past the session") {
            out.timeout <= remaining
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn ControlStepSloppy {
        inputs { remaining: Nat }
        returns {
            expired: bool = remaining <= 2000,
            timeout: Nat = remaining,
        }
        law capped_15s("status, events, stop, list and a start handshake wait at most 15 s") {
            out.timeout <= 15000
        }
    }
}

fn control_held() -> Agreement {
    let mut checked = 0usize;
    for remaining in [0u64, 1, 1999, 2000, 2001, 14999, 15000, 15001, 3_600_000] {
        let want = ControlStep::run(&ControlStepInput { remaining });
        let call = real::control(vec!["x".to_string()], remaining, false);
        match call {
            Ok(c) => {
                if want.expired || c.timeout != want.timeout {
                    return Agreement::fail(checked, format!("control({remaining})"));
                }
            }
            Err(_) => {
                if !want.expired {
                    return Agreement::fail(checked, format!("control({remaining})"));
                }
            }
        }
        checked += 1;
    }
    let _ = CONTROL_MAX;
    Agreement::exhaustive(checked)
}

// ---- Session child lifetime ------------------------------------------------

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn ChildLifetime {
        inputs { given: bool, requested: Nat, left: Nat }
        returns {
            lifetime: Nat = if given { min(requested, left) } else { left },
        }
        law bounded_by_left("a session child never outlives its connection less the receipt grace") {
            out.lifetime <= left
        }
        law default_full_left("a child without its own timeoutMs lives for the rest of the connection") {
            !given => out.lifetime == left
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn ChildLifetimeSloppy {
        inputs { given: bool, requested: Nat, left: Nat }
        returns {
            lifetime: Nat = if given { requested } else { left },
        }
        law bounded_by_left("a session child never outlives its connection less the receipt grace") {
            out.lifetime <= left
        }
    }
}

fn lifetime_held() -> Agreement {
    let mut checked = 0usize;
    for given in [false, true] {
        for requested in [1u64, 300, 5000, 86_400_000] {
            for left in [1u64, 299, 300, 50_000, 86_398_000] {
                let want = ChildLifetime::run(&ChildLifetimeInput {
                    given,
                    requested,
                    left,
                })
                .lifetime;
                let got = real::child_lifetime(if given { Some(requested) } else { None }, left);
                if got != want {
                    return Agreement::fail(checked, format!("child_lifetime({given}, {requested}, {left})"));
                }
                checked += 1;
            }
        }
    }
    Agreement::exhaustive(checked)
}

// ---- Decision concurrency bounds -------------------------------------------

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn DecisionConcurrencyBounds {
        inputs { n: Nat }
        returns {
            accepted: bool = n >= 1 && n <= 32,
        }
        law zero_refused("zero decision concurrency is refused") {
            n == 0 => !out.accepted
        }
        law over_32_refused("decision concurrency past 32 is refused") {
            n > 32 => !out.accepted
        }
        law valid_accepted("1..32 decision concurrency is accepted") {
            (n >= 1 && n <= 32) => out.accepted
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn DecisionConcurrencyBoundsSloppy {
        inputs { n: Nat }
        returns {
            accepted: bool = n >= 1 && n <= 33,
        }
        law over_32_refused("decision concurrency past 32 is refused") {
            n > 32 => !out.accepted
        }
    }
}

fn concurrency_bounds_held() -> Agreement {
    let mut checked = 0usize;
    for n in 0..=40u64 {
        let want = DecisionConcurrencyBounds::run(&DecisionConcurrencyBoundsInput { n }).accepted;
        let got = cli_core::decision_concurrency_checked(&n.to_string()).is_ok();
        if got != want {
            return Agreement::fail(checked, format!("decision_concurrency_checked({n})"));
        }
        checked += 1;
    }
    for bad in ["", "-1", "+1", "1.5", " 2", "2 ", "abc", "999999999999"] {
        if cli_core::decision_concurrency_checked(bad).is_ok() {
            return Agreement::fail(checked, format!("accepted invalid concurrency {bad:?}"));
        }
        checked += 1;
    }
    Agreement::exhaustive(checked)
}

// ---- Concurrent decision session & shared budget ---------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq, serde::Serialize, serde::Deserialize, GdpChoice)]
pub enum ConcurrentOp {
    Dispatch = 0,
    AbortPreDispatch = 1,
    CompleteKnown = 2,
    CompleteUnbounded = 3,
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule ConcurrentDecisionSession {
        params { concurrency: Nat, calls: Nat, limit: Nat }
        inputs { op: ConcurrentOp, input: Nat, output: Nat }
        state {
            in_flight: Nat = 0,
            remaining: Nat = calls,
            evaluations: Nat = 0,
            tokens: Nat = 0,
            stopped: bool = false,
        }
        flags {
            dispatches = op == ConcurrentOp::Dispatch
                && in_flight < concurrency
                && !stopped
                && remaining > 0
                && tokens < limit;
            aborts = op == ConcurrentOp::AbortPreDispatch && in_flight > 0 && evaluations > 0;
            completes_known = op == ConcurrentOp::CompleteKnown && in_flight > 0;
            completes_unbounded = op == ConcurrentOp::CompleteUnbounded && in_flight > 0;
            over = op == ConcurrentOp::CompleteKnown
                && in_flight > 0
                && (input > limit || output > limit || input + output > limit - tokens);
            hits_limit = op == ConcurrentOp::CompleteKnown
                && in_flight > 0
                && !(input > limit || output > limit || input + output > limit - tokens)
                && tokens + input + output >= limit;
            restores = op == ConcurrentOp::AbortPreDispatch
                && in_flight > 0
                && evaluations > 0
                && !stopped
                && tokens < limit;
        }
        step {
            in_flight = if dispatches {
                in_flight + 1
            } else if aborts || completes_known || completes_unbounded {
                in_flight - 1
            } else {
                in_flight
            };
            remaining = if over || completes_unbounded {
                0
            } else if dispatches {
                remaining - 1
            } else if restores {
                remaining + 1
            } else {
                remaining
            };
            evaluations = if dispatches {
                evaluations + 1
            } else if aborts {
                evaluations - 1
            } else {
                evaluations
            };
            tokens = if over {
                limit + 1
            } else if completes_known {
                tokens + input + output
            } else {
                tokens
            };
            stopped = stopped || over || hits_limit || completes_unbounded;
        }
        law bounded_in_flight("at most N decision calls execute concurrently") {
            in_flight <= concurrency
        }
        law strict_call_cap("atomic pre-dispatch reservation never overshoots max-evaluations") {
            remaining + evaluations <= calls
        }
        law in_flight_backed("every in-flight decision holds a reserved evaluation") {
            in_flight <= evaluations
        }
        law tokens_capped("reported tokens never pass the limit except by the saturating step") {
            tokens <= limit + 1
        }
        step_law reserve_before_dispatch("a new dispatch requires a free concurrency slot, a call left and tokens below limit") {
            then { after.evaluations > evaluations => (in_flight < concurrency && !stopped && remaining > 0 && tokens < limit) }
        }
        step_law exhausted_gates_dispatch("an exhausted or stopped budget blocks all new dispatches") {
            when { stopped || remaining == 0 || tokens >= limit }
            then { after.evaluations <= evaluations }
        }
        step_law unbounded_stops_future("unknown usage or transport uncertainty stops all future dispatches") {
            when { flag::completes_unbounded }
            then { after.stopped && after.remaining == 0 }
        }
        step_law overshoot_stops_future("a reported token overshoot stops all future dispatches") {
            when { flag::over }
            then { after.stopped && after.remaining == 0 && after.tokens > limit }
        }
        step_law complete_no_refund("completion never refunds a call") {
            when { flag::completes_known || flag::completes_unbounded }
            then { after.remaining <= remaining && after.evaluations == evaluations }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule ConcurrentDecisionOverSlot {
        params { concurrency: Nat, calls: Nat, limit: Nat }
        inputs { op: ConcurrentOp, input: Nat, output: Nat }
        state {
            in_flight: Nat = 0,
            remaining: Nat = calls,
            evaluations: Nat = 0,
            tokens: Nat = 0,
            stopped: bool = false,
        }
        flags {
            dispatches = op == ConcurrentOp::Dispatch && !stopped && remaining > 0 && tokens < limit;
            aborts = op == ConcurrentOp::AbortPreDispatch && in_flight > 0 && evaluations > 0;
            completes_known = op == ConcurrentOp::CompleteKnown && in_flight > 0;
            completes_unbounded = op == ConcurrentOp::CompleteUnbounded && in_flight > 0;
            over = op == ConcurrentOp::CompleteKnown
                && in_flight > 0
                && (input > limit || output > limit || input + output > limit - tokens);
        }
        step {
            in_flight = if dispatches { in_flight + 1 } else if aborts || completes_known || completes_unbounded { in_flight - 1 } else { in_flight };
            remaining = if over || completes_unbounded { 0 } else if dispatches { remaining - 1 } else { remaining };
            evaluations = if dispatches { evaluations + 1 } else if aborts { evaluations - 1 } else { evaluations };
            tokens = if over { limit + 1 } else if completes_known { tokens + input + output } else { tokens };
            stopped = stopped || over || completes_unbounded;
        }
        law bounded_in_flight("at most N decision calls execute concurrently") {
            in_flight <= concurrency
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule ConcurrentDecisionNoReserve {
        params { concurrency: Nat, calls: Nat, limit: Nat }
        inputs { op: ConcurrentOp, input: Nat, output: Nat }
        state {
            in_flight: Nat = 0,
            remaining: Nat = calls,
            evaluations: Nat = 0,
            tokens: Nat = 0,
            stopped: bool = false,
        }
        flags {
            dispatches = op == ConcurrentOp::Dispatch && in_flight < concurrency && !stopped && remaining > 0 && tokens < limit;
            aborts = op == ConcurrentOp::AbortPreDispatch && in_flight > 0 && evaluations > 0;
            completes_known = op == ConcurrentOp::CompleteKnown && in_flight > 0;
            completes_unbounded = op == ConcurrentOp::CompleteUnbounded && in_flight > 0;
            over = op == ConcurrentOp::CompleteKnown
                && in_flight > 0
                && (input > limit || output > limit || input + output > limit - tokens);
        }
        step {
            in_flight = if dispatches { in_flight + 1 } else if aborts || completes_known || completes_unbounded { in_flight - 1 } else { in_flight };
            remaining = if over || completes_unbounded { 0 } else { remaining };
            evaluations = if dispatches { evaluations + 1 } else if aborts { evaluations - 1 } else { evaluations };
            tokens = if over { limit + 1 } else if completes_known { tokens + input + output } else { tokens };
            stopped = stopped || over || completes_unbounded;
        }
        law strict_call_cap("atomic pre-dispatch reservation never overshoots max-evaluations") {
            remaining + evaluations <= calls
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule ConcurrentDecisionIgnoreStopped {
        params { concurrency: Nat, calls: Nat, limit: Nat }
        inputs { op: ConcurrentOp, input: Nat, output: Nat }
        state {
            in_flight: Nat = 0,
            remaining: Nat = calls,
            evaluations: Nat = 0,
            tokens: Nat = 0,
            stopped: bool = false,
        }
        flags {
            dispatches = op == ConcurrentOp::Dispatch && in_flight < concurrency && remaining > 0;
            aborts = op == ConcurrentOp::AbortPreDispatch && in_flight > 0 && evaluations > 0;
            completes_known = op == ConcurrentOp::CompleteKnown && in_flight > 0;
            completes_unbounded = op == ConcurrentOp::CompleteUnbounded && in_flight > 0;
            over = op == ConcurrentOp::CompleteKnown
                && in_flight > 0
                && (input > limit || output > limit || input + output > limit - tokens);
            hits_limit = op == ConcurrentOp::CompleteKnown
                && in_flight > 0
                && !(input > limit || output > limit || input + output > limit - tokens)
                && tokens + input + output >= limit;
        }
        step {
            in_flight = if dispatches { in_flight + 1 } else if aborts || completes_known || completes_unbounded { in_flight - 1 } else { in_flight };
            remaining = if over || completes_unbounded { 0 } else if dispatches { remaining - 1 } else { remaining };
            evaluations = if dispatches { evaluations + 1 } else if aborts { evaluations - 1 } else { evaluations };
            tokens = if over { limit + 1 } else if completes_known { tokens + input + output } else { tokens };
            stopped = stopped || over || hits_limit || completes_unbounded;
        }
        step_law exhausted_gates_dispatch("an exhausted or stopped budget blocks all new dispatches") {
            when { stopped || remaining == 0 || tokens >= limit }
            then { after.evaluations <= evaluations }
        }
    }
}

fn concurrent_decision_held() -> Agreement {
    let mut r = Rng::new(79);
    let ops = [
        ConcurrentOp::Dispatch,
        ConcurrentOp::Dispatch,
        ConcurrentOp::AbortPreDispatch,
        ConcurrentOp::CompleteKnown,
        ConcurrentOp::CompleteUnbounded,
    ];
    let mut checked = 0usize;
    for _ in 0..500 {
        let concurrency = (r.next(6) + 1) as u32;
        let calls = r.next(10) as u64;
        let limit = r.next(40) as u64;
        let mut rule = ConcurrentDecisionSession::new(ConcurrentDecisionSessionParams {
            concurrency: concurrency as u64,
            calls,
            limit,
        })
        .unwrap();
        let mut cb = jev_policy::ConcurrentBudget::new(concurrency, jev_policy::budget(calls, limit));

        for _ in 0..24 {
            let op = ops[r.next(ops.len())];
            let input = r.next(25) as u64;
            let output = r.next(25) as u64;

            match op {
                ConcurrentOp::Dispatch => {
                    if cb.try_acquire_slot() {
                        if cb.try_reserve().is_none() {
                            cb.release_slot();
                        }
                    }
                }
                ConcurrentOp::AbortPreDispatch => {
                    if cb.in_flight > 0 && cb.budget.evaluations > 0 {
                        cb.abort_before_dispatch();
                        cb.release_slot();
                    }
                }
                ConcurrentOp::CompleteKnown => {
                    if cb.in_flight > 0 {
                        let _ = cb.account_decision(Usage::Known { input, output });
                        cb.release_slot();
                    }
                }
                ConcurrentOp::CompleteUnbounded => {
                    if cb.in_flight > 0 {
                        if r.next(2) == 0 {
                            let _ = cb.account_decision(Usage::Unknown);
                        } else {
                            let _ = cb.stop_budget();
                        }
                        cb.release_slot();
                    }
                }
            }

            rule.step(ConcurrentDecisionSessionInput { op, input, output })
                .unwrap();
            checked += 1;
            let st = rule.state();
            if st.in_flight != cb.in_flight as u64
                || st.remaining != cb.budget.remaining
                || st.evaluations != cb.budget.evaluations
                || st.tokens != cb.budget.tokens
                || st.stopped != cb.stopped
            {
                return Agreement::fail(
                    checked,
                    format!(
                        "ConcurrentBudget mismatch on {op:?}: rule=({},{},{},{},{}) real=({},{},{},{},{})",
                        st.in_flight,
                        st.remaining,
                        st.evaluations,
                        st.tokens,
                        st.stopped,
                        cb.in_flight,
                        cb.budget.remaining,
                        cb.budget.evaluations,
                        cb.budget.tokens,
                        cb.stopped
                    ),
                );
            }
        }
    }
    Agreement::ok(checked)
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, serde::Serialize, serde::Deserialize, GdpChoice)]
pub enum SpeculativeOp {
    Reserve = 0,
    SpeculativeTransientFail = 1,
    StrictTransientFail = 2,
    KnownOk = 3,
    KnownOver = 4,
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule SpeculativeCancelBudget {
        params { calls: Nat, limit: Nat }
        inputs { kind: SpeculativeOp, used: Nat }
        state {
            remaining: Nat = calls,
            evaluations: Nat = 0,
            in_flight: Nat = 0,
            tokens: Nat = 0,
            stopped: bool = false,
        }
        flags {
            can_reserve = kind == SpeculativeOp::Reserve && !stopped && remaining > 0 && tokens < limit;
            spec_fail = kind == SpeculativeOp::SpeculativeTransientFail && in_flight > 0;
            strict_fail = kind == SpeculativeOp::StrictTransientFail && in_flight > 0;
            ok_finish = kind == SpeculativeOp::KnownOk && in_flight > 0 && tokens + used <= limit;
            over_finish = kind == SpeculativeOp::KnownOver && in_flight > 0;
        }
        step {
            remaining = if can_reserve { remaining - 1 }
                else if strict_fail || over_finish { 0 }
                else { remaining };
            evaluations = if can_reserve { evaluations + 1 } else { evaluations };
            in_flight = if can_reserve { in_flight + 1 }
                else if spec_fail || strict_fail || ok_finish || over_finish { in_flight - 1 }
                else { in_flight };
            tokens = if ok_finish { tokens + used }
                else if over_finish { limit + 1 }
                else { tokens };
            stopped = if strict_fail || over_finish || (ok_finish && tokens + used >= limit) { true } else { stopped };
        }
        law never_overshoots_calls("speculative or cancelled dispatches never exceed max-evaluations") {
            evaluations <= calls
        }
        law remaining_bounded("remaining plus evaluations never exceeds initial calls") {
            remaining + evaluations <= calls
        }
        law inflight_bounded("in-flight calls never exceed dispatched evaluations") {
            in_flight <= evaluations
        }
        step_law speculative_preserves_session("a speculative or cancelled transport failure does not poison an unstopped session") {
            when { kind == SpeculativeOp::SpeculativeTransientFail && in_flight > 0 && !stopped }
            then { !after.stopped && after.remaining == remaining && after.evaluations == evaluations }
        }
        step_law strict_stops_session("a strict transport failure still stops future dispatches") {
            when { kind == SpeculativeOp::StrictTransientFail && in_flight > 0 }
            then { after.stopped && after.remaining == 0 }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule SpeculativeCancelRefundBug {
        params { calls: Nat, limit: Nat }
        inputs { kind: SpeculativeOp, used: Nat }
        state {
            remaining: Nat = calls,
            evaluations: Nat = 0,
            in_flight: Nat = 0,
            tokens: Nat = 0,
            stopped: bool = false,
        }
        flags {
            can_reserve = kind == SpeculativeOp::Reserve && !stopped && remaining > 0 && tokens < limit;
            spec_fail = kind == SpeculativeOp::SpeculativeTransientFail && in_flight > 0;
        }
        step {
            remaining = if can_reserve { remaining - 1 }
                else if spec_fail { remaining + 1 }
                else { remaining };
            evaluations = if can_reserve { evaluations + 1 } else { evaluations };
            in_flight = if can_reserve { in_flight + 1 }
                else if spec_fail { in_flight - 1 }
                else { in_flight };
            tokens = tokens;
            stopped = stopped;
        }
        law remaining_bounded("remaining plus evaluations never exceeds initial calls") {
            remaining + evaluations <= calls
        }
    }
}

fn speculative_cancel_held() -> Agreement {
    let mut r = Rng::new(97);
    let mut checked = 0usize;
    for _ in 0..300 {
        let calls = (1 + r.next(10)) as u64;
        let limit = (10 + r.next(100)) as u64;
        let mut cb = jev_policy::ConcurrentBudget::new(4, jev_policy::budget(calls, limit));
        let mut rule = SpeculativeCancelBudget::new(SpeculativeCancelBudgetParams { calls, limit }).unwrap();
        let mut in_flight = 0u64;
        for _ in 0..40 {
            let pick = r.next(5);
            let used = r.next(35) as u64;
            let (kind, actual_used) = match pick {
                0 => {
                    if cb.try_reserve().is_some() {
                        in_flight += 1;
                    }
                    (SpeculativeOp::Reserve, 0)
                }
                1 => {
                    if in_flight > 0 {
                        in_flight -= 1;
                        let _ = cb.account_decision_speculative(Usage::Unknown);
                    }
                    (SpeculativeOp::SpeculativeTransientFail, 0)
                }
                2 => {
                    if in_flight > 0 {
                        in_flight -= 1;
                        let _ = cb.stop_budget();
                    }
                    (SpeculativeOp::StrictTransientFail, 0)
                }
                3 => {
                    if in_flight > 0 && cb.budget.tokens + used <= limit {
                        in_flight -= 1;
                        let _ = cb.account_decision_speculative(Usage::Known { input: used, output: 0 });
                        (SpeculativeOp::KnownOk, used)
                    } else {
                        (SpeculativeOp::KnownOk, used)
                    }
                }
                _ => {
                    if in_flight > 0 {
                        in_flight -= 1;
                        let _ = cb.account_decision_speculative(Usage::Known { input: limit + 1, output: 0 });
                    }
                    (SpeculativeOp::KnownOver, 0)
                }
            };
            rule.step(SpeculativeCancelBudgetInput { kind, used: actual_used }).unwrap();
            checked += 1;
            let st = rule.state();
            if st.remaining != cb.budget.remaining
                || st.evaluations != cb.budget.evaluations
                || st.tokens != cb.budget.tokens
                || st.stopped != cb.stopped
            {
                return Agreement::fail(
                    checked,
                    format!(
                        "speculative budget mismatch: rule=({},{},{},{}) real=({},{},{},{})",
                        st.remaining, st.evaluations, st.tokens, st.stopped,
                        cb.budget.remaining, cb.budget.evaluations, cb.budget.tokens, cb.stopped
                    ),
                );
            }
        }
    }
    Agreement::ok(checked)
}

pub fn entries() -> Vec<Entry> {
    let (hub_m, hub_laws, hub_steps) = hub_spec(HubBugs::default());
    let broken_hub = |what: &'static str, bug: HubBugs| {
        let (m, l, s) = hub_spec(bug);
        Broken::rule(what, m, l, s)
    };
    vec![
        Entry::rule(
            "serve",
            "serve hub",
            hub_m,
            hub_laws,
            hub_steps,
            vec![
                broken_hub(
                    "a hub that writes an answer with no open request",
                    HubBugs { twice: true, ..Default::default() },
                ),
                broken_hub(
                    "a hub that spawns a 17th child",
                    HubBugs { over_children: true, ..Default::default() },
                ),
                broken_hub(
                    "a hub that queues a 65th write",
                    HubBugs { over_pending: true, ..Default::default() },
                ),
                broken_hub(
                    "a hub that exits with a request in flight",
                    HubBugs { early: true, ..Default::default() },
                ),
                broken_hub(
                    "a hub that accepts lines after its ending",
                    HubBugs { late: true, ..Default::default() },
                ),
                broken_hub(
                    "a hub that reaps a group twice",
                    HubBugs { reap_twice: true, ..Default::default() },
                ),
                broken_hub(
                    "a hub that lets a child go with its group unreaped (and concludes over it)",
                    HubBugs { orphan: true, ..Default::default() },
                ),
            ],
            vec![held(
                "jev_core::serve::Hub (accept, answer, starting, spawned, reaped, finished, exited, queue, fed, end, conclude) over 120-event runs, some pressing on the bounds",
                hub_held,
            )],
        ),
        Entry::rule(
            "serve",
            "serve jev client",
            ServeJevClient::machine(),
            ServeJevClient::laws(),
            ServeJevClient::step_laws(),
            vec![Broken::rule(
                "a session that lets a second evaluation take the client",
                ServeJevClientRace::machine(),
                ServeJevClientRace::laws(),
                ServeJevClientRace::step_laws(),
            )],
            vec![held(
                "the real Rust JevSession (each evaluation handed the client the last returned)",
                jev_held,
            )],
        ),
        Entry::decisions(
            "serve",
            "decision concurrency bounds",
            DecisionConcurrencyBounds::machine(),
            DecisionConcurrencyBounds::laws(),
            vec![Broken::decision(
                "a decision concurrency of 33 accepted",
                DecisionConcurrencyBoundsSloppy::machine(),
                DecisionConcurrencyBoundsSloppy::laws().remove(0),
            )],
            vec![held_exhaustive(
                "Cli.decision_concurrency_checked on 0..40 and malformed strings",
                concurrency_bounds_held,
            )],
        ),
        Entry::rule(
            "serve",
            "concurrent decision session",
            ConcurrentDecisionSession::machine(),
            ConcurrentDecisionSession::laws(),
            ConcurrentDecisionSession::step_laws(),
            vec![
                Broken::rule(
                    "a concurrent session that ignores the slot bound",
                    ConcurrentDecisionOverSlot::machine(),
                    ConcurrentDecisionOverSlot::laws(),
                    ConcurrentDecisionOverSlot::step_laws(),
                ),
                Broken::rule(
                    "a concurrent session that dispatches without reserving a call",
                    ConcurrentDecisionNoReserve::machine(),
                    ConcurrentDecisionNoReserve::laws(),
                    ConcurrentDecisionNoReserve::step_laws(),
                ),
                Broken::rule(
                    "a concurrent session that ignores token or unknown-usage exhaustion",
                    ConcurrentDecisionIgnoreStopped::machine(),
                    ConcurrentDecisionIgnoreStopped::laws(),
                    ConcurrentDecisionIgnoreStopped::step_laws(),
                ),
            ],
            vec![held(
                "jev_core::jev_core::ConcurrentBudget over 500 randomized concurrent schedules",
                concurrent_decision_held,
            )],
        ),
        Entry::rule(
            "serve",
            "speculative and cancelled decision budget",
            SpeculativeCancelBudget::machine(),
            SpeculativeCancelBudget::laws(),
            SpeculativeCancelBudget::step_laws(),
            vec![Broken::rule(
                "a session that refunds a dispatched speculative evaluation",
                SpeculativeCancelRefundBug::machine(),
                SpeculativeCancelRefundBug::laws(),
                SpeculativeCancelRefundBug::step_laws(),
            )],
            vec![held(
                "jev_core::jev_core::ConcurrentBudget::account_decision_speculative over 300 schedules",
                speculative_cancel_held,
            )],
        ),
        Entry::decisions(
            "serve",
            "id echo",
            IdEcho::machine(),
            IdEcho::laws(),
            vec![Broken::decision(
                "a 129-character id accepted",
                IdEchoSloppy::machine(),
                IdEchoSloppy::laws().remove(0),
            )],
            vec![held_exhaustive(
                "Core.id and Core.request on every id kind and length 0..140",
                id_held,
            )],
        ),
        Entry::decisions(
            "serve",
            "argv bounds",
            ArgvBounds::machine(),
            ArgvBounds::laws(),
            vec![Broken::decision(
                "a 58-entry argv accepted",
                ArgvBoundsSloppy::machine(),
                ArgvBoundsSloppy::laws().remove(0),
            )],
            vec![held_exhaustive(
                "Core.request on argv of 0..64 entries",
                argv_held,
            )],
        ),
        Entry::decisions(
            "serve",
            "deadline cut",
            DeadlineCut::machine(),
            DeadlineCut::laws(),
            vec![Broken::decision(
                "a cut that forgets the receipt grace",
                DeadlineCutSloppy::machine(),
                DeadlineCutSloppy::laws().remove(0),
            )],
            vec![held_exhaustive("Core.inner and Core.timed", cut_held)],
        ),
        Entry::decisions(
            "serve",
            "control step",
            ControlStep::machine(),
            ControlStep::laws(),
            vec![Broken::decision(
                "a control step with no 15 s bound",
                ControlStepSloppy::machine(),
                ControlStepSloppy::laws().remove(0),
            )],
            vec![held_exhaustive("Core.control", control_held)],
        ),
        Entry::decisions(
            "serve",
            "session child lifetime",
            ChildLifetime::machine(),
            ChildLifetime::laws(),
            vec![Broken::decision(
                "a session child that keeps its own timeoutMs past the connection",
                ChildLifetimeSloppy::machine(),
                ChildLifetimeSloppy::laws().remove(0),
            )],
            vec![held_exhaustive("Core.childLifetime", lifetime_held)],
        ),
    ]
}
