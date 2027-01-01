//! Small safe-core policies (`native/Core.bend`): evaluation budget,
//! terminal states, receipt next-actions, and monitor line filter.

use alloc::string::{String, ToString};
use alloc::vec::Vec;

use crate::decision::decision_core::{self, Usage};
use crate::result::{fail, CoreResult};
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

/// Pure bounded-concurrency + shared-budget state machine for `serve` sessions.
///
/// Enforces:
/// - `in_flight <= concurrency`
/// - `remaining + evaluations <= initial_calls`
/// - atomic pre-dispatch reservation (no call-count overshoot)
/// - `stopped || remaining == 0 || tokens >= limit` gates every new dispatch
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ConcurrentBudget {
    pub concurrency: u32,
    pub in_flight: u32,
    pub budget: Budget,
    pub stopped: bool,
}

impl ConcurrentBudget {
    pub const fn new(concurrency: u32, budget: Budget) -> Self {
        Self {
            concurrency,
            in_flight: 0,
            budget,
            stopped: false,
        }
    }

    pub const fn can_acquire(&self) -> bool {
        self.in_flight < self.concurrency
    }

    pub fn try_acquire_slot(&mut self) -> bool {
        if self.in_flight < self.concurrency {
            self.in_flight += 1;
            true
        } else {
            false
        }
    }

    pub fn release_slot(&mut self) {
        self.in_flight = self.in_flight.saturating_sub(1);
    }

    pub fn try_reserve(&mut self) -> Option<Budget> {
        if self.stopped {
            return None;
        }
        let next = reserve(self.budget)?;
        self.budget = next;
        Some(next)
    }

    /// Releases a reservation that failed *before* dispatch (e.g. credential
    /// lookup failed or deadline expired prior to sending). Never refunds a
    /// dispatched call, and never restores `remaining` once `stopped` or token
    /// exhaustion has gated future calls.
    pub fn abort_before_dispatch(&mut self) {
        self.budget.evaluations = self.budget.evaluations.saturating_sub(1);
        if !self.stopped && self.budget.tokens < self.budget.limit {
            self.budget.remaining = self.budget.remaining.saturating_add(1);
        }
    }

    pub fn account_decision(&mut self, u: Usage) -> (Budget, &'static str) {
        let (next, reason) = decision_core::account(self.budget, u);
        self.budget = next;
        if !reason.is_empty() || next.tokens >= next.limit {
            self.stopped = true;
        }
        (next, reason)
    }

    pub fn account_decision_speculative(&mut self, u: Usage) -> (Budget, &'static str) {
        match u {
            Usage::Known { input, output } => self.account_decision(Usage::Known { input, output }),
            Usage::Unknown => (self.budget, "unknown-usage"),
            Usage::Invalid => (self.budget, "invalid-usage"),
        }
    }

    pub fn stop_budget(&mut self) -> Budget {
        self.stopped = true;
        self.budget = decision_core::stop_budget(self.budget);
        self.budget
    }

    pub fn account_jev(&mut self, input: u64, output: u64) -> CoreResult<()> {
        const OVER: &str = "Jev reported-token budget exceeded; final request may still be billed";
        if input > self.budget.limit || output > self.budget.limit {
            self.stopped = true;
            self.budget = Budget {
                remaining: 0,
                evaluations: self.budget.evaluations,
                tokens: self.budget.limit.saturating_add(1),
                limit: self.budget.limit,
            };
            return fail(1, OVER);
        }
        let next = account(self.budget, input.saturating_add(output));
        self.budget = next;
        if within(next) {
            if next.tokens >= next.limit {
                self.stopped = true;
            }
            Ok(())
        } else {
            self.stopped = true;
            fail(1, OVER)
        }
    }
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

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn concurrent_budget_enforces_slots_and_strict_call_cap() {
        let mut cb = ConcurrentBudget::new(2, budget(3, 100));
        assert!(cb.try_acquire_slot());
        assert!(cb.try_acquire_slot());
        assert!(!cb.try_acquire_slot());
        assert!(cb.try_reserve().is_some());
        assert!(cb.try_reserve().is_some());
        assert_eq!(cb.budget.remaining, 1);
        assert_eq!(cb.budget.evaluations, 2);

        // Pre-dispatch abort restores call when not stopped.
        cb.abort_before_dispatch();
        cb.release_slot();
        assert_eq!(cb.budget.remaining, 2);
        assert_eq!(cb.budget.evaluations, 1);
        assert_eq!(cb.in_flight, 1);

        // Unknown usage stops budget and prevents abort_before_dispatch from restoring calls.
        assert!(cb.try_acquire_slot());
        assert!(cb.try_reserve().is_some());
        let (b, reason) = cb.account_decision(Usage::Unknown);
        assert_eq!(reason, "unknown-usage");
        assert_eq!(b.remaining, 0);
        assert!(cb.stopped);
        assert!(cb.try_reserve().is_none());

        cb.abort_before_dispatch();
        assert_eq!(cb.budget.remaining, 0);
        assert_eq!(cb.budget.evaluations, 1);
    }

    #[test]
    fn concurrent_budget_token_overshoot_gates_future_calls() {
        let mut cb = ConcurrentBudget::new(4, budget(10, 50));
        assert!(cb.try_reserve().is_some());
        assert!(cb.try_reserve().is_some());
        let (b, reason) = cb.account_decision(Usage::Known { input: 40, output: 20 });
        assert_eq!(reason, "reported-token-limit");
        assert_eq!(b.remaining, 0);
        assert_eq!(b.tokens, 51);
        assert!(cb.stopped);
        assert!(cb.try_reserve().is_none());
    }
}
