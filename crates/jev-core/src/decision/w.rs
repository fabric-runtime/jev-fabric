//! Shared Jev wire helpers for decision modules (`src/decision/w.ts`).

use alloc::string::{String, ToString};
use alloc::vec::Vec;

use crate::codec::{field, Json, Member};
use crate::result::{fail, CoreResult, ErrInfo};
use crate::text::strip_leading_zeros;
use crate::wire::{self, Decimal};

pub const NAT_MAX: u64 = wire::NAT_MAX;

pub fn need<'a>(value: &'a Json, key: &str) -> CoreResult<&'a Json> {
    field(value, key).ok_or_else(|| ErrInfo::new(22, "missing wire field"))
}

pub fn object(value: &Json) -> CoreResult<&[Member]> {
    match value {
        Json::Obj(fields) => Ok(fields.as_slice()),
        _ => fail(22, "expected wire object"),
    }
}

pub fn string(value: &Json) -> CoreResult<&str> {
    match value {
        Json::Str(s) => Ok(s.as_str()),
        _ => fail(22, "expected wire string"),
    }
}

pub fn array(value: &Json) -> CoreResult<&[Json]> {
    match value {
        Json::Arr(items) => Ok(items.as_slice()),
        _ => fail(22, "expected wire array"),
    }
}

pub fn label(s: &str, limit: usize) -> bool {
    wire::label(s, limit)
}

pub fn description(v: &Json) -> bool {
    matches!(v, Json::Str(_) | Json::Arr(_) | Json::Obj(_))
}

pub fn described_or_null(v: &Json) -> bool {
    matches!(v, Json::Null) || description(v)
}

pub fn only(fields: &[Member], keys: &[&str]) -> bool {
    fields.iter().all(|(k, _)| keys.contains(&k.as_str()))
}

pub fn named(fields: &[Member], key: &str) -> bool {
    fields.iter().any(|(k, _)| k == key)
}

pub fn indexed(items: &[Json]) -> Vec<Member> {
    items
        .iter()
        .enumerate()
        .map(|(i, item)| (i.to_string(), item.clone()))
        .collect()
}

pub fn noul_criteria(value: Option<&Json>) -> CoreResult<()> {
    let Some(v) = value else { return Ok(()) };
    let fields = object(v)?;
    if fields
        .iter()
        .all(|(k, val)| (k == "true" || k == "false") && description(val))
    {
        Ok(())
    } else {
        fail(22, "invalid Noul criteria")
    }
}

pub fn question_kind(kind: &str, q: &Json) -> CoreResult<()> {
    match kind {
        "choice" => {
            let fields = object(need(q, "criteria")?)?;
            if (1..=255).contains(&fields.len())
                && fields
                    .iter()
                    .all(|(k, v)| label(k, 256) && described_or_null(v))
            {
                Ok(())
            } else {
                fail(22, "invalid Choice criteria")
            }
        }
        "score" => {
            let items = array(need(q, "criteria")?)?;
            if (2..=10).contains(&items.len()) && items.iter().all(description) {
                Ok(())
            } else {
                fail(22, "invalid Score criteria")
            }
        }
        "noul" => noul_criteria(field(q, "criteria")),
        _ => fail(22, "unknown Jev question type"),
    }
}

pub fn model(value: &Json) -> CoreResult<()> {
    if label(string(value)?, 128) {
        Ok(())
    } else {
        fail(22, "invalid model label")
    }
}

pub fn scalar(value: &Json, scale: usize, maximum: u64) -> CoreResult<u64> {
    wire::scalar_of(value, scale, maximum)
}

pub fn decimal(value: &Json, maximum: u64) -> CoreResult<Decimal> {
    wire::decimal_of(value, maximum)
}

pub fn probability(value: &Json) -> CoreResult<Decimal> {
    wire::decimal_of(value, 1)
}

pub fn probability_sum(expected: &[Member], actual: &Json) -> CoreResult<Decimal> {
    let mut sum = Decimal::zero();
    for (key, _) in expected {
        let p = probability(need(actual, key)?)?;
        sum = wire::decimal_add(&sum, &p);
    }
    Ok(sum)
}

pub fn ordered(expected: &[Member], actual: &Json) -> CoreResult<Vec<Member>> {
    let mut out = Vec::with_capacity(expected.len());
    for (key, _) in expected {
        out.push((key.clone(), need(actual, key)?.clone()));
    }
    Ok(out)
}

pub fn within_tolerance(sum: &Decimal) -> bool {
    let low = Decimal {
        whole: 0,
        fraction: "98".to_string(),
    };
    let high = Decimal {
        whole: 1,
        fraction: "02".to_string(),
    };
    wire::decimal_le(&low, sum) && wire::decimal_le(sum, &high)
}

pub fn decimal_le(a: &Decimal, b: &Decimal) -> bool {
    wire::decimal_le(a, b)
}

pub fn zeros(s: &str) -> &str {
    strip_leading_zeros(s)
}

pub struct Mantissa {
    pub digits: String,
    pub fractional: usize,
    pub negative: bool,
}

pub struct Exponent {
    pub up: usize,
    pub down: usize,
}

pub fn plain_mantissa(s: &str) -> Mantissa {
    let mut digits = String::with_capacity(s.len());
    let mut fractional = 0usize;
    let mut after = false;
    let mut negative = false;
    for ch in s.chars() {
        if ch == '-' {
            negative = true;
        } else if ch == '.' {
            after = true;
        } else {
            digits.push(ch);
            if after {
                fractional += 1;
            }
        }
    }
    Mantissa {
        digits,
        fractional,
        negative,
    }
}

fn exponent_digits(s: &str) -> CoreResult<usize> {
    let digits = zeros(s);
    if digits.len() > 4 {
        return fail(22, "wire exponent limit");
    }
    if !digits.bytes().all(|b| b.is_ascii_digit()) {
        return fail(22, "wire integer overflow");
    }
    let n: usize = if digits.is_empty() {
        0
    } else {
        digits
            .parse()
            .map_err(|_| ErrInfo::new(22, "wire integer overflow"))?
    };
    if n > 4096 {
        return fail(22, "wire exponent limit");
    }
    Ok(n)
}

pub fn exponent(s: &str) -> CoreResult<Exponent> {
    if let Some(rest) = s.strip_prefix('-') {
        Ok(Exponent {
            up: 0,
            down: exponent_digits(rest)?,
        })
    } else if let Some(rest) = s.strip_prefix('+') {
        Ok(Exponent {
            up: exponent_digits(rest)?,
            down: 0,
        })
    } else {
        Ok(Exponent {
            up: exponent_digits(s)?,
            down: 0,
        })
    }
}
