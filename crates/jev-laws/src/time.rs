//! Deadlines (`crates/jev-core/src/time.rs`): a refused timeout never becomes a
//! limit, an unset setting is the default, a budget's elapsed time is
//! subtracted and never renewed, and a local cap applies before narrowing.

use gdp_wired::prelude::*;
use jev_core::time as real;

use crate::kit::{held, Agreement, Broken, Entry, Rng};

const JOB_MAX: u64 = 86_400_000;

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn ParsedTimeout {
        params { max: Nat }
        inputs { given: bool, ms: Nat }
        returns {
            ok: bool = given && ms >= 1 && ms <= max,
            limit: Nat = if given && ms >= 1 && ms <= max { ms } else { 0 },
        }
        law denied_never_limit("denied_timeout_never_becomes_a_limit: no limit outside 1..max") {
            out.ok => (out.limit >= 1 && out.limit <= max)
        }
        law missing_refused("a value not given is refused") {
            !given => !out.ok
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn ParsedTimeoutSloppy {
        params { max: Nat }
        inputs { given: bool, ms: Nat }
        returns {
            ok: bool = given && ms <= max,
            limit: Nat = if given && ms <= max { ms } else { 0 },
        }
        law denied_never_limit("denied_timeout_never_becomes_a_limit: no limit outside 1..max") {
            out.ok => (out.limit >= 1 && out.limit <= max)
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn ConfigTimeout {
        params { max: Nat }
        inputs { set: bool, parsed_ok: bool, parsed_ms: Nat, fallback: Nat }
        returns {
            ok: bool = !set || parsed_ok,
            limit: Nat = if !set { fallback } else { parsed_ms },
        }
        law omitted_uses_default("omitted_configuration_uses_default: an unset setting is the default") {
            !set => (out.ok && out.limit == fallback)
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn ConfigTimeoutSloppy {
        params { max: Nat }
        inputs { set: bool, parsed_ok: bool, parsed_ms: Nat, fallback: Nat }
        returns {
            ok: bool = !set || parsed_ok,
            limit: Nat = if !set { if parsed_ok { parsed_ms } else { fallback } } else { parsed_ms },
        }
        law omitted_uses_default("omitted_configuration_uses_default: an unset setting is the default") {
            !set => (out.ok && out.limit == fallback)
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule BudgetRule {
        params { duration: Nat }
        inputs { dt: Nat, renew: bool }
        state { elapsed: Nat = 0, left: Nat = duration }
        step {
            elapsed = elapsed + dt;
            left = duration - (elapsed + dt);
        }
        law left_is_diff("what is left is the duration less the time elapsed") {
            left == duration - elapsed
        }
        law left_bounded("what is left never passes the duration") {
            left <= duration
        }
        step_law monotonic("elapsed_time_is_subtracted_not_renewed: what is left never grows") {
            then { after.left <= left }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule BudgetRuleSloppy {
        params { duration: Nat }
        inputs { dt: Nat, renew: bool }
        state { elapsed: Nat = 0, left: Nat = duration }
        step {
            elapsed = if renew { 0 } else { elapsed + dt };
            left = duration - (if renew { 0 } else { elapsed + dt });
        }
        law left_is_diff("what is left is the duration less the time elapsed") {
            left == duration - elapsed
        }
        law left_bounded("what is left never passes the duration") {
            left <= duration
        }
        step_law monotonic("elapsed_time_is_subtracted_not_renewed: what is left never grows") {
            then { after.left <= left }
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn LocalCap {
        inputs { left: Nat, local: Nat }
        returns {
            ms: Nat = min(left, local),
        }
        law capped("local_cap_is_applied_before_narrowing: never above the local cap") {
            out.ms <= local
        }
        law within_left("never above what is left") {
            out.ms <= left
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn LocalCapSloppy {
        inputs { left: Nat, local: Nat }
        returns {
            ms: Nat = left,
        }
        law capped("local_cap_is_applied_before_narrowing: never above the local cap") {
            out.ms <= local
        }
    }
}

fn parsed_held() -> Agreement {
    let mut r = Rng::new(29);
    let params = ParsedTimeoutParams { max: 3_600_000 };
    let mut checked = 0usize;
    for _ in 0..4000 {
        let given = r.next(4) != 0;
        let ms_pool = [
            0u64,
            1,
            2,
            3_599_999,
            3_600_000,
            3_600_001,
            86_400_000,
            86_400_001,
            r.next(5_000_000) as u64,
        ];
        let ms = ms_pool[r.next(ms_pool.len())];
        let want = ParsedTimeout::run(&params, &ParsedTimeoutInput { given, ms });
        let got = real::parsed(if given { Some(ms) } else { None }, 3_600_000);
        let (got_ok, got_limit) = match got {
            Ok(v) => (true, v),
            Err(_) => (false, 0),
        };
        if got_ok != want.ok || got_limit != want.limit {
            return Agreement::fail(
                checked,
                format!("parsed({given}, {ms}): got ({got_ok}, {got_limit}) vs ({}, {})", want.ok, want.limit),
            );
        }
        checked += 1;
    }
    Agreement::ok(checked)
}

fn parse_held() -> Agreement {
    let mut r = Rng::new(31);
    let pieces = [
        "0", "00", "1", "5", "60", "3600000", "3600001", "86400000", "4294967297", "-1", "1.5",
        "+", " ", "x", "٣",
    ];
    let mut checked = 0usize;
    for _ in 0..5000 {
        let len = r.next(4);
        let mut raw = String::new();
        for _ in 0..len {
            raw.push_str(pieces[r.next(pieces.len())]);
        }
        for max in [100u64, 300_000, 3_600_000, JOB_MAX] {
            let trimmed = raw.trim_start_matches('0');
            let value = if trimmed.chars().count() <= 8 {
                real::read_u32(trimmed).map(|v| v as u64)
            } else {
                None
            };
            let want = ParsedTimeout::run(
                &ParsedTimeoutParams { max },
                &ParsedTimeoutInput {
                    given: value.is_some(),
                    ms: value.unwrap_or(0),
                },
            );
            let got = real::parse(&raw, max);
            match got {
                Ok(v) => {
                    if !want.ok || v != want.limit {
                        return Agreement::fail(checked, format!("parse({raw:?}, {max}) = Ok({v})"));
                    }
                }
                Err(e) => {
                    if want.ok {
                        return Agreement::fail(checked, format!("parse({raw:?}, {max}) = Err({})", e.code));
                    }
                    if e.code != 2 {
                        return Agreement::fail(checked, format!("parse({raw:?}) refused with {}", e.code));
                    }
                }
            }
            checked += 1;
        }
    }
    Agreement::ok(checked)
}

fn config_held() -> Agreement {
    let mut r = Rng::new(37);
    let max = 3_600_000u64;
    let params = ConfigTimeoutParams { max };
    let mut checked = 0usize;
    for _ in 0..3000 {
        let set = r.next(2) == 0;
        let parsed_ms = 1 + r.next(3_600_000) as u64;
        let parsed_ok = if set { r.next(2) == 0 } else { false };
        let fallback = r.next(4_000_000) as u64;
        let raw = if !set {
            String::new()
        } else if parsed_ok && parsed_ms >= 1 && parsed_ms <= max {
            parsed_ms.to_string()
        } else {
            "junk".to_string()
        };
        let want = ConfigTimeout::run(
            &params,
            &ConfigTimeoutInput {
                set,
                parsed_ok,
                parsed_ms,
                fallback,
            },
        );
        let got = real::config(&raw, fallback, max);
        let (got_ok, got_limit) = match got {
            Ok(v) => (true, v),
            Err(_) => (false, parsed_ms),
        };
        if got_ok != want.ok || got_limit != want.limit {
            return Agreement::fail(
                checked,
                format!("config({raw:?}, {fallback}, {max}): got ({got_ok}, {got_limit}) vs ({}, {})", want.ok, want.limit),
            );
        }
        checked += 1;
    }
    Agreement::ok(checked)
}

fn budget_held() -> Agreement {
    let mut r = Rng::new(41);
    let mut checked = 0usize;
    for _ in 0..400 {
        let duration = r.next(200) as u64;
        let mut rule = BudgetRule::new(BudgetRuleParams { duration }).unwrap();
        let mut elapsed = 0u64;
        let mut left = real::remaining(real::Budget { started: 1000, duration }, 1000);
        if rule.state().elapsed != elapsed || rule.state().left != left {
            return Agreement::fail(checked, "budget init mismatch");
        }
        for _ in 0..12 {
            let dt = r.next(50) as u64;
            let renew = r.next(2) == 0;
            rule.step(BudgetRuleInput { dt, renew }).unwrap();
            let now = 1000 + elapsed + dt;
            elapsed = now - 1000;
            left = real::remaining(real::Budget { started: 1000, duration }, now);
            checked += 1;
            if rule.state().elapsed != elapsed || rule.state().left != left {
                return Agreement::fail(
                    checked,
                    format!(
                        "budget mismatch: rule=({}, {}) real=({elapsed}, {left})",
                        rule.state().elapsed,
                        rule.state().left
                    ),
                );
            }
        }
    }
    Agreement::ok(checked)
}

fn cap_held() -> Agreement {
    let mut r = Rng::new(43);
    let mut checked = 0usize;
    for _ in 0..4000 {
        let left_pool = [
            0u64,
            1,
            99,
            100,
            101,
            (1u64 << 32) - 1,
            (1u64 << 32) + 1,
            r.next(1_000_000_000) as u64 * 1000,
        ];
        let local_pool = [0u64, 1, 100, 3_600_000, (1u64 << 32) - 1];
        let left = left_pool[r.next(left_pool.len())];
        let local = local_pool[r.next(local_pool.len())];
        let want = LocalCap::run(&LocalCapInput { left, local }).ms;
        let got = real::cap(left, local) as u64;
        if got != want {
            return Agreement::fail(checked, format!("cap({left}, {local}) = {got} vs {want}"));
        }
        checked += 1;
    }
    Agreement::ok(checked)
}

pub fn entries() -> Vec<Entry> {
    vec![
        Entry::decisions(
            "time",
            "parsed timeout",
            ParsedTimeout::machine(),
            ParsedTimeout::laws(),
            vec![Broken::decision(
                "a zero timeout admitted as a limit",
                ParsedTimeoutSloppy::machine(),
                ParsedTimeoutSloppy::laws().remove(0),
            )],
            vec![
                held("TimeCore.parsed", parsed_held),
                held("TimeCore.parse on padded, oversized and junk text", parse_held),
            ],
        ),
        Entry::decisions(
            "time",
            "configured timeout",
            ConfigTimeout::machine(),
            ConfigTimeout::laws(),
            vec![Broken::decision(
                "an unset setting that still takes a parsed value",
                ConfigTimeoutSloppy::machine(),
                ConfigTimeoutSloppy::laws().remove(0),
            )],
            vec![held("TimeCore.config", config_held)],
        ),
        Entry::rule(
            "time",
            "budget",
            BudgetRule::machine(),
            BudgetRule::laws(),
            BudgetRule::step_laws(),
            vec![Broken::rule(
                "a budget renewed mid-way",
                BudgetRuleSloppy::machine(),
                BudgetRuleSloppy::laws(),
                BudgetRuleSloppy::step_laws(),
            )],
            vec![held("TimeCore.remaining on a moving clock", budget_held)],
        ),
        Entry::decisions(
            "time",
            "local cap",
            LocalCap::machine(),
            LocalCap::laws(),
            vec![Broken::decision(
                "a cap that narrows what is left without the local cap",
                LocalCapSloppy::machine(),
                LocalCapSloppy::laws().remove(0),
            )],
            vec![held("TimeCore.cap past 2^32", cap_held)],
        ),
    ]
}
