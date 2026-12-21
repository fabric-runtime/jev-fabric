//! Durable jobs (`crates/jev-core/src/jobs.rs` and `crates/jev-fabric/src/store/`):
//! the worker's event ring keeps the 64 newest events under sequence numbers
//! never reused; its save cadence publishes a pending change within one
//! interval, and its rests between ticks never hold a pending change back;
//! follow never prints an event twice and discloses gaps; a terminal receipt
//! finishes a follow; the interactive input queue refuses every write once
//! ended and anything past its bound, keeps arrival order and drains empty;
//! `list` never probes the lease of a job still starting and leaves out what
//! it cannot read; a rejected label is never stored.

use std::fs;
use std::path::PathBuf;

use gdp_wired::prelude::*;
use jev_core::jobs as real;
use jev_core::result::ErrInfo;

use crate::kit::{held, held_exhaustive, Agreement, Broken, Entry, Rng};

const RING_SIZE: u64 = 64;
const SAVE_INTERVAL: u64 = 4;
const TICK_MS: u64 = 25;
const REST_MAX_MS: u64 = 100;
const QUEUE_MAX: usize = 1_048_576;
const LABEL_MAX: usize = 120;
const WORKER_ARG_MAX: usize = 4096;
const EPIPE: i32 = 32;
const ENOSPC: i32 = 28;

// ---- Event ring ------------------------------------------------------------

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule EventRing {
        inputs { tick: Nat }
        state { next: Nat = 1, kept: Nat = 0 }
        step {
            next = next + 1;
            kept = if kept < 64 { kept + 1 } else { kept };
        }
        law capped("at most 64 events are retained") {
            kept <= 64
        }
        law bounded_by_made("only events made are retained") {
            kept + 1 <= next
        }
        step_law seq_grows("a sequence number is never reused: the next one only grows") {
            then { after.next == next + 1 }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule EventRingSloppy {
        inputs { tick: Nat }
        state { next: Nat = 1, kept: Nat = 0 }
        step {
            next = next + 1;
            kept = kept + 1;
        }
        law capped("at most 64 events are retained") {
            kept <= 64
        }
    }
}

fn ring_held() -> Agreement {
    let mut checked = 0usize;
    for _ in 0..200 {
        let mut rule = EventRing::new(EventRingParams {}).unwrap();
        let mut ring = real::Ring::empty();
        for _ in 0..150 {
            ring = real::event(ring, "x", "{}");
            rule.step(EventRingInput { tick: 0 }).unwrap();
            checked += 1;
            let st = rule.state();
            if st.next != ring.next as u64 || st.kept != ring.newest.len() as u64 {
                return Agreement::fail(
                    checked,
                    format!(
                        "ring mismatch: rule=({},{}) real=({},{})",
                        st.next,
                        st.kept,
                        ring.next,
                        ring.newest.len()
                    ),
                );
            }
            let seqs: Vec<u32> = ring
                .newest
                .iter()
                .rev()
                .map(|l| real::sequence(l).unwrap_or(0))
                .collect();
            for (j, &n) in seqs.iter().enumerate() {
                if n != ring.next - seqs.len() as u32 + j as u32 {
                    return Agreement::fail(
                        checked,
                        format!("retained sequences {seqs:?} are not the newest"),
                    );
                }
            }
        }
    }
    let _ = RING_SIZE;
    Agreement::ok(checked)
}

// ---- Save cadence ----------------------------------------------------------

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule SaveCadence {
        inputs { changed: bool, finished: bool, announced: bool }
        state { unsaved: bool = false, age: Nat = 4, saved: bool = false, quiet: Nat = 0, rest: Nat = 25 }
        flags {
            due = (unsaved || changed) && !finished && age >= 4;
        }
        step {
            unsaved = (unsaved || changed) && !due;
            age = if due { 1 } else { min(age + 1, 4) };
            saved = due;
            quiet = if changed { 0 } else { min(quiet + 1, 2) };
            rest = if announced && !((unsaved || changed) && !due) && (if changed { 0 } else { min(quiet + 1, 2) }) == 2 {
                0
            } else if ((unsaved || changed) && !due) || (if changed { 0 } else { min(quiet + 1, 2) }) == 0 {
                25
            } else if (if changed { 0 } else { min(quiet + 1, 2) }) == 1 {
                50
            } else {
                100
            };
        }
        law age_range("the ticks since the last save are counted up to one interval") {
            age >= 1 && age <= 4
        }
        law rest_range("a timed rest is one tick (25 ms) at least and 100 ms at most") {
            rest == 0 || (rest >= 25 && rest <= 100)
        }
        law unsaved_short("a change waiting to be saved rests only one tick, so it is on disk within 75 ms") {
            unsaved => rest == 25
        }
        law rung_quiet("only a quiet job rests until rung") {
            rest == 0 => quiet == 2
        }
        step_law saves_due("a pending change one interval old is saved on the next tick that does not finish") {
            when { (unsaved || changed) && !finished && age >= 4 }
            then { after.saved && !after.unsaved && after.age == 1 }
        }
        step_law saves_cadence("saves come at most once an interval") {
            then { after.saved => age >= 4 }
        }
        step_law never_forgotten("a change is never forgotten unsaved") {
            then { changed => (after.saved || after.unsaved) }
        }
        step_law output_fast("a tick that saw output rests one tick: output keeps the 25 ms cadence") {
            then { changed => after.rest == 25 }
        }
        step_law polled_never_rung("a worker that polls its stop marker and owner never rests until rung: a stop is seen within 100 ms") {
            when { !announced }
            then { after.rest > 0 }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule SaveCadenceLate {
        inputs { changed: bool, finished: bool, announced: bool }
        state { unsaved: bool = false, age: Nat = 4, saved: bool = false, quiet: Nat = 0, rest: Nat = 25 }
        flags {
            due = (unsaved || changed) && !finished && age > 4;
        }
        step {
            unsaved = (unsaved || changed) && !due;
            age = if due { 1 } else { min(age + 1, 4) };
            saved = due;
            quiet = if changed { 0 } else { min(quiet + 1, 2) };
            rest = if announced && !((unsaved || changed) && !due) && (if changed { 0 } else { min(quiet + 1, 2) }) == 2 {
                0
            } else if ((unsaved || changed) && !due) || (if changed { 0 } else { min(quiet + 1, 2) }) == 0 {
                25
            } else if (if changed { 0 } else { min(quiet + 1, 2) }) == 1 {
                50
            } else {
                100
            };
        }
        law age_range("the ticks since the last save are counted up to one interval") {
            age >= 1 && age <= 4
        }
        step_law saves_due("a pending change one interval old is saved on the next tick that does not finish") {
            when { (unsaved || changed) && !finished && age >= 4 }
            then { after.saved && !after.unsaved && after.age == 1 }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule SaveCadenceIdle {
        inputs { changed: bool, finished: bool, announced: bool }
        state { unsaved: bool = false, age: Nat = 4, saved: bool = false, quiet: Nat = 0, rest: Nat = 25 }
        flags {
            due = (unsaved || changed) && !finished && age >= 4;
        }
        step {
            unsaved = (unsaved || changed) && !due;
            age = if due { 1 } else { min(age + 1, 4) };
            saved = due;
            quiet = if changed { 0 } else { min(quiet + 1, 2) };
            rest = if announced && !((unsaved || changed) && !due) && (if changed { 0 } else { min(quiet + 1, 2) }) == 2 {
                0
            } else if (if changed { 0 } else { min(quiet + 1, 2) }) == 0 {
                25
            } else if (if changed { 0 } else { min(quiet + 1, 2) }) == 1 {
                50
            } else {
                100
            };
        }
        law unsaved_short("a change waiting to be saved rests only one tick, so it is on disk within 75 ms") {
            unsaved => rest == 25
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule SaveCadenceDeaf {
        inputs { changed: bool, finished: bool, announced: bool }
        state { unsaved: bool = false, age: Nat = 4, saved: bool = false, quiet: Nat = 0, rest: Nat = 25 }
        flags {
            due = (unsaved || changed) && !finished && age >= 4;
        }
        step {
            unsaved = (unsaved || changed) && !due;
            age = if due { 1 } else { min(age + 1, 4) };
            saved = due;
            quiet = if changed { 0 } else { min(quiet + 1, 2) };
            rest = if !((unsaved || changed) && !due) && (if changed { 0 } else { min(quiet + 1, 2) }) == 2 {
                0
            } else if ((unsaved || changed) && !due) || (if changed { 0 } else { min(quiet + 1, 2) }) == 0 {
                25
            } else if (if changed { 0 } else { min(quiet + 1, 2) }) == 1 {
                50
            } else {
                100
            };
        }
        step_law polled_never_rung("a worker that polls its stop marker and owner never rests until rung: a stop is seen within 100 ms") {
            when { !announced }
            then { after.rest > 0 }
        }
    }
}

fn cadence_held() -> Agreement {
    let mut r = Rng::new(41);
    let mut checked = 0usize;
    for _ in 0..500 {
        let mut rule = SaveCadence::new(SaveCadenceParams {}).unwrap();
        let mut p = real::Pending {
            unsaved: false,
            age: SAVE_INTERVAL as u32,
            quiet: 0,
        };
        for _ in 0..24 {
            let changed = r.next(2) == 0;
            let finished = r.next(2) == 0;
            let announced = r.next(2) == 0;
            let due = real::save_due(p, changed, finished);
            p = real::after_tick(p, changed, due);
            let rest = real::rest_for(p, announced).unwrap_or(0) as u64;
            rule.step(SaveCadenceInput {
                changed,
                finished,
                announced,
            })
            .unwrap();
            checked += 1;
            let st = rule.state();
            if st.unsaved != p.unsaved
                || st.age != p.age as u64
                || st.saved != due
                || st.quiet != p.quiet as u64
                || st.rest != rest
            {
                return Agreement::fail(checked, "cadence mismatch");
            }
        }
    }
    let _ = (TICK_MS, REST_MAX_MS);
    Agreement::ok(checked)
}

fn cadence_runs() -> Agreement {
    let mut r = Rng::new(47);
    let mut checked = 0usize;
    for _ in 0..300 {
        let mut rule = SaveCadence::new(SaveCadenceParams {}).unwrap();
        let mut p = real::Pending {
            unsaved: false,
            age: SAVE_INTERVAL as u32,
            quiet: 0,
        };
        let announced = r.next(2) == 0;
        for _ in 0..40 {
            let changed = r.next(3) == 0;
            let finished = r.next(10) == 0;
            let due = real::save_due(p, changed, finished);
            p = real::after_tick(p, changed, due);
            let rest = real::rest_for(p, announced).unwrap_or(0) as u64;
            rule.step(SaveCadenceInput {
                changed,
                finished,
                announced,
            })
            .unwrap();
            checked += 1;
            let st = rule.state();
            if st.unsaved != p.unsaved
                || st.age != p.age as u64
                || st.saved != due
                || st.quiet != p.quiet as u64
                || st.rest != rest
            {
                return Agreement::fail(checked, "cadence 40-tick run mismatch");
            }
        }
    }
    Agreement::ok(checked)
}

// ---- Follow cursor ---------------------------------------------------------

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule FollowCursor {
        params { after_seq: Nat }
        inputs { has: bool, next_seq: Nat }
        state { cursor: Nat = after_seq, printed: Nat = 0, losses: Nat = 0 }
        flags {
            fresh = has && next_seq > cursor;
        }
        step {
            cursor = if fresh { next_seq } else { cursor };
            printed = if fresh { printed + 1 } else { printed };
            losses = if fresh && next_seq > cursor + 1 { losses + 1 } else { losses };
        }
        law cursor_ge_start("the cursor never goes back past where it started") {
            cursor >= after_seq
        }
        step_law no_repeat("followed_event_is_never_repeated: nothing at or before the cursor prints") {
            when { next_seq <= cursor }
            then { after.printed == printed }
        }
        step_law cursor_mono("the cursor never goes back") {
            then { after.cursor >= cursor }
        }
        step_law gap_disclosed("a gap is disclosed before the event past it") {
            when { has && next_seq > cursor + 1 }
            then { after.losses == losses + 1 }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule FollowCursorSloppy {
        params { after_seq: Nat }
        inputs { has: bool, next_seq: Nat }
        state { cursor: Nat = after_seq, printed: Nat = 0, losses: Nat = 0 }
        flags {
            fresh = has && next_seq >= cursor;
        }
        step {
            cursor = if fresh { next_seq } else { cursor };
            printed = if fresh { printed + 1 } else { printed };
            losses = if fresh && next_seq > cursor + 1 { losses + 1 } else { losses };
        }
        law cursor_ge_start("the cursor never goes back past where it started") {
            cursor >= after_seq
        }
        step_law no_repeat("followed_event_is_never_repeated: nothing at or before the cursor prints") {
            when { next_seq <= cursor }
            then { after.printed == printed }
        }
    }
}

fn follow_held() -> Agreement {
    let mut r = Rng::new(51);
    let mut checked = 0usize;
    for _ in 0..500 {
        let after_seq = r.next(10) as u64;
        let mut rule = FollowCursor::new(FollowCursorParams { after_seq }).unwrap();
        let mut cursor = after_seq as u32;
        let mut printed = 0u64;
        let mut losses = 0u64;
        for _ in 0..16 {
            let has = r.next(2) == 0;
            let next_seq = r.next(20) as u64;
            let line = if has {
                format!(r#"{{"sequence":{next_seq},"type":"x","data":{{}}}}"#)
            } else {
                "not an event".to_string()
            };
            let f = real::follow_line(&line, cursor);
            let step_losses = f
                .outs
                .iter()
                .filter(|o| o.starts_with(r#"{"type":"follow.loss""#))
                .count() as u64;
            cursor = f.cursor;
            printed += f.outs.len() as u64 - step_losses;
            losses += step_losses;
            rule.step(FollowCursorInput { has, next_seq }).unwrap();
            checked += 1;
            let st = rule.state();
            if st.cursor != cursor as u64 || st.printed != printed || st.losses != losses {
                return Agreement::fail(checked, "follow_line mismatch");
            }
        }
    }
    Agreement::ok(checked)
}

// ---- Follow end ------------------------------------------------------------

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn FollowEnd {
        inputs { finished: bool, expired: bool }
        returns {
            finish: bool = finished,
            timeout: bool = !finished && expired,
        }
        law receipt_wins("receipt_finishes_follow: even at its ceiling") {
            finished => (out.finish && !out.timeout)
        }
        law expired_times_out("expired_follow_without_receipt_times_out") {
            (!finished && expired) => out.timeout
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn FollowEndSloppy {
        inputs { finished: bool, expired: bool }
        returns {
            finish: bool = finished && !expired,
            timeout: bool = expired,
        }
        law receipt_wins("receipt_finishes_follow: even at its ceiling") {
            finished => (out.finish && !out.timeout)
        }
    }
}

fn end_held() -> Agreement {
    let mut checked = 0usize;
    for finished in [false, true] {
        for expired in [false, true] {
            let want = FollowEnd::run(&FollowEndInput { finished, expired });
            let d = real::follow_decision(finished, expired);
            let got_finish = matches!(d, real::FollowDecision::Finished);
            let got_timeout = matches!(d, real::FollowDecision::Expired);
            if got_finish != want.finish || got_timeout != want.timeout {
                return Agreement::fail(checked, format!("follow_decision({finished}, {expired})"));
            }
            checked += 1;
        }
    }
    Agreement::exhaustive(checked)
}

// ---- Input queue -----------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq, serde::Serialize, serde::Deserialize, GdpChoice)]
pub enum QueueOp {
    Write = 0,
    Close = 1,
    Drain = 2,
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule InputQueue {
        params { max: Nat }
        inputs { op: QueueOp, bytes: Nat }
        state { pending: Nat = 0, closed: bool = false, start: Nat = 0 }
        flags {
            admitted = op != QueueOp::Drain && !closed && pending + bytes <= max;
        }
        step {
            pending = if admitted { pending + bytes } else if op == QueueOp::Drain { 0 } else { pending };
            closed = closed || (admitted && op == QueueOp::Close);
            start = if admitted { pending } else { start };
        }
        law bounded("the queue never holds more than its bound") {
            pending <= max
        }
        step_law closed_refuses("closed_queue_refuses_writes") {
            when { closed }
            then { after.pending <= pending && after.closed }
        }
        step_law arrival_order("queue_keeps_arrival_order: a write lands after everything before it") {
            when { flag::admitted }
            then { after.start == pending && after.pending == pending + bytes }
        }
        step_law drain_empties("draining_empties_the_queue") {
            when { op == QueueOp::Drain }
            then { after.pending == 0 }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule InputQueueSloppy {
        params { max: Nat }
        inputs { op: QueueOp, bytes: Nat }
        state { pending: Nat = 0, closed: bool = false, start: Nat = 0 }
        flags {
            admitted = op != QueueOp::Drain && pending + bytes <= max;
        }
        step {
            pending = if admitted { pending + bytes } else if op == QueueOp::Drain { 0 } else { pending };
            closed = closed || (admitted && op == QueueOp::Close);
            start = if admitted { pending } else { start };
        }
        law bounded("the queue never holds more than its bound") {
            pending <= max
        }
        step_law closed_refuses("closed_queue_refuses_writes") {
            when { closed }
            then { after.pending <= pending && after.closed }
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn QueueAdmit {
        inputs { closed: bool, total: Nat, max: Nat }
        returns {
            ok: bool = !closed && total <= max,
        }
        law exact_bound("queue_admits_up_to_its_bound: a queue filled exactly") {
            (!closed && total == max) => out.ok
        }
        law past_bound("queue_refuses_past_its_bound: one byte more is refused") {
            (total > max) => !out.ok
        }
        law closed_refused("closed_queue_refuses_writes: whatever the size") {
            closed => !out.ok
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn QueueAdmitSloppy {
        inputs { closed: bool, total: Nat, max: Nat }
        returns {
            ok: bool = !closed && total <= max + 1,
        }
        law past_bound("queue_refuses_past_its_bound: one byte more is refused") {
            (total > max) => !out.ok
        }
    }
}

fn admit_held() -> Agreement {
    let mut r = Rng::new(55);
    let mut checked = 0usize;
    for _ in 0..4000 {
        let max = if r.next(3) == 0 {
            QUEUE_MAX as u64
        } else {
            r.next(100) as u64
        };
        let closed = r.next(2) == 0;
        let delta = r.next(5) as i64 - 2;
        let total = (max as i64 + delta).max(0) as u64;
        let want = QueueAdmit::run(&QueueAdmitInput { closed, total, max }).ok;
        let got = real::admit(closed, total as usize, max as usize);
        if got != want {
            return Agreement::fail(checked, format!("admit({closed}, {total}, {max})"));
        }
        checked += 1;
    }
    Agreement::ok(checked)
}

fn with_home<T>(home: &std::path::Path, f: impl FnOnce() -> T) -> T {
    let saved = std::env::var_os("JEV_FABRIC_HOME");
    std::env::set_var("JEV_FABRIC_HOME", home);
    let out = f();
    match saved {
        Some(v) => std::env::set_var("JEV_FABRIC_HOME", v),
        None => std::env::remove_var("JEV_FABRIC_HOME"),
    }
    out
}

fn queue_host_held() -> Agreement {
    let tmp_root = fs::canonicalize(std::env::temp_dir()).unwrap_or_else(|_| std::env::temp_dir());
    let base: PathBuf = tmp_root.join(format!("jev-laws-queue-{}", std::process::id()));
    let _ = fs::remove_dir_all(&base);
    let mut r = Rng::new(53);
    let mut checked = 0usize;
    let ops = [QueueOp::Write, QueueOp::Write, QueueOp::Close, QueueOp::Drain];
    let result = with_home(&base, || {
        for trial in 1..=40 {
            let max = 1 + r.next(40) as u64;
            let mut rule = InputQueue::new(InputQueueParams { max }).unwrap();
            let id = match jev_fabric::store::make(1024) {
                Ok(id) => id,
                Err(e) => return Agreement::fail(checked, format!("make: {}", e.code)),
            };
            let mut pending = 0u64;
            let mut closed = false;
            let mut start = 0u64;
            for _ in 0..24 {
                let op = ops[r.next(ops.len())];
                let bytes = if op == QueueOp::Drain {
                    0
                } else {
                    r.next(12) as u64
                };
                if op == QueueOp::Drain {
                    match jev_fabric::store::dequeue(&id, QUEUE_MAX) {
                        Ok(raw) => {
                            let q = real::taken_bytes(&raw);
                            if q.closed != closed || q.bytes.len() as u64 != pending {
                                return Agreement::fail(
                                    checked,
                                    format!(
                                        "dequeue gave (closed={}, len={}) with {pending} pending",
                                        q.closed,
                                        q.bytes.len()
                                    ),
                                );
                            }
                            pending = 0;
                        }
                        Err(e) => return Agreement::fail(checked, format!("dequeue: {}", e.code)),
                    }
                } else {
                    let text = "x".repeat(bytes as usize);
                    let close = op == QueueOp::Close;
                    match jev_fabric::store::enqueue(&id, &text, close, max as usize) {
                        Ok(n) => {
                            let n = n as u64;
                            start = n - bytes;
                            pending = n;
                            closed = closed || close;
                        }
                        Err(e) => {
                            let expected = if closed { EPIPE } else { ENOSPC };
                            if e.code != expected {
                                return Agreement::fail(
                                    checked,
                                    format!("enqueue failed with {}", e.code),
                                );
                            }
                        }
                    }
                }
                rule.step(InputQueueInput { op, bytes }).unwrap();
                checked += 1;
                let st = rule.state();
                if st.pending != pending || st.closed != closed || st.start != start {
                    return Agreement::fail(
                        checked,
                        format!(
                            "queue mismatch (trial {trial}): rule=({},{},{}) real=({pending},{closed},{start})",
                            st.pending, st.closed, st.start
                        ),
                    );
                }
            }
        }
        Agreement::ok(checked)
    });
    let _ = fs::remove_dir_all(&base);
    result
}

// ---- List classify ---------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq, serde::Serialize, serde::Deserialize, GdpChoice)]
pub enum ReadState {
    Unreadable = 0,
    Empty = 1,
    Present = 2,
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn ListClassify {
        inputs { meta: ReadState, receipt: ReadState, ready: ReadState, session: bool, sessions: bool }
        returns {
            skip: bool = (meta == ReadState::Unreadable || receipt == ReadState::Unreadable || ready == ReadState::Unreadable)
                || (meta == ReadState::Empty && receipt == ReadState::Empty && ready == ReadState::Empty)
                || (session && meta == ReadState::Present && !sessions)
                || (!(session && meta == ReadState::Present) && sessions),
            lease: bool = !((meta == ReadState::Unreadable || receipt == ReadState::Unreadable || ready == ReadState::Unreadable)
                || (meta == ReadState::Empty && receipt == ReadState::Empty && ready == ReadState::Empty)
                || (session && meta == ReadState::Present && !sessions)
                || (!(session && meta == ReadState::Present) && sessions))
                && receipt == ReadState::Empty
                && ready == ReadState::Present,
            known: bool = !((meta == ReadState::Unreadable || receipt == ReadState::Unreadable || ready == ReadState::Unreadable)
                || (meta == ReadState::Empty && receipt == ReadState::Empty && ready == ReadState::Empty)
                || (session && meta == ReadState::Present && !sessions)
                || (!(session && meta == ReadState::Present) && sessions))
                && !(receipt == ReadState::Empty && ready == ReadState::Present),
        }
        law starting_not_probed("a job still starting is never lease-probed") {
            (ready == ReadState::Empty) => !out.lease
        }
        law unreadable_skipped("any unreadable or unsafe job file leaves the directory out") {
            (meta == ReadState::Unreadable || receipt == ReadState::Unreadable || ready == ReadState::Unreadable) => out.skip
        }
        law list_excludes_sessions("the store's list leaves out session children") {
            (session && meta == ReadState::Present && !sessions) => out.skip
        }
        law receipt_no_probe("a terminal receipt is reported without a probe") {
            (receipt == ReadState::Present) => !out.lease
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn ListClassifySloppy {
        inputs { meta: ReadState, receipt: ReadState, ready: ReadState, session: bool, sessions: bool }
        returns {
            skip: bool = (meta == ReadState::Unreadable || receipt == ReadState::Unreadable || ready == ReadState::Unreadable)
                || (meta == ReadState::Empty && receipt == ReadState::Empty && ready == ReadState::Empty)
                || (session && meta == ReadState::Present && !sessions)
                || (!(session && meta == ReadState::Present) && sessions),
            lease: bool = !((meta == ReadState::Unreadable || receipt == ReadState::Unreadable || ready == ReadState::Unreadable)
                || (meta == ReadState::Empty && receipt == ReadState::Empty && ready == ReadState::Empty)
                || (session && meta == ReadState::Present && !sessions)
                || (!(session && meta == ReadState::Present) && sessions))
                && receipt == ReadState::Empty,
        }
        law starting_not_probed("a job still starting is never lease-probed") {
            (ready == ReadState::Empty) => !out.lease
        }
    }
}

fn classify_held() -> Agreement {
    let states = [ReadState::Unreadable, ReadState::Empty, ReadState::Present];
    let id = "a".repeat(32);
    let mut checked = 0usize;
    let make_res = |s: ReadState, present: &str| match s {
        ReadState::Unreadable => Err(ErrInfo::new(1, "x")),
        ReadState::Empty => Ok(String::new()),
        ReadState::Present => Ok(present.to_string()),
    };
    for &meta in &states {
        for &receipt in &states {
            for &ready in &states {
                for session in [false, true] {
                    for sessions in [false, true] {
                        let m = real::meta(
                            "",
                            "1",
                            if session { "session" } else { "durable" },
                            false,
                        );
                        let p = real::classify(
                            &id,
                            &make_res(meta, &m),
                            &make_res(receipt, r#"{"state":"exited","exitCode":0}"#),
                            &make_res(ready, "ready"),
                            sessions,
                        );
                        let want = ListClassify::run(&ListClassifyInput {
                            meta,
                            receipt,
                            ready,
                            session,
                            sessions,
                        });
                        let got = (
                            matches!(p, real::Probe::Skip),
                            matches!(p, real::Probe::Lease(_)),
                            matches!(p, real::Probe::Known(_)),
                        );
                        if got != (want.skip, want.lease, want.known) {
                            return Agreement::fail(checked, "classify mismatch");
                        }
                        checked += 1;
                    }
                }
            }
        }
    }
    Agreement::exhaustive(checked)
}

// ---- Label -----------------------------------------------------------------

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn LabelRule {
        inputs { length: Nat, printable: bool }
        returns {
            ok: bool = length >= 1 && length <= 120 && printable,
        }
        law unprintable_refused("rejected_label_is_never_stored: an unprintable one") {
            !printable => !out.ok
        }
        law bounds_enforced("nor one past 120 characters, nor an empty one") {
            (length > 120 || length == 0) => !out.ok
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn LabelRuleSloppy {
        inputs { length: Nat, printable: bool }
        returns {
            ok: bool = length >= 1 && length <= 121 && printable,
        }
        law bounds_enforced("nor one past 120 characters, nor an empty one") {
            (length > 120 || length == 0) => !out.ok
        }
    }
}

fn is_printable(c: char) -> bool {
    let n = c as u32;
    n >= 32 && n != 127 && !(128..=159).contains(&n) && n != 8232 && n != 8233
}

fn label_held() -> Agreement {
    let mut r = Rng::new(61);
    let chars = [
        'a', 'é', '🙂', ' ', '\t', '\n', '\u{007f}', '\u{0085}', '\u{2028}', '\u{2029}', 'Z',
        '\u{00a0}',
    ];
    let mut checked = 0usize;
    for _ in 0..4000 {
        let n_pool = [0usize, 1, 119, 120, 121, r.next(130)];
        let n = n_pool[r.next(n_pool.len())];
        let mut text = String::new();
        for _ in 0..n {
            let ch = if r.next(8) == 0 {
                chars[r.next(chars.len())]
            } else {
                chars[r.next(2)]
            };
            text.push(ch);
        }
        let length = text.chars().count() as u64;
        let printable = text.chars().all(is_printable);
        let want = LabelRule::run(&LabelRuleInput { length, printable }).ok;
        let got = real::label_checked(&text).is_ok();
        if got != want {
            return Agreement::fail(checked, format!("label_checked({text:?})"));
        }
        checked += 1;
    }
    let _ = LABEL_MAX;
    Agreement::ok(checked)
}

// ---- Session child reaches worker -----------------------------------------

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn ReachWorker {
        inputs { longest: Nat, nul: bool }
        returns {
            starts: bool = longest <= 4096 && !nul,
        }
        law too_long("a command with an entry past 4096 bytes never starts") {
            (longest > 4096) => !out.starts
        }
        law has_nul("nor one with a NUL in an entry") {
            nul => !out.starts
        }
        law otherwise_starts("every other command starts") {
            (longest <= 4096 && !nul) => out.starts
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn ReachWorkerSloppy {
        inputs { longest: Nat, nul: bool }
        returns {
            starts: bool = longest <= 4097 && !nul,
        }
        law too_long("a command with an entry past 4096 bytes never starts") {
            (longest > 4096) => !out.starts
        }
    }
}

fn reach_held() -> Agreement {
    let mut r = Rng::new(67);
    let chars = ["a", "é", "€", "🙂"];
    let mut checked = 0usize;
    for _ in 0..3000 {
        let count = 1 + r.next(4);
        let mut argv = Vec::with_capacity(count);
        for _ in 0..count {
            let c = chars[r.next(chars.len())];
            let per = c.len();
            let sz_pool = [0usize, 1, 4095, 4096, 4097, r.next(5000)];
            let n = sz_pool[r.next(sz_pool.len())] / per;
            let mut s = c.repeat(n);
            if r.next(40) == 0 {
                s.push('\0');
            }
            argv.push(s);
        }
        let longest = argv.iter().map(|a| a.len()).max().unwrap_or(0) as u64;
        let nul = argv.iter().any(|a| a.contains('\0'));
        let want = ReachWorker::run(&ReachWorkerInput { longest, nul }).starts;
        let refs: Vec<&str> = argv.iter().map(String::as_str).collect();
        let got = real::reaches_worker(&refs);
        if got != want {
            return Agreement::fail(checked, "reaches_worker mismatch");
        }
        checked += 1;
    }
    let _ = WORKER_ARG_MAX;
    Agreement::ok(checked)
}

pub fn entries() -> Vec<Entry> {
    vec![
        Entry::rule(
            "jobs",
            "event ring",
            EventRing::machine(),
            EventRing::laws(),
            EventRing::step_laws(),
            vec![Broken::rule(
                "a ring that keeps every event",
                EventRingSloppy::machine(),
                EventRingSloppy::laws(),
                EventRingSloppy::step_laws(),
            )],
            vec![held(
                "Core.event (the real ring, 150 events a run)",
                ring_held,
            )],
        ),
        Entry::rule(
            "jobs",
            "save cadence",
            SaveCadence::machine(),
            SaveCadence::laws(),
            SaveCadence::step_laws(),
            vec![
                Broken::rule(
                    "a cadence that waits past its interval",
                    SaveCadenceLate::machine(),
                    SaveCadenceLate::laws(),
                    SaveCadenceLate::step_laws(),
                ),
                Broken::rule(
                    "a worker that rests longer while a change waits to be saved",
                    SaveCadenceIdle::machine(),
                    SaveCadenceIdle::laws(),
                    SaveCadenceIdle::step_laws(),
                ),
                Broken::rule(
                    "a worker process that rests until rung, though nothing rings it for a stop",
                    SaveCadenceDeaf::machine(),
                    SaveCadenceDeaf::laws(),
                    SaveCadenceDeaf::step_laws(),
                ),
            ],
            vec![
                held(
                    "Core.saveDue, Core.afterTick and Core.restFor (rule.compare)",
                    cadence_held,
                ),
                held(
                    "Core.saveDue, Core.afterTick and Core.restFor over 40-tick runs, polled and announced",
                    cadence_runs,
                ),
            ],
        ),
        Entry::rule(
            "jobs",
            "follow cursor",
            FollowCursor::machine(),
            FollowCursor::laws(),
            FollowCursor::step_laws(),
            vec![Broken::rule(
                "a follow that prints the event at its cursor again",
                FollowCursorSloppy::machine(),
                FollowCursorSloppy::laws(),
                FollowCursorSloppy::step_laws(),
            )],
            vec![held("Core.followLine (rule.compare)", follow_held)],
        ),
        Entry::decisions(
            "jobs",
            "follow end",
            FollowEnd::machine(),
            FollowEnd::laws(),
            vec![Broken::decision(
                "a follow that times out with its receipt in hand",
                FollowEndSloppy::machine(),
                FollowEndSloppy::laws().remove(0),
            )],
            vec![held_exhaustive(
                "Core.followDecision on every combination",
                end_held,
            )],
        ),
        Entry::rule(
            "jobs",
            "input queue",
            InputQueue::machine(),
            InputQueue::laws(),
            InputQueue::step_laws(),
            vec![Broken::rule(
                "a queue that takes writes after input ended",
                InputQueueSloppy::machine(),
                InputQueueSloppy::laws(),
                InputQueueSloppy::step_laws(),
            )],
            vec![held(
                "Host.enqueue and Host.dequeue on real queue files",
                queue_host_held,
            )],
        ),
        Entry::decisions(
            "jobs",
            "queue admit",
            QueueAdmit::machine(),
            QueueAdmit::laws(),
            vec![Broken::decision(
                "an admit one byte past its bound",
                QueueAdmitSloppy::machine(),
                QueueAdmitSloppy::laws().remove(0),
            )],
            vec![held("Core.admit at its bound (fun.compare)", admit_held)],
        ),
        Entry::decisions(
            "jobs",
            "list classify",
            ListClassify::machine(),
            ListClassify::laws(),
            vec![Broken::decision(
                "list probing the lease of a job still starting",
                ListClassifySloppy::machine(),
                ListClassifySloppy::laws().remove(0),
            )],
            vec![held_exhaustive(
                "Core.classify on every combination",
                classify_held,
            )],
        ),
        Entry::decisions(
            "jobs",
            "label",
            LabelRule::machine(),
            LabelRule::laws(),
            vec![Broken::decision(
                "a 121-character label accepted",
                LabelRuleSloppy::machine(),
                LabelRuleSloppy::laws().remove(0),
            )],
            vec![held("Core.labelChecked on random text", label_held)],
        ),
        Entry::decisions(
            "jobs",
            "session child reaches its worker",
            ReachWorker::machine(),
            ReachWorker::laws(),
            vec![Broken::decision(
                "a 4097-byte entry let through",
                ReachWorkerSloppy::machine(),
                ReachWorkerSloppy::laws().remove(0),
            )],
            vec![held(
                "Core.reachesWorker on random argv around the bound",
                reach_held,
            )],
        ),
    ]
}
