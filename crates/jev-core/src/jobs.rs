use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec;
use alloc::vec::Vec;

use crate::codec::{self, Json};
use crate::print::{boolean, quote};
use crate::result::{fail, CoreResult};
use crate::time::{read_nat, read_u32};

pub const JOB_USAGE: &str = "usage: start <timeout-ms> <command> [args...] | status <id> | events <id> [after-sequence] | wait <id> <wait-timeout-ms> | stop <id> | follow <timeout-ms> <id> [after-sequence] | list | write <id> (--stdin | -- text...) | close-input <id> | read [--wait-ms N] [--base64] <id> <stdout|stderr> [offset] [max]";

pub const META_LIMIT: usize = 4096;
pub const SPOOL_LIMIT: usize = 1_048_576;
pub const LABEL_MAX: usize = 120;
pub const LABEL_ERROR: &str = "label must be 1..120 printable characters on one line";
pub const QUEUE_MAX: usize = 1_048_576;
pub const RING_SIZE: usize = 64;
pub const WORKER_ARG_MAX: usize = 4096;

pub const SAVE_INTERVAL: u32 = 4;
pub const TICK_MS: u64 = 25;
pub const REST_MAX_MS: u64 = 100;
pub const QUIET_MAX: u32 = 2;

/// C0 and C1 controls, DEL, and Unicode line/paragraph separators are not printable.
pub const fn printable(code: u32) -> bool {
    code >= 32
        && code != 127
        && (code < 128 || code > 159)
        && code != 8232
        && code != 8233
}

pub fn label_checked(text: &str) -> CoreResult<String> {
    let mut count = 0usize;
    for ch in text.chars() {
        if !printable(ch as u32) {
            return fail(2, LABEL_ERROR);
        }
        count += 1;
    }
    if (1..=LABEL_MAX).contains(&count) {
        Ok(text.to_string())
    } else {
        fail(2, LABEL_ERROR)
    }
}

pub fn optional_label(text: &str) -> CoreResult<String> {
    if text.is_empty() {
        Ok(String::new())
    } else {
        label_checked(text)
    }
}

pub fn label_field(label: &str) -> String {
    if label.is_empty() {
        String::new()
    } else {
        format!(",\"label\":{}", quote(label))
    }
}

pub fn meta(label: &str, started: &str, lifetime: &str, interactive: bool) -> String {
    meta_with_spool(label, started, lifetime, interactive, SPOOL_LIMIT as u64)
}

pub fn meta_with_spool(
    label: &str,
    started: &str,
    lifetime: &str,
    interactive: bool,
    spool_bytes: u64,
) -> String {
    let input = if interactive {
        ",\"input\":\"pipe\""
    } else {
        ""
    };
    let spool = if spool_bytes != SPOOL_LIMIT as u64 {
        format!(",\"spoolLimitBytes\":{}", spool_bytes)
    } else {
        String::new()
    };
    format!(
        "{{\"schemaVersion\":1,\"startedAt\":{}{},\"lifetime\":{}{}{}}}",
        started,
        label_field(label),
        quote(lifetime),
        input,
        spool
    )
}

pub fn meta_spool_limit(m: &str) -> u64 {
    match codec::field(&document(m), "spoolLimitBytes") {
        Some(Json::Num(lex)) => match read_nat(lex) {
            Some(n) if (crate::spool::RING..=crate::spool::RING_MAX).contains(&n) => n,
            _ => crate::spool::RING,
        },
        _ => crate::spool::RING,
    }
}

pub fn document(text: &str) -> Json {
    codec::read(text).unwrap_or(Json::Null)
}

fn text_of(found: Option<&Json>) -> &str {
    match found {
        Some(Json::Str(s)) => s.as_str(),
        _ => "",
    }
}

fn number_of(found: Option<&Json>) -> &str {
    match found {
        Some(Json::Num(lex)) => lex.as_str(),
        _ => "",
    }
}

fn state_of(found: Option<&Json>) -> &str {
    match found {
        Some(Json::Str(s)) => s.as_str(),
        _ => "failed",
    }
}

fn exit_of(found: Option<&Json>) -> &str {
    match found {
        Some(Json::Num(lex)) => lex.as_str(),
        _ => "null",
    }
}

pub fn meta_label(m: &str) -> String {
    text_of(codec::field(&document(m), "label")).to_string()
}

pub fn meta_lifetime(m: &str) -> &'static str {
    if text_of(codec::field(&document(m), "lifetime")) == "session" {
        "session"
    } else {
        "durable"
    }
}

pub fn is_session(m: &str) -> bool {
    meta_lifetime(m) == "session"
}

pub fn meta_interactive(m: &str) -> bool {
    text_of(codec::field(&document(m), "input")) == "pipe"
}

pub fn public_id(id: &str, m: &str) -> String {
    if is_session(m) {
        format!("s-{}", id)
    } else {
        id.to_string()
    }
}

pub fn identity(id: &str, m: &str) -> String {
    format!(
        "\"id\":{}{},\"lifetime\":{}",
        quote(&public_id(id, m)),
        label_field(&meta_label(m)),
        quote(meta_lifetime(m))
    )
}

pub fn with_id(id: &str, m: &str, receipt: &str) -> String {
    let mut chars = receipt.chars();
    if chars.next().is_none() {
        return "{}".to_string();
    }
    let rest: &str = chars.as_str();
    format!(
        "{{{},{},{}",
        identity(id, m),
        format!("\"spoolLimitBytes\":{}", meta_spool_limit(m)),
        rest
    )
}

pub fn failed(id: &str, m: &str, message: &str) -> String {
    with_id(
        id,
        m,
        &format!(
            "{{\"schemaVersion\":1,\"state\":\"failed\",\"exitCode\":null,\"error\":{}}}",
            quote(message)
        ),
    )
}

pub fn running(id: &str, m: &str) -> String {
    format!(
        "{{\"schemaVersion\":1,{},\"state\":\"running\",\"spoolLimitBytes\":{}}}",
        identity(id, m),
        meta_spool_limit(m)
    )
}

pub fn receipt_state(receipt: &str) -> String {
    state_of(codec::field(&document(receipt), "state")).to_string()
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Entry {
    pub id: String,
    pub state: String,
    pub label: String,
    pub started: String,
    pub exit: String,
    pub session: bool,
}

pub fn settled(id: &str, m: &str, receipt: &str) -> Entry {
    let info = document(m);
    let doc = document(receipt);
    Entry {
        id: public_id(id, m),
        state: state_of(codec::field(&doc, "state")).to_string(),
        label: text_of(codec::field(&info, "label")).to_string(),
        started: number_of(codec::field(&info, "startedAt")).to_string(),
        exit: exit_of(codec::field(&doc, "exitCode")).to_string(),
        session: is_session(m),
    }
}

pub fn unsettled(id: &str, m: &str, state: &str, exit: &str) -> Entry {
    let info = document(m);
    Entry {
        id: public_id(id, m),
        state: state.to_string(),
        label: text_of(codec::field(&info, "label")).to_string(),
        started: number_of(codec::field(&info, "startedAt")).to_string(),
        exit: exit.to_string(),
        session: is_session(m),
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Probe {
    Skip,
    Known(Entry),
    Lease(String),
}

pub fn classify(
    id: &str,
    m: &CoreResult<String>,
    receipt: &CoreResult<String>,
    ready: &CoreResult<String>,
    sessions: bool,
) -> Probe {
    let (Ok(m), Ok(receipt), Ok(ready)) = (m, receipt, ready) else {
        return Probe::Skip;
    };
    let empty = m.is_empty() && receipt.is_empty() && ready.is_empty();
    if empty || is_session(m) != sessions {
        return Probe::Skip;
    }
    if !receipt.is_empty() {
        Probe::Known(settled(id, m, receipt))
    } else if ready.is_empty() {
        Probe::Known(unsettled(id, m, "starting", ""))
    } else {
        Probe::Lease(m.clone())
    }
}

pub fn dead(id: &str, m: &str, receipt: &CoreResult<String>) -> Option<Entry> {
    let Ok(r) = receipt else { return None };
    if r.is_empty() {
        Some(unsettled(id, m, "failed", "null"))
    } else {
        Some(settled(id, m, r))
    }
}

pub fn started_at(e: &Entry) -> u64 {
    read_nat(&e.started).unwrap_or(0)
}

pub fn entry_json(e: &Entry) -> String {
    let mut out = format!(
        "{{\"id\":{},\"state\":{}{}",
        quote(&e.id),
        quote(&e.state),
        label_field(&e.label)
    );
    if e.session {
        out.push_str(",\"lifetime\":\"session\"");
    }
    if !e.started.is_empty() {
        out.push_str(",\"startedAt\":");
        out.push_str(&e.started);
    }
    if !e.exit.is_empty() {
        out.push_str(",\"exitCode\":");
        out.push_str(&e.exit);
    }
    out.push('}');
    out
}

pub fn list_json(entries: &[Entry], truncated: bool) -> String {
    let mut sorted = entries.to_vec();
    sorted.sort_by(|a, b| started_at(b).cmp(&started_at(a)));
    let items: Vec<String> = sorted.iter().map(entry_json).collect();
    format!(
        "{{\"jobs\":[{}],\"truncated\":{}}}",
        items.join(","),
        boolean(truncated)
    )
}

// ---- follow -----------------------------------------------------------------

/// Each event line starts with `{"sequence":N,` (a 12-char prefix before N).
pub fn sequence(line: &str) -> Option<u32> {
    let head = line.split(',').next()?;
    let mut chars = head.chars();
    for _ in 0..12 {
        chars.next()?;
    }
    read_u32(chars.as_str())
}

pub fn pending(lines: &[&str], after: u32) -> bool {
    lines.iter().any(|l| sequence(l).is_some_and(|n| n > after))
}

pub fn loss_json(after: u32, next: u32) -> String {
    format!("{{\"type\":\"follow.loss\",\"after\":{},\"next\":{}}}", after, next)
}

pub fn end_json(reason: &str, next: u32, receipt: &str) -> String {
    format!(
        "{{\"type\":\"follow.end\",\"reason\":{},\"next\":{},\"receipt\":{}}}",
        quote(reason),
        next,
        receipt
    )
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Followed {
    pub cursor: u32,
    pub outs: Vec<String>,
}

pub fn follow_line(line: &str, cursor: u32) -> Followed {
    let Some(next) = sequence(line) else {
        return Followed {
            cursor,
            outs: Vec::new(),
        };
    };
    if next <= cursor {
        return Followed {
            cursor,
            outs: Vec::new(),
        };
    }
    let skipped = next > cursor.wrapping_add(1);
    let outs = if skipped {
        vec![loss_json(cursor, next), line.to_string()]
    } else {
        vec![line.to_string()]
    };
    Followed { cursor: next, outs }
}

pub fn follow(lines: &[&str], mut cursor: u32) -> Followed {
    let mut outs = Vec::new();
    for &line in lines {
        let f = follow_line(line, cursor);
        cursor = f.cursor;
        outs.extend(f.outs);
    }
    Followed { cursor, outs }
}

pub const fn follow_fuel(duration: u64) -> u64 {
    duration / 25 + 64
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum FollowDecision {
    Continue,
    Finished,
    Expired,
}

impl FollowDecision {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Continue => "continue",
            Self::Finished => "finished",
            Self::Expired => "expired",
        }
    }
}

pub const fn follow_decision(finished: bool, expired: bool) -> FollowDecision {
    if finished {
        FollowDecision::Finished
    } else if expired {
        FollowDecision::Expired
    } else {
        FollowDecision::Continue
    }
}

// ---- Interactive input queue & read plan ------------------------------------

pub const fn admit(closed: bool, total: usize, max: usize) -> bool {
    !closed && max >= total
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Queue {
    pub bytes: Vec<u8>,
    pub closed: bool,
}

pub fn taken_bytes(raw: &[u8]) -> Queue {
    if raw.is_empty() {
        return Queue {
            bytes: Vec::new(),
            closed: false,
        };
    }
    Queue {
        closed: raw[0] == b'C',
        bytes: raw[1..].to_vec(),
    }
}

pub fn write_json(id: &str, written: usize, closed: bool) -> String {
    format!(
        "{{\"id\":{},\"written\":{},\"closed\":{}}}",
        quote(id),
        written,
        boolean(closed)
    )
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ReadPlan {
    pub id: String,
    pub stream: String,
    pub offset: u64,
    pub max: u64,
    pub wait: u64,
    pub base64: bool,
}

const READ_USAGE: &str =
    "usage: read [--wait-ms N] [--base64] <id> <stdout|stderr> [offset] [max]";

fn nat_checked(raw: &str, message: &str) -> CoreResult<u64> {
    read_nat(raw).ok_or_else(|| crate::result::ErrInfo::new(2, message))
}

fn bounded_nat(raw: &str, low: u64, high: u64, message: &str) -> CoreResult<u64> {
    let n = nat_checked(raw, message)?;
    if (low..=high).contains(&n) {
        Ok(n)
    } else {
        fail(2, message)
    }
}

fn read_positional(args: &[String], wait: u64, base64: bool) -> CoreResult<ReadPlan> {
    if args.len() < 2 || args.len() > 4 {
        return fail(2, READ_USAGE);
    }
    let id = args[0].clone();
    let stream = args[1].as_str();
    if stream != "stdout" && stream != "stderr" {
        return fail(2, "stream must be stdout or stderr");
    }
    let offset = if let Some(raw) = args.get(2) {
        nat_checked(raw, "offset must be a byte offset")?
    } else {
        0
    };
    let max = if let Some(raw) = args.get(3) {
        bounded_nat(
            raw,
            1,
            crate::spool::READ_MAX,
            "max must be an integer from 1 to 4194304",
        )?
    } else {
        crate::spool::READ_DEFAULT
    };
    Ok(ReadPlan {
        id,
        stream: stream.to_string(),
        offset,
        max,
        wait,
        base64,
    })
}

pub fn read_plan(args: &[String]) -> CoreResult<ReadPlan> {
    let mut wait = 0u64;
    let mut base64 = false;
    let mut i = 0usize;
    loop {
        match args.get(i).map(String::as_str) {
            Some("--wait-ms") if i + 1 < args.len() => {
                wait = bounded_nat(
                    &args[i + 1],
                    1,
                    300_000,
                    "--wait-ms must be an integer from 1 to 300000",
                )?;
                i += 2;
            }
            Some("--base64") => {
                base64 = true;
                i += 1;
            }
            Some("--") => return read_positional(&args[i + 1..], wait, base64),
            _ => return read_positional(&args[i..], wait, base64),
        }
    }
}

// ---- Event ring & save cadence ----------------------------------------------

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Ring {
    pub next: u32,
    pub newest: Vec<String>,
}

impl Ring {
    pub fn empty() -> Self {
        Self {
            next: 1,
            newest: Vec::new(),
        }
    }
}

pub fn event(mut ring: Ring, kind: &str, data: &str) -> Ring {
    let line = format!(
        "{{\"sequence\":{},\"type\":{},\"data\":{}}}",
        ring.next,
        quote(kind),
        data
    );
    ring.next = ring.next.wrapping_add(1);
    ring.newest.insert(0, line);
    ring.newest.truncate(RING_SIZE);
    ring
}

pub fn lines(ring: &Ring) -> String {
    let mut out = String::new();
    for line in ring.newest.iter().rev() {
        out.push_str(line);
        out.push('\n');
    }
    out
}

pub fn started_ring(id: &str, m: &str) -> Ring {
    event(
        Ring::empty(),
        "job.started",
        &format!("{{\"id\":{}}}", quote(&public_id(id, m))),
    )
}

pub fn reaches_worker(argv: &[&str]) -> bool {
    argv.iter()
        .all(|a| !a.as_bytes().contains(&0) && a.len() <= WORKER_ARG_MAX)
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Pending {
    pub unsaved: bool,
    pub age: u32,
    pub quiet: u32,
}

pub const FIRST_PENDING: Pending = Pending {
    unsaved: false,
    age: SAVE_INTERVAL,
    quiet: 0,
};

pub const fn save_due(p: Pending, changed: bool, finished: bool) -> bool {
    (p.unsaved || changed) && !finished && p.age >= SAVE_INTERVAL
}

pub const fn after_tick(p: Pending, changed: bool, saved: bool) -> Pending {
    let unsaved = if saved { false } else { p.unsaved || changed };
    let age = if saved {
        1
    } else if p.age < SAVE_INTERVAL {
        p.age + 1
    } else {
        SAVE_INTERVAL
    };
    let quiet = if changed {
        0
    } else if p.quiet < QUIET_MAX {
        p.quiet + 1
    } else {
        QUIET_MAX
    };
    Pending {
        unsaved,
        age,
        quiet,
    }
}

pub const fn rest_ms(p: Pending) -> u64 {
    if p.unsaved || p.quiet == 0 {
        TICK_MS
    } else if p.quiet == 1 {
        2 * TICK_MS
    } else {
        REST_MAX_MS
    }
}

pub const fn rest_for(p: Pending, announced: bool) -> Option<u64> {
    if announced && !p.unsaved && p.quiet == QUIET_MAX {
        None
    } else {
        Some(rest_ms(p))
    }
}

pub const fn poll_delay(n: usize) -> u64 {
    match n {
        0 => 1,
        1 => 2,
        2 => 5,
        3 => 10,
        _ => TICK_MS,
    }
}

pub const fn control_fuel(timeout: u64) -> u32 {
    ((timeout / 25) as u32).wrapping_add(4096)
}
