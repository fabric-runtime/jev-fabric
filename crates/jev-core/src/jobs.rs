use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;

use crate::codec::{self, Json};
use crate::print::{boolean, quote};
use crate::result::{fail, CoreResult};
use crate::time::read_nat;

pub const JOB_USAGE: &str = "usage: start <timeout-ms> <command> [args...] | status <id> | events <id> [after-sequence] | wait <id> <wait-timeout-ms> | stop <id> | follow <timeout-ms> <id> [after-sequence] | list | write <id> (--stdin | -- text...) | close-input <id> | read [--wait-ms N] [--base64] <id> <stdout|stderr> [offset] [max]";

pub const META_LIMIT: usize = 4096;
pub const SPOOL_LIMIT: usize = 1_048_576;
pub const LABEL_MAX: usize = 120;
pub const LABEL_ERROR: &str = "label must be 1..120 printable characters on one line";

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

pub fn public_id(id: &str, m: &str) -> String {
    if is_session(m) {
        format!("s-{}", id)
    } else {
        id.to_string()
    }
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
