use alloc::format;
use alloc::string::{String, ToString};

use crate::codec::{self, Json};
use crate::time::read_nat;

pub const VERSION: u64 = 1;
pub const MARKER: &str = "{\"store\":1}\n";
pub const REFUSED_CODE: i32 = 22;

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Decision {
    Accept,
    Adopt,
    Refuse(String),
}

pub const UNREADABLE_MSG: &str =
    "storage home marker .jev-fabric-store.json is not readable by this jev-fabric";

pub fn unreadable() -> Decision {
    Decision::Refuse(UNREADABLE_MSG.to_string())
}

pub fn newer(shown: &str) -> Decision {
    Decision::Refuse(format!(
        "storage home uses store format {}; this jev-fabric supports store format 1 (upgrade jev-fabric to use it)",
        shown
    ))
}

pub fn versioned(found: u64, shown: &str) -> Decision {
    match found {
        0 => unreadable(),
        1 => Decision::Accept,
        _ => newer(shown),
    }
}

pub fn number(lex: &str) -> Decision {
    match read_nat(lex) {
        None => unreadable(),
        Some(n) => versioned(n, lex),
    }
}

pub fn parsed(text: &str) -> Decision {
    let Ok(doc) = codec::read(text) else {
        return unreadable();
    };
    match codec::field(&doc, "store") {
        Some(Json::Num(lex)) => number(lex),
        _ => unreadable(),
    }
}

pub fn missing(mutating: bool, created: bool) -> Decision {
    if mutating || created {
        Decision::Adopt
    } else {
        Decision::Accept
    }
}

pub fn marked(text: &str, created: bool, mutating: bool) -> Decision {
    if text.is_empty() {
        missing(mutating, created)
    } else {
        parsed(text)
    }
}

pub fn decide(answer: &str, mutating: bool) -> Decision {
    if answer.is_empty() {
        return missing(mutating, false);
    }
    let bytes = answer.as_bytes();
    let created = bytes[0] == b'+';
    marked(&answer[1..], created, mutating)
}
