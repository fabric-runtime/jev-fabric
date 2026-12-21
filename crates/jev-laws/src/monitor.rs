//! The watch monitor (`crates/jev-core/src/monitor.rs`): a finished job, the
//! output limit and the deadline each stop the watch and nothing else does; a
//! stream never emits past 1024 lines nor holds a batch of 32; a disabled or
//! unmatched filter emits nothing; a consecutive duplicate, a blank line or
//! one without the literal is never emitted; a partial line never passes 4096
//! characters and a clipped one never grows; the cursor never goes back,
//! replays change nothing, and every loss counted is disclosed by exactly one
//! `monitor.loss` record.

use gdp_wired::prelude::*;
use jev_core::codec;
use jev_core::jev_core as jev_policy;
use jev_core::monitor as real;
use jev_core::print::quote;
use jev_core::text::cp_length;

use crate::kit::{held, Agreement, Broken, Entry, Rng};

const TOTAL_MAX: u64 = 1024;
const BATCH_MAX: u64 = 32;
const LINE_MAX: u64 = 4096;

// ---- Watch stop ------------------------------------------------------------

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn WatchStop {
        inputs { finished: bool, receipt: bool, lines: Nat, elapsed: Nat, duration: Nat }
        returns {
            finish: bool = finished || receipt,
            limit: bool = !(finished || receipt) && lines >= 1024,
            deadline: bool = !(finished || receipt) && !(lines >= 1024) && elapsed >= duration,
            terminal: bool = finished || receipt,
            poll: bool = !(finished || receipt) && !(lines >= 1024) && !(elapsed >= duration),
        }
        law terminal_never_polls("terminal_monitor_never_polls: a finished job stops the watch as terminal") {
            (finished || receipt) => (out.finish && out.terminal && !out.poll)
        }
        law limited_never_polls("limited_monitor_never_polls: 1024 lines stop a running watch, not terminal") {
            (!(finished || receipt) && lines >= 1024) => (out.limit && !out.terminal && !out.poll)
        }
        law expired_never_polls("expired_monitor_never_polls: at its deadline a watch stops") {
            (elapsed >= duration) => !out.poll
        }
        law poll_conditions("a watch polls only while running, under its limit and before its deadline") {
            out.poll => (!(finished || receipt) && lines < 1024 && elapsed < duration)
        }
        law exclusive("one stop reason at a time") {
            !(out.finish && out.limit)
                && !(out.finish && out.deadline)
                && !(out.limit && out.deadline)
                && (out.poll => !(out.finish || out.limit || out.deadline))
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn WatchStopSloppy {
        inputs { finished: bool, receipt: bool, lines: Nat, elapsed: Nat, duration: Nat }
        returns {
            finish: bool = finished || receipt,
            limit: bool = !(finished || receipt) && lines >= 1024,
            deadline: bool = !(finished || receipt) && !(lines >= 1024) && elapsed > duration,
            terminal: bool = finished || receipt,
            poll: bool = !(finished || receipt) && !(lines >= 1024) && !(elapsed > duration),
        }
        law expired_never_polls("expired_monitor_never_polls: at its deadline a watch stops") {
            (elapsed >= duration) => !out.poll
        }
    }
}

fn stop_held() -> Agreement {
    let mut r = Rng::new(71);
    let mut checked = 0usize;
    for _ in 0..6000 {
        let d_pool = [1u64, 25, 5000, 300_000, r.next(400_000) as u64];
        let duration = d_pool[r.next(d_pool.len())];
        let finished = r.next(3) == 0;
        let receipt = r.next(3) == 0;
        let l_pool = [0u64, 1, 1023, 1024, 1025, 2048, r.next(3000) as u64];
        let lines = l_pool[r.next(l_pool.len())];
        let e_pool = [
            0u64,
            duration.saturating_sub(1),
            duration,
            duration + 1,
            r.next(400_000) as u64,
        ];
        let elapsed = e_pool[r.next(e_pool.len())];
        let want = WatchStop::run(&WatchStopInput {
            finished,
            receipt,
            lines,
            elapsed,
            duration,
        });
        let summary = real::Summary {
            finished,
            lines: lines as usize,
            batches: 0,
        };
        let receipt_str = if receipt { r#"{"state":"exited"}"# } else { "" };
        let got = match real::decide(&summary, receipt_str, elapsed, duration) {
            real::Decision::Poll => (false, false, false, false, true),
            real::Decision::Stop { reason, terminal } => (
                reason.as_str() == "finished",
                reason.as_str() == "output-limit",
                reason.as_str() == "deadline",
                terminal,
                false,
            ),
        };
        if got != (want.finish, want.limit, want.deadline, want.terminal, want.poll) {
            return Agreement::fail(
                checked,
                format!("decide({finished}, {receipt}, {lines}, {elapsed}, {duration}) mismatch"),
            );
        }
        checked += 1;
    }
    Agreement::ok(checked)
}

// ---- Watch channel ---------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq, serde::Serialize, serde::Deserialize, GdpChoice)]
pub enum ChannelOp {
    Line = 0,
    Flush = 1,
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule WatchChannel {
        inputs { op: ChannelOp, hit: bool, clipped: bool }
        state { emitted: Nat = 0, pending: Nat = 0, clips: Nat = 0, batches: Nat = 0 }
        flags {
            take = op == ChannelOp::Line && hit && emitted < 1024;
            full = op == ChannelOp::Line && hit && emitted < 1024 && pending + 1 >= 32;
            flushing = op == ChannelOp::Flush && pending > 0;
        }
        step {
            emitted = if take { emitted + 1 } else { emitted };
            pending = if full || flushing { 0 } else if take { pending + 1 } else { pending };
            clips = if full || flushing { 0 } else if take && clipped { clips + 1 } else { clips };
            batches = if full || flushing { batches + 1 } else { batches };
        }
        law emitted_capped("at most 1024 lines a stream are emitted") {
            emitted <= 1024
        }
        law pending_bounded("a pending batch holds fewer than 32 lines") {
            pending < 32
        }
        law clips_le_pending("pending lines were emitted; clipped ones are among them") {
            clips <= pending && pending <= emitted
        }
        law batches_from_emitted("every batch and pending line came from lines emitted") {
            batches + pending <= emitted
        }
        step_law full_channel("full_channel_cannot_emit: a stream at 1024 lines emits nothing more") {
            when { op == ChannelOp::Line && emitted >= 1024 }
            then { after.emitted == emitted && after.pending == pending && after.batches == batches }
        }
        step_law unmatched("disabled_filter_emits_nothing: an unmatched line changes nothing") {
            when { op == ChannelOp::Line && !hit }
            then {
                after.emitted == emitted
                    && after.pending == pending
                    && after.clips == clips
                    && after.batches == batches
            }
        }
        step_law flush_empties("a flush empties the pending batch") {
            when { op == ChannelOp::Flush }
            then { after.pending == 0 && after.clips == 0 }
        }
        step_law batch_step("a batch is emitted only full, or by a flush with lines pending") {
            then {
                (after.batches > batches => after.pending == 0)
                    && after.batches <= batches + 1
            }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule WatchChannelSloppy {
        inputs { op: ChannelOp, hit: bool, clipped: bool }
        state { emitted: Nat = 0, pending: Nat = 0, clips: Nat = 0, batches: Nat = 0 }
        flags {
            take = op == ChannelOp::Line && hit;
            full = op == ChannelOp::Line && hit && pending + 1 >= 32;
            flushing = op == ChannelOp::Flush && pending > 0;
        }
        step {
            emitted = if take { emitted + 1 } else { emitted };
            pending = if full || flushing { 0 } else if take { pending + 1 } else { pending };
            clips = if full || flushing { 0 } else if take && clipped { clips + 1 } else { clips };
            batches = if full || flushing { batches + 1 } else { batches };
        }
        law emitted_capped("at most 1024 lines a stream are emitted") {
            emitted <= 1024
        }
    }
}

fn channel_held() -> Agreement {
    let mut r = Rng::new(71);
    let words = ["", " ", "m", "mm", "x", " m ", "m 1", "m 2", "abc", "\tm"];
    let mut checked = 0usize;
    for _ in 0..40 {
        let mut rule = WatchChannel::new(WatchChannelParams {}).unwrap();
        let mut ch = real::Channel::default();
        for i in 0..1400u32 {
            let op = if r.next(40) == 0 {
                ChannelOp::Flush
            } else {
                ChannelOp::Line
            };
            let text = if r.next(3) == 0 {
                words[r.next(words.len())].to_string()
            } else {
                format!("m {}", r.next(1 << 20))
            };
            let clipped = r.next(5) == 0;
            let hit = jev_policy::monitor(&text, "m", &ch.previous).is_some();
            let p = match op {
                ChannelOp::Flush => real::flush("stdout", ch),
                ChannelOp::Line => real::push(
                    "stdout",
                    ch,
                    real::Line { text, clipped },
                    i + 1,
                    "m",
                    BATCH_MAX as usize,
                ),
            };
            ch = p.channel;
            let batch_outs = p
                .outs
                .iter()
                .filter(|o| o.starts_with(r#"{"type":"monitor.batch""#))
                .count();
            if p.outs.len() != batch_outs {
                return Agreement::fail(
                    checked,
                    format!("push printed something other than batches: {:?}", p.outs),
                );
            }
            if batch_outs > 0 {
                if let Ok(v) = codec::parse(&p.outs[0]) {
                    if let Some(codec::Json::Arr(lines)) = codec::field(&v, "lines") {
                        if lines.len() > BATCH_MAX as usize {
                            return Agreement::fail(checked, "a batch of more than 32 lines");
                        }
                    }
                }
            }
            rule.step(WatchChannelInput { op, hit, clipped }).unwrap();
            checked += 1;
            let st = rule.state();
            if st.emitted != ch.emitted as u64
                || st.pending != ch.pending.lines.len() as u64
                || st.clips != ch.pending.clipped as u64
                || st.batches != ch.batches as u64
            {
                return Agreement::fail(
                    checked,
                    format!(
                        "channel mismatch: rule=({},{},{},{}) real=({},{},{},{})",
                        st.emitted,
                        st.pending,
                        st.clips,
                        st.batches,
                        ch.emitted,
                        ch.pending.lines.len(),
                        ch.pending.clipped,
                        ch.batches
                    ),
                );
            }
        }
    }
    let _ = TOTAL_MAX;
    Agreement::ok(checked)
}

// ---- Watch filter ----------------------------------------------------------

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn WatchFilter {
        inputs { allowed: bool, blank: bool, contains: bool, same: bool }
        returns {
            emit: bool = allowed && !blank && contains && !same,
        }
        law no_dup("a consecutive duplicate is never emitted twice") {
            same => !out.emit
        }
        law no_blank_or_miss("a blank line, or one without the literal, is never emitted") {
            (blank || !contains) => !out.emit
        }
        law disabled("disabled_filter_emits_nothing") {
            !allowed => !out.emit
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn WatchFilterSloppy {
        inputs { allowed: bool, blank: bool, contains: bool, same: bool }
        returns {
            emit: bool = allowed && !blank && contains,
        }
        law no_dup("a consecutive duplicate is never emitted twice") {
            same => !out.emit
        }
    }
}

fn trim_ascii_ws(s: &str) -> &str {
    s.trim_matches(|c| matches!(c, '\t' | '\n' | '\x0b' | '\x0c' | '\r' | ' '))
}

fn filter_held() -> Agreement {
    let mut r = Rng::new(73);
    let pieces = ["", " ", "\t", "ab", "a", "b", "é", "🙂", "x\n", "\x0b"];
    let literals = ["a", "ab", "é", "🙂", " "];
    let mut checked = 0usize;
    for _ in 0..8000 {
        let len = r.next(4);
        let mut text = String::new();
        for _ in 0..len {
            text.push_str(pieces[r.next(pieces.len())]);
        }
        let literal = literals[r.next(literals.len())];
        let trimmed = trim_ascii_ws(&text);
        let previous = if r.next(2) == 0 {
            trimmed.to_string()
        } else {
            pieces[r.next(pieces.len())].to_string()
        };
        let allowed = r.next(5) != 0;
        let want = WatchFilter::run(&WatchFilterInput {
            allowed,
            blank: trimmed.is_empty(),
            contains: trimmed.contains(literal),
            same: trimmed == previous,
        });
        let got = real::limited_match(&text, literal, &previous, allowed);
        if got.is_some() != want.emit || got.as_deref().is_some_and(|v| v != trimmed) {
            return Agreement::fail(
                checked,
                format!("limited_match({text:?}, {literal:?}, {previous:?})"),
            );
        }
        checked += 1;
    }
    Agreement::ok(checked)
}

// ---- Watch frame -----------------------------------------------------------

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule WatchFrame {
        inputs { add: Nat, ends: bool }
        state { len: Nat = 0, clipped: bool = false, line: Nat = 0 }
        flags {
            clips = clipped || len + add > 4096;
        }
        step {
            len = if ends { 0 } else if clipped { len } else { min(len + add, 4096) };
            clipped = clips && !ends;
            line = if ends { if clipped { len } else { min(len + add, 4096) } } else { line };
        }
        law partial_bounded("a partial line never passes 4096 characters") {
            len <= 4096
        }
        law completed_bounded("nor does a completed one") {
            line <= 4096
        }
        step_law clipped_ignores("a clipped partial line ignores further input") {
            when { clipped && !ends }
            then { after.len == len && after.clipped }
        }
        step_law completed_resets("a completed line starts the next one empty") {
            when { ends }
            then { after.len == 0 && !after.clipped }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule WatchFrameSloppy {
        inputs { add: Nat, ends: bool }
        state { len: Nat = 0, clipped: bool = false, line: Nat = 0 }
        flags {
            clips = clipped || len + add > 4096;
        }
        step {
            len = if ends { 0 } else if clipped { len } else { min(len + add, 4097) };
            clipped = clips && !ends;
            line = if ends { if clipped { len } else { min(len + add, 4097) } } else { line };
        }
        law partial_bounded("a partial line never passes 4096 characters") {
            len <= 4096
        }
    }
}

fn frame_held() -> Agreement {
    let mut r = Rng::new(79);
    let chars = ["a", "é", "🙂", " "];
    let mut checked = 0usize;
    for _ in 0..300 {
        let mut rule = WatchFrame::new(WatchFrameParams {}).unwrap();
        let mut fr = real::Frame::default();
        let mut line = 0u64;
        for _ in 0..30 {
            let n_pool = [0usize, 1, 7, 1000, 4095, 4096, 4097, r.next(9000)];
            let n = n_pool[r.next(n_pool.len())];
            let piece = chars[r.next(chars.len())].repeat(n);
            let ends = r.next(3) == 0;
            let chunk = if ends { format!("{piece}\n") } else { piece };
            let framed = real::frame_chunk(&fr, &chunk, false, LINE_MAX as usize);
            if framed.lines.len() != usize::from(ends) {
                return Agreement::fail(
                    checked,
                    format!("frame_chunk completed {} lines", framed.lines.len()),
                );
            }
            if let Some(first) = framed.lines.first() {
                line = cp_length(&first.text) as u64;
            }
            fr = framed.frame;
            rule.step(WatchFrameInput {
                add: n as u64,
                ends,
            })
            .unwrap();
            checked += 1;
            let st = rule.state();
            if st.len != cp_length(&fr.partial) as u64
                || st.clipped != fr.clipped
                || st.line != line
            {
                return Agreement::fail(
                    checked,
                    format!(
                        "frame mismatch: rule=({},{},{}) real=({},{},{})",
                        st.len,
                        st.clipped,
                        st.line,
                        cp_length(&fr.partial),
                        fr.clipped,
                        line
                    ),
                );
            }
        }
    }
    Agreement::ok(checked)
}

// ---- Watch cursor ----------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq, serde::Serialize, serde::Deserialize, GdpChoice)]
pub enum EventKind {
    Output = 0,
    LossyOutput = 1,
    Spool = 2,
    Finished = 3,
    Other = 4,
    Invalid = 5,
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule WatchCursor {
        inputs { seq: Nat, kind: EventKind }
        state { last: Nat = 0, losses: Nat = 0, notices: Nat = 0, finished: bool = false }
        flags {
            fresh = kind != EventKind::Invalid && seq > last;
            gap = kind != EventKind::Invalid && seq > last + 1;
            lossy = kind != EventKind::Invalid && seq > last
                && (kind == EventKind::LossyOutput || kind == EventKind::Spool);
        }
        step {
            last = if fresh { seq } else { last };
            losses = losses + if kind == EventKind::Invalid {
                1
            } else {
                (if gap { 1 } else { 0 }) + (if lossy { 1 } else { 0 })
            };
            notices = notices + if kind == EventKind::Invalid {
                1
            } else {
                (if gap { 1 } else { 0 }) + (if lossy { 1 } else { 0 })
            };
            finished = finished || (fresh && kind == EventKind::Finished);
        }
        law losses_disclosed("every counted loss is disclosed by exactly one monitor.loss record") {
            losses == notices
        }
        step_law cursor_mono("the cursor never goes back") {
            then { after.last >= last }
        }
        step_law replay_noop("a replay at or before the cursor changes nothing") {
            when { kind != EventKind::Invalid && seq <= last }
            then {
                after.last == last
                    && after.losses == losses
                    && (after.finished => finished)
                    && (finished => after.finished)
            }
        }
        step_law gap_counts("a sequence gap counts one loss before the event past it") {
            when { kind != EventKind::Invalid && seq > last + 1 }
            then { after.losses >= losses + 1 }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule WatchCursorSloppy {
        inputs { seq: Nat, kind: EventKind }
        state { last: Nat = 0, losses: Nat = 0, notices: Nat = 0, finished: bool = false }
        flags {
            fresh = kind != EventKind::Invalid && seq > last;
            gap = kind != EventKind::Invalid && seq > last + 1;
            lossy = kind != EventKind::Invalid && seq > last
                && (kind == EventKind::LossyOutput || kind == EventKind::Spool);
        }
        step {
            last = if fresh { seq } else { last };
            losses = losses + if kind == EventKind::Invalid {
                1
            } else {
                (if gap { 1 } else { 0 }) + (if lossy { 1 } else { 0 })
            };
            notices = notices + if gap {
                0
            } else if kind == EventKind::Invalid {
                1
            } else if lossy {
                1
            } else {
                0
            };
            finished = finished || (fresh && kind == EventKind::Finished);
        }
        law losses_disclosed("every counted loss is disclosed by exactly one monitor.loss record") {
            losses == notices
        }
    }
}

fn event_line(seq: u64, kind: EventKind) -> String {
    match kind {
        EventKind::Output => format!(
            r#"{{"sequence":{seq},"type":"process.output","data":{{"stream":"stdout","offset":0,"bytes":0,"omittedBytes":0,"text":{}}}}}"#,
            quote("m line\nm ")
        ),
        EventKind::LossyOutput => format!(
            r#"{{"sequence":{seq},"type":"process.output","data":{{"stream":"stdout","offset":0,"bytes":0,"omittedBytes":{},"text":{}}}}}"#,
            1 + (seq % 9),
            quote("m\n")
        ),
        EventKind::Spool => format!(
            r#"{{"sequence":{seq},"type":"process.spool_limit","data":{{"stream":"stderr"}}}}"#
        ),
        EventKind::Finished => format!(
            r#"{{"sequence":{seq},"type":"job.finished","data":{{"receiptAvailable":true}}}}"#
        ),
        EventKind::Other => format!(
            r#"{{"sequence":{seq},"type":"job.started","data":{{}}}}"#
        ),
        EventKind::Invalid => format!(r#"{{"sequence":{seq},"#),
    }
}

fn cursor_held() -> Agreement {
    let mut r = Rng::new(83);
    let kinds = [
        EventKind::Output,
        EventKind::LossyOutput,
        EventKind::Spool,
        EventKind::Finished,
        EventKind::Other,
        EventKind::Invalid,
    ];
    let deltas = [-2i64, -1, 0, 1, 1, 1, 2, 5];
    let mut checked = 0usize;
    for _ in 0..300 {
        let mut rule = WatchCursor::new(WatchCursorParams {}).unwrap();
        let mut m = real::Model::default();
        let mut notices = 0u64;
        for _ in 0..40 {
            let kind = kinds[r.next(kinds.len())];
            let delta = deltas[r.next(deltas.len())];
            let seq = (m.last as i64 + delta).max(0) as u64;
            let line = event_line(seq, kind);
            let step = real::consume_line(&line, m, "m", BATCH_MAX as usize);
            m = step.model;
            notices += step
                .outs
                .iter()
                .filter(|o| o.starts_with(r#"{"type":"monitor.loss""#))
                .count() as u64;
            rule.step(WatchCursorInput { seq, kind }).unwrap();
            checked += 1;
            let st = rule.state();
            if st.last != m.last as u64
                || st.losses != m.losses as u64
                || st.notices != notices
                || st.finished != m.finished
            {
                return Agreement::fail(
                    checked,
                    format!(
                        "cursor mismatch: rule=({},{},{},{}) real=({},{},{},{})",
                        st.last, st.losses, st.notices, st.finished, m.last, m.losses, notices, m.finished
                    ),
                );
            }
        }
    }
    Agreement::ok(checked)
}

pub fn entries() -> Vec<Entry> {
    vec![
        Entry::decisions(
            "monitor",
            "watch stop",
            WatchStop::machine(),
            WatchStop::laws(),
            vec![Broken::decision(
                "a watch that polls at its deadline",
                WatchStopSloppy::machine(),
                WatchStopSloppy::laws().remove(0),
            )],
            vec![held("MonitorCore.decide (fun.compare)", stop_held)],
        ),
        Entry::rule(
            "monitor",
            "watch channel",
            WatchChannel::machine(),
            WatchChannel::laws(),
            WatchChannel::step_laws(),
            vec![Broken::rule(
                "a stream without its 1024-line cap",
                WatchChannelSloppy::machine(),
                WatchChannelSloppy::laws(),
                WatchChannelSloppy::step_laws(),
            )],
            vec![held(
                "MonitorCore.push and flush (1400-line runs through the real filter)",
                channel_held,
            )],
        ),
        Entry::decisions(
            "monitor",
            "watch filter",
            WatchFilter::machine(),
            WatchFilter::laws(),
            vec![Broken::decision(
                "a filter that repeats a consecutive duplicate",
                WatchFilterSloppy::machine(),
                WatchFilterSloppy::laws().remove(0),
            )],
            vec![held(
                "MonitorCore.limited_match / Core.monitor on random text",
                filter_held,
            )],
        ),
        Entry::rule(
            "monitor",
            "watch frame",
            WatchFrame::machine(),
            WatchFrame::laws(),
            WatchFrame::step_laws(),
            vec![Broken::rule(
                "framing that clips one character late",
                WatchFrameSloppy::machine(),
                WatchFrameSloppy::laws(),
                WatchFrameSloppy::step_laws(),
            )],
            vec![held("MonitorCore.frame_chunk on random chunks", frame_held)],
        ),
        Entry::rule(
            "monitor",
            "watch cursor",
            WatchCursor::machine(),
            WatchCursor::laws(),
            WatchCursor::step_laws(),
            vec![Broken::rule(
                "an eviction counted without its monitor.loss record",
                WatchCursorSloppy::machine(),
                WatchCursorSloppy::laws(),
                WatchCursorSloppy::step_laws(),
            )],
            vec![held(
                "MonitorCore.consume_line on random event streams",
                cursor_held,
            )],
        ),
    ]
}
