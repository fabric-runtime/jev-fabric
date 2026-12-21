use crate::result::{fail, CoreResult};
use crate::text::{cp_length, is_ascii_digits, strip_leading_zeros};

pub const WORK_DEFAULT: u64 = 3_600_000;
pub const JEV_DEFAULT: u64 = 30_000;
pub const WAIT_DEFAULT: u64 = 30_000;
pub const WATCH_DEFAULT: u64 = 5_000;
pub const JOB_MAX: u64 = 86_400_000;

pub const TIMEOUT_ERROR: &str = "timeout must be an integer within the operation limit";

pub fn checked(ms: u64, valid: bool) -> CoreResult<u64> {
    if valid {
        Ok(ms)
    } else {
        fail(2, TIMEOUT_ERROR)
    }
}

pub fn parsed(value: Option<u64>, max: u64) -> CoreResult<u64> {
    match value {
        None => fail(2, TIMEOUT_ERROR),
        Some(v) => checked(v, v >= 1 && v <= max),
    }
}

/// One or more ASCII digits whose value fits in 32 bits.
pub fn read_u32(s: &str) -> Option<u32> {
    if !is_ascii_digits(s) {
        return None;
    }
    let trimmed = strip_leading_zeros(s);
    if trimmed.len() > 10 {
        return None;
    }
    let n: u64 = if trimmed.is_empty() {
        0
    } else {
        trimmed.parse().ok()?
    };
    if n <= u32::MAX as u64 {
        Some(n as u32)
    } else {
        None
    }
}

/// ASCII digits whose value (leading zeros dropped) fits in 48 bits (`2^48 - 1`).
pub fn read_nat(s: &str) -> Option<u64> {
    if !is_ascii_digits(s) {
        return None;
    }
    let t = strip_leading_zeros(s);
    if !(t.len() < 15 || (t.len() == 15 && t <= "281474976710655")) {
        return None;
    }
    if t.is_empty() {
        Some(0)
    } else {
        t.parse().ok()
    }
}

/// Leading zeros dropped, then at most 8 characters, within `1..=max`.
pub fn parse(raw: &str, max: u64) -> CoreResult<u64> {
    let t = strip_leading_zeros(raw);
    if cp_length(t) > 8 {
        return fail(2, TIMEOUT_ERROR);
    }
    parsed(read_u32(t).map(u64::from), max)
}

/// Empty setting uses `fallback`; any other must parse within `1..=max`.
pub fn config(raw: &str, fallback: u64, max: u64) -> CoreResult<u64> {
    if raw.is_empty() {
        Ok(fallback)
    } else {
        parse(raw, max)
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Budget {
    pub started: u64,
    pub duration: u64,
}

pub const fn sub(a: u64, b: u64) -> u64 {
    a.saturating_sub(b)
}

pub const fn remaining(budget: Budget, now: u64) -> u64 {
    sub(budget.duration, sub(now, budget.started))
}

/// Local cap applies before narrowing to u32.
pub const fn cap(left: u64, local: u64) -> u32 {
    let m = if left < local { left } else { local };
    m as u32
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn timeout_bounds() {
        assert_eq!(parse("0", WORK_DEFAULT).unwrap_err().code, 2);
        assert_eq!(parse("000100", WORK_DEFAULT).unwrap(), 100);
        assert_eq!(parse("86400000", JOB_MAX).unwrap(), 86_400_000);
        assert!(parse("86400001", JOB_MAX).is_err());
        assert_eq!(config("", WORK_DEFAULT, WORK_DEFAULT).unwrap(), WORK_DEFAULT);
        assert_eq!(cap((1u64 << 32) + 5, 100), 100);
    }
}
