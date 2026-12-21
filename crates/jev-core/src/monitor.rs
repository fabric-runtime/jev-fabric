//! Bounded watch policy (`native/MonitorCore.bend`).

use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec;
use alloc::vec::Vec;

use crate::codec::{self, Json};
use crate::jev_core;
use crate::print::{boolean, quote};
use crate::text::{cp_length, cp_take};
use crate::time::read_u32;

pub const LINE_MAX: usize = 4096;
pub const BATCH_MAX: usize = 32;
pub const TOTAL_MAX: usize = 1024;
pub const DURATION_MAX: u32 = 300_000;
pub const LITERAL_MAX: usize = 256;

pub const USAGE: &str =
    "usage: watch <id> <duration-ms> <literal>; duration 1..300000, literal 1..256 chars";

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Line {
    pub text: String,
    pub clipped: bool,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct Frame {
    pub partial: String,
    pub clipped: bool,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct Pending {
    pub lines: Vec<Line>, // newest first
    pub omitted: usize,
    pub clipped: usize,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct Channel {
    pub frame: Frame,
    pub pending: Pending,
    pub previous: String,
    pub from: u32,
    pub to: u32,
    pub emitted: usize,
    pub batches: usize,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct Model {
    pub last: u32,
    pub out: Channel,
    pub err: Channel,
    pub losses: usize,
    pub finished: bool,
}

pub struct Reading {
    pub sequence: u32,
    pub kind: String,
    pub data: Json,
}

pub struct Framed {
    pub frame: Frame,
    pub lines: Vec<Line>,
}

pub struct Produced {
    pub channel: Channel,
    pub outs: Vec<String>,
}

pub struct Step {
    pub model: Model,
    pub outs: Vec<String>,
}

pub struct Summary {
    pub finished: bool,
    pub lines: usize,
    pub batches: usize,
}

pub fn bounded(text: &str, clipped: bool, addition: &str, max: usize) -> Line {
    if clipped {
        return Line {
            text: text.to_string(),
            clipped: true,
        };
    }
    let have = cp_length(text);
    if have + cp_length(addition) <= max {
        let mut s = String::with_capacity(text.len() + addition.len());
        s.push_str(text);
        s.push_str(addition);
        Line {
            text: s,
            clipped: false,
        }
    } else {
        let take = cp_take(addition, max.saturating_sub(have));
        let mut s = String::with_capacity(text.len() + take.len());
        s.push_str(text);
        s.push_str(take);
        Line {
            text: s,
            clipped: true,
        }
    }
}

pub fn frame_chunk(frame: &Frame, text: &str, loss: bool, max: usize) -> Framed {
    let mut current = if loss { Frame::default() } else { frame.clone() };
    let parts: Vec<&str> = text.split('\n').collect();
    let mut lines = Vec::new();
    for (i, &part) in parts.iter().enumerate() {
        let line = bounded(&current.partial, current.clipped, part, max);
        if i + 1 == parts.len() {
            return Framed {
                frame: Frame {
                    partial: line.text,
                    clipped: line.clipped,
                },
                lines,
            };
        }
        lines.push(line);
        current = Frame::default();
    }
    Framed {
        frame: current,
        lines,
    }
}

pub fn line_json(l: &Line) -> String {
    format!(
        "{{\"text\":{},\"clipped\":{}}}",
        quote(&l.text),
        boolean(l.clipped)
    )
}

pub fn batch_json(
    stream: &str,
    from: u32,
    to: u32,
    omitted: usize,
    clipped: usize,
    lines: &[Line],
) -> String {
    let encoded: Vec<String> = lines.iter().map(line_json).collect();
    format!(
        "{{\"type\":\"monitor.batch\",\"stream\":{},\"first\":{},\"last\":{},\"omitted\":{},\"clipped\":{},\"lines\":[{}]}}",
        quote(stream),
        from,
        to,
        omitted,
        clipped,
        encoded.join(",")
    )
}

pub fn loss_json(stream: &str, reason: &str, count: u64) -> String {
    format!(
        "{{\"type\":\"monitor.loss\",\"stream\":{},\"reason\":{},\"count\":{}}}",
        quote(stream),
        quote(reason),
        count
    )
}

pub fn end_json(
    reason: &str,
    terminal: bool,
    lines: usize,
    batches: usize,
    losses: usize,
    elapsed: u64,
) -> String {
    format!(
        "{{\"type\":\"monitor.end\",\"reason\":{},\"terminal\":{},\"lines\":{},\"batches\":{},\"losses\":{},\"elapsedMs\":{},\"outputLimitReached\":{},\"note\":\"matched lines are observations, not semantic completion\"}}",
        quote(reason),
        boolean(terminal),
        lines,
        batches,
        losses,
        elapsed,
        boolean(lines >= TOTAL_MAX)
    )
}

pub fn flush(stream: &str, mut c: Channel) -> Produced {
    if c.pending.lines.is_empty() {
        return Produced {
            channel: c,
            outs: Vec::new(),
        };
    }
    let ordered: Vec<Line> = c.pending.lines.iter().rev().cloned().collect();
    let rec = batch_json(
        stream,
        c.from,
        c.to,
        c.pending.omitted,
        c.pending.clipped,
        &ordered,
    );
    c.pending = Pending::default();
    c.from = 0;
    c.to = 0;
    c.batches += 1;
    Produced {
        channel: c,
        outs: vec![rec],
    }
}

pub fn limited_match(text: &str, literal: &str, previous: &str, allowed: bool) -> Option<String> {
    if allowed {
        jev_core::monitor(text, literal, previous)
    } else {
        None
    }
}

pub fn push(
    stream: &str,
    mut c: Channel,
    line: Line,
    sequence: u32,
    literal: &str,
    batch: usize,
) -> Produced {
    let Some(kept) = limited_match(&line.text, literal, &c.previous, c.emitted < TOTAL_MAX) else {
        return Produced {
            channel: c,
            outs: Vec::new(),
        };
    };
    c.pending.lines.insert(
        0,
        Line {
            text: kept.clone(),
            clipped: line.clipped,
        },
    );
    if line.clipped {
        c.pending.clipped += 1;
    }
    c.previous = kept;
    if c.from == 0 {
        c.from = sequence;
    }
    c.to = sequence;
    c.emitted += 1;
    if c.pending.lines.len() >= batch {
        flush(stream, c)
    } else {
        Produced {
            channel: c,
            outs: Vec::new(),
        }
    }
}

pub fn feed(
    stream: &str,
    mut c: Channel,
    text: &str,
    sequence: u32,
    literal: &str,
    batch: usize,
    loss: bool,
) -> Produced {
    let split = frame_chunk(&c.frame, text, loss, LINE_MAX);
    c.frame = split.frame;
    let mut outs = Vec::new();
    for line in split.lines {
        let p = push(stream, c, line, sequence, literal, batch);
        c = p.channel;
        outs.extend(p.outs);
    }
    Produced { channel: c, outs }
}

fn number_field(record: &Json, key: &str) -> u32 {
    match codec::field(record, key) {
        Some(Json::Num(lex)) => read_u32(lex).unwrap_or(0),
        _ => 0,
    }
}

fn text_field<'a>(record: &'a Json, key: &str) -> &'a str {
    match codec::field(record, key) {
        Some(Json::Str(s)) => s.as_str(),
        _ => "",
    }
}

pub fn read_event(line: &str) -> Option<Reading> {
    let value = codec::read(line).ok()?;
    let sequence = number_field(&value, "sequence");
    let kind = text_field(&value, "type").to_string();
    let data = codec::field(&value, "data").cloned().unwrap_or(Json::Null);
    Some(Reading {
        sequence,
        kind,
        data,
    })
}

fn output_channel(
    is_err: bool,
    mut m: Model,
    text: &str,
    omitted: u32,
    literal: &str,
    batch: usize,
) -> Step {
    let lossy = omitted != 0;
    let stream = if is_err { "stderr" } else { "stdout" };
    let ch = if is_err {
        core::mem::take(&mut m.err)
    } else {
        core::mem::take(&mut m.out)
    };
    let fed = feed(stream, ch, text, m.last, literal, batch, lossy);
    if is_err {
        m.err = fed.channel;
    } else {
        m.out = fed.channel;
    }
    if lossy {
        m.losses += 1;
        let mut outs = Vec::with_capacity(fed.outs.len() + 1);
        outs.push(loss_json(stream, "omitted-bytes", omitted as u64));
        outs.extend(fed.outs);
        Step { model: m, outs }
    } else {
        Step {
            model: m,
            outs: fed.outs,
        }
    }
}

fn dispatch(mut m: Model, kind: &str, data: &Json, literal: &str, batch: usize) -> Step {
    match kind {
        "process.output" => {
            let stream = text_field(data, "stream");
            let text = text_field(data, "text");
            let omitted = number_field(data, "omittedBytes");
            if stream == "stderr" {
                output_channel(true, m, text, omitted, literal, batch)
            } else if stream == "stdout" {
                output_channel(false, m, text, omitted, literal, batch)
            } else {
                Step {
                    model: m,
                    outs: Vec::new(),
                }
            }
        }
        "job.finished" => {
            m.finished = true;
            Step {
                model: m,
                outs: Vec::new(),
            }
        }
        "process.spool_limit" => {
            m.losses += 1;
            Step {
                model: m,
                outs: vec![loss_json(text_field(data, "stream"), "spool-limit", 0)],
            }
        }
        _ => Step {
            model: m,
            outs: Vec::new(),
        },
    }
}

pub fn consume_line(line: &str, mut m: Model, literal: &str, batch: usize) -> Step {
    if line.is_empty() {
        return Step {
            model: m,
            outs: Vec::new(),
        };
    }
    let Some(r) = read_event(line) else {
        m.losses += 1;
        return Step {
            model: m,
            outs: vec![loss_json("*", "invalid-event", 0)],
        };
    };
    if r.sequence <= m.last {
        return Step {
            model: m,
            outs: Vec::new(),
        };
    }
    let expected = m.last.wrapping_add(1);
    let gap = r.sequence > expected;
    m.last = r.sequence;
    if gap {
        m.out.frame = Frame::default();
        m.err.frame = Frame::default();
        m.losses += 1;
    }
    let mut step = dispatch(m, &r.kind, &r.data, literal, batch);
    if gap {
        let mut outs = Vec::with_capacity(step.outs.len() + 1);
        outs.push(loss_json(
            "*",
            "replay-eviction",
            (r.sequence - expected) as u64,
        ));
        outs.extend(step.outs);
        step.outs = outs;
    }
    step
}

pub fn consume(lines: &[&str], mut m: Model, literal: &str, batch: usize) -> Step {
    let mut outs = Vec::new();
    for &line in lines {
        let s = consume_line(line, m, literal, batch);
        m = s.model;
        outs.extend(s.outs);
    }
    Step { model: m, outs }
}

fn drain_channel(
    stream: &str,
    mut c: Channel,
    literal: &str,
    batch: usize,
    terminal: bool,
) -> Produced {
    let frame = core::mem::take(&mut c.frame);
    if terminal && !frame.partial.is_empty() {
        let to = c.to;
        let pushed = push(
            stream,
            c,
            Line {
                text: frame.partial,
                clipped: frame.clipped,
            },
            to,
            literal,
            batch,
        );
        let flushed = flush(stream, pushed.channel);
        let mut outs = pushed.outs;
        outs.extend(flushed.outs);
        Produced {
            channel: flushed.channel,
            outs,
        }
    } else {
        flush(stream, c)
    }
}

pub fn drain(mut m: Model, literal: &str, terminal: bool) -> Step {
    let out = drain_channel("stdout", m.out, literal, BATCH_MAX, terminal);
    let err = drain_channel("stderr", m.err, literal, BATCH_MAX, terminal);
    m.out = out.channel;
    m.err = err.channel;
    let mut outs = out.outs;
    outs.extend(err.outs);
    Step { model: m, outs }
}

pub fn summarize(m: &Model) -> Summary {
    Summary {
        finished: m.finished,
        lines: m.out.emitted + m.err.emitted,
        batches: m.out.batches + m.err.batches,
    }
}

pub fn validate(ms: &str, literal: &str) -> Option<u32> {
    let raw = read_u32(ms)?;
    if raw < 1 || raw > DURATION_MAX {
        return None;
    }
    if !literal.is_empty() && cp_length(literal) <= LITERAL_MAX {
        Some(raw)
    } else {
        None
    }
}

pub const fn fuel(duration: u32) -> u32 {
    duration / 25 + 64
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum StopReason {
    Finished,
    OutputLimit,
    Deadline,
}

impl StopReason {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Finished => "finished",
            Self::OutputLimit => "output-limit",
            Self::Deadline => "deadline",
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Decision {
    Poll,
    Stop { reason: StopReason, terminal: bool },
}

pub fn decide(s: &Summary, receipt: &str, elapsed: u64, duration: u64) -> Decision {
    if s.finished || !receipt.is_empty() {
        Decision::Stop {
            reason: StopReason::Finished,
            terminal: true,
        }
    } else if s.lines >= TOTAL_MAX {
        Decision::Stop {
            reason: StopReason::OutputLimit,
            terminal: false,
        }
    } else if elapsed >= duration {
        Decision::Stop {
            reason: StopReason::Deadline,
            terminal: false,
        }
    } else {
        Decision::Poll
    }
}
