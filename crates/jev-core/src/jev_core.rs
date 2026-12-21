//! Small safe-core policies (`native/Core.bend`): evaluation budget,
//! terminal states, receipt next-actions, and monitor line filter.

use alloc::string::{String, ToString};
use alloc::vec::Vec;

use crate::text::{cp_length, cp_take, trim};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Budget {
    pub remaining: u64,
    pub evaluations: u64,
    pub tokens: u64,
    pub limit: u64,
}

pub const fn budget(calls: u64, limit: u64) -> Budget {
    Budget {
        remaining: calls,
        evaluations: 0,
        tokens: 0,
        limit,
    }
}

pub const fn reserve(b: Budget) -> Option<Budget> {
    if b.remaining == 0 || !(b.tokens < b.limit) {
        None
    } else {
        Some(Budget {
            remaining: b.remaining - 1,
            evaluations: b.evaluations + 1,
            tokens: b.tokens,
            limit: b.limit,
        })
    }
}

pub const fn account(b: Budget, reported: u64) -> Budget {
    Budget {
        tokens: b.tokens.saturating_add(reported),
        ..b
    }
}

pub const fn within(b: Budget) -> bool {
    b.tokens <= b.limit
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum State {
    Running,
    Completed,
    Attention,
    Failed,
    Cancelled,
    TimedOut,
}

pub const fn settle(state: State, result: State) -> State {
    match state {
        State::Running => result,
        other => other,
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Receipt {
    Executed,
    Stale,
    Blocked,
    Unknown,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Next {
    Verify,
    Reobserve,
    Escalate,
    Inspect,
}

pub const fn after(receipt: Receipt) -> Next {
    match receipt {
        Receipt::Executed => Next::Verify,
        Receipt::Stale => Next::Reobserve,
        Receipt::Blocked => Next::Escalate,
        Receipt::Unknown => Next::Inspect,
    }
}

/// A trimmed, non-empty line containing `literal`, unless it repeats `previous`.
pub fn monitor(line: &str, literal: &str, previous: &str) -> Option<String> {
    let text = trim(line);
    if !text.is_empty() && text.contains(literal) && text != previous {
        Some(text.to_string())
    } else {
        None
    }
}

pub const BATCH_LINE_MAX: usize = 100;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Batch {
    pub lines: Vec<String>,
    pub omitted: usize,
    pub clipped: usize,
}

pub fn batch_push(mut b: Batch, line: &str, capacity: usize) -> Batch {
    let mut next = Vec::with_capacity(b.lines.len() + 1);
    next.push(cp_take(line, BATCH_LINE_MAX).to_string());
    next.append(&mut b.lines);
    let dropped = usize::from(next.len() > capacity);
    next.truncate(capacity);
    Batch {
        lines: next,
        omitted: b.omitted + dropped,
        clipped: b.clipped + usize::from(cp_length(line) > BATCH_LINE_MAX),
    }
}
