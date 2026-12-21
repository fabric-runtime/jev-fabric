use alloc::string::{String, ToString};
use alloc::vec;
use alloc::vec::Vec;

use crate::codec::{self, field, Json, Member};
use crate::result::{fail, CoreResult};
use crate::text::{cp_length, is_ascii_digits, strip_leading_zeros, to_lower, utf16_len};

pub const NAT_MAX: u64 = 281_474_976_710_655; // 2^48 - 1
pub const UNIT: u64 = 1_000_000_000_000;

fn need<'a>(value: &'a Json, key: &str) -> CoreResult<&'a Json> {
    field(value, key).ok_or_else(|| crate::result::ErrInfo::new(22, "missing wire field"))
}

fn object(value: &Json) -> CoreResult<&[Member]> {
    match value {
        Json::Obj(fields) => Ok(fields.as_slice()),
        _ => fail(22, "expected wire object"),
    }
}

fn string(value: &Json) -> CoreResult<&str> {
    match value {
        Json::Str(s) => Ok(s.as_str()),
        _ => fail(22, "expected wire string"),
    }
}

fn array_of(value: &Json) -> CoreResult<&[Json]> {
    match value {
        Json::Arr(items) => Ok(items.as_slice()),
        _ => fail(22, "expected wire array"),
    }
}

/// Labels and IDs count UTF-16 code units, matching the TypeScript client.
pub fn label(s: &str, limit: usize) -> bool {
    let n = utf16_len(s);
    n > 0 && n <= limit
}

fn description(v: &Json) -> bool {
    matches!(v, Json::Str(_) | Json::Arr(_) | Json::Obj(_))
}

fn described_or_null(v: &Json) -> bool {
    matches!(v, Json::Null) || description(v)
}

fn only(fields: &[Member], keys: &[&str]) -> bool {
    fields.iter().all(|(k, _)| keys.contains(&k.as_str()))
}

fn noul_criteria(value: Option<&Json>) -> CoreResult<()> {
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

fn question_kind(kind: &str, q: &Json) -> CoreResult<()> {
    match kind {
        "choice" => {
            let fields = object(need(q, "criteria")?)?;
            let n = fields.len();
            if (1..=255).contains(&n)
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
            let items = array_of(need(q, "criteria")?)?;
            let n = items.len();
            if (2..=10).contains(&n) && items.iter().all(description) {
                Ok(())
            } else {
                fail(22, "invalid Score criteria")
            }
        }
        "noul" => noul_criteria(field(q, "criteria")),
        _ => fail(22, "unknown Jev question type"),
    }
}

fn question(q: &Json) -> CoreResult<()> {
    let fields = object(q)?;
    if !only(fields, &["type", "instructions", "criteria"]) {
        return fail(22, "unknown question field");
    }
    if !description(need(q, "instructions")?) {
        return fail(22, "invalid instructions");
    }
    question_kind(string(need(q, "type")?)?, q)
}

fn model(value: &Json) -> CoreResult<()> {
    if label(string(value)?, 128) {
        Ok(())
    } else {
        fail(22, "invalid model label")
    }
}

fn check_request(value: &Json) -> CoreResult<()> {
    codec::validate(value)?;
    let fields = object(value)?;
    if !only(fields, &["state", "questions", "model"]) {
        return fail(22, "unknown request field");
    }
    if !description(need(value, "state")?) {
        return fail(22, "invalid Jev state");
    }
    let qfields = object(need(value, "questions")?)?;
    if !(1..=128).contains(&qfields.len()) {
        return fail(22, "invalid question count");
    }
    for (id, q) in qfields {
        if !label(id, 128) {
            return fail(22, "invalid question id");
        }
        question(q)?;
    }
    if let Some(m) = field(value, "model") {
        model(m)?;
    }
    Ok(())
}

pub fn validate_request(value: &Json) -> CoreResult<()> {
    check_request(value)
}

pub fn request(text: &str) -> CoreResult<Json> {
    let value = codec::read(text)?;
    check_request(&value)?;
    Ok(value)
}

pub fn body(value: &Json, default_model: &str) -> CoreResult<String> {
    check_request(value)?;
    let fields = object(value)?;
    if field(value, "model").is_some() {
        return codec::encode(value);
    }
    let m = Json::Str(default_model.to_string());
    model(&m)?;
    let mut out = Vec::with_capacity(fields.len() + 1);
    out.push(("model".to_string(), m));
    out.extend(fields.iter().cloned());
    codec::encode(&Json::Obj(out))
}

// ---- Exact decimal arithmetic (no floating point) ---------------------------

struct Exponent {
    up: usize,
    down: usize,
}

struct Mantissa {
    digits: String,
    fractional: usize,
    negative: bool,
}

fn exponent_digits(s: &str) -> CoreResult<usize> {
    let digits = strip_leading_zeros(s);
    if digits.len() > 4 {
        return fail(22, "wire exponent limit");
    }
    if !digits.is_empty() && !is_ascii_digits(digits) {
        return fail(22, "wire integer overflow");
    }
    let n: usize = if digits.is_empty() {
        0
    } else {
        digits
            .parse()
            .map_err(|_| crate::result::ErrInfo::new(22, "wire integer overflow"))?
    };
    if n > 4096 {
        return fail(22, "wire exponent limit");
    }
    Ok(n)
}

fn parse_exponent(s: &str) -> CoreResult<Exponent> {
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

fn parse_mantissa(s: &str) -> Mantissa {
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

fn significant(digits: &str) -> (&str, usize) {
    let lead = strip_leading_zeros(digits);
    let trimmed = lead.trim_end_matches('0');
    (trimmed, lead.len() - trimmed.len())
}

fn parts(lex: &str) -> CoreResult<(Mantissa, Exponent)> {
    let lower = to_lower(lex);
    let mut split = lower.split('e');
    let first = split.next().unwrap_or("");
    match (split.next(), split.next()) {
        (None, None) => Ok((parse_mantissa(first), Exponent { up: 0, down: 0 })),
        (Some(exp_str), None) => Ok((parse_mantissa(first), parse_exponent(exp_str)?)),
        _ => fail(22, "invalid numeric scalar"),
    }
}

pub fn scalar_of(value: &Json, scale: usize, maximum: u64) -> CoreResult<u64> {
    let Json::Num(lex) = value else {
        return fail(22, "expected numeric wire scalar");
    };
    let (m, e) = parts(lex)?;
    let (trimmed, zeroes) = significant(&m.digits);
    if trimmed.is_empty() {
        return Ok(0);
    }
    let up = scale + e.up + zeroes;
    let down = m.fractional + e.down;
    if m.negative {
        return fail(22, "negative wire scalar");
    }
    if up < down {
        return fail(22, "wire scalar exceeds twelve decimal places");
    }
    let shift = up - down;
    if cp_length(trimmed) + shift > 15 {
        return fail(22, "wire scalar overflow");
    }
    let mut full = String::with_capacity(trimmed.len() + shift);
    full.push_str(trimmed);
    for _ in 0..shift {
        full.push('0');
    }
    let n: u64 = full
        .parse()
        .map_err(|_| crate::result::ErrInfo::new(22, "wire scalar overflow"))?;
    if n > maximum {
        return fail(22, "wire scalar out of range");
    }
    Ok(n)
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Decimal {
    pub whole: u64,
    pub fraction: String,
}

impl Decimal {
    pub fn zero() -> Self {
        Self {
            whole: 0,
            fraction: String::new(),
        }
    }
}

fn decimal_checked(whole: u64, fraction: String, maximum: u64) -> CoreResult<Decimal> {
    if whole < maximum || (whole == maximum && fraction.is_empty()) {
        Ok(Decimal { whole, fraction })
    } else {
        fail(22, "wire scalar out of range")
    }
}

fn decimal_digits_len(mut n: u64) -> usize {
    if n == 0 {
        return 1;
    }
    let mut len = 0;
    while n > 0 {
        len += 1;
        n /= 10;
    }
    len
}

pub fn decimal_of(value: &Json, maximum: u64) -> CoreResult<Decimal> {
    let Json::Num(lex) = value else {
        return fail(22, "expected numeric wire scalar");
    };
    let (m, e) = parts(lex)?;
    let (digits, zeroes) = significant(&m.digits);
    if digits.is_empty() {
        return Ok(Decimal::zero());
    }
    let up = e.up + zeroes;
    let down = m.fractional + e.down;
    if m.negative {
        return fail(22, "negative wire scalar");
    }
    if digits.len() + up >= down {
        let count = digits.len() + up - down;
        if count > decimal_digits_len(maximum) {
            return fail(22, "wire scalar out of range");
        }
        let whole_str = if count <= digits.len() {
            digits[..count].to_string()
        } else {
            let mut s = String::with_capacity(count);
            s.push_str(digits);
            for _ in 0..(count - digits.len()) {
                s.push('0');
            }
            s
        };
        let whole: u64 = if whole_str.is_empty() {
            0
        } else {
            whole_str
                .parse()
                .map_err(|_| crate::result::ErrInfo::new(22, "wire scalar out of range"))?
        };
        let frac = if count < digits.len() {
            digits[count..].to_string()
        } else {
            String::new()
        };
        decimal_checked(whole, frac, maximum)
    } else {
        let leading = down - (up + digits.len());
        let mut frac = String::with_capacity(leading + digits.len());
        for _ in 0..leading {
            frac.push('0');
        }
        frac.push_str(digits);
        decimal_checked(0, frac, maximum)
    }
}

/// Exact base-10 addition of non-negative decimals, dropping trailing zeros.
pub fn decimal_add(a: &Decimal, b: &Decimal) -> Decimal {
    let width = a.fraction.len().max(b.fraction.len());
    let mut carry: u8 = 0;
    let mut rev = Vec::with_capacity(width);
    let ab = a.fraction.as_bytes();
    let bb = b.fraction.as_bytes();
    for i in (0..width).rev() {
        let da = if i < ab.len() { ab[i] - b'0' } else { 0 };
        let db = if i < bb.len() { bb[i] - b'0' } else { 0 };
        let sum = da + db + carry;
        rev.push(b'0' + (sum % 10));
        carry = sum / 10;
    }
    rev.reverse();
    while rev.last() == Some(&b'0') {
        rev.pop();
    }
    let fraction = String::from_utf8(rev).unwrap();
    Decimal {
        whole: a.whole + b.whole + carry as u64,
        fraction,
    }
}

pub fn decimal_le(a: &Decimal, b: &Decimal) -> bool {
    if a.whole != b.whole {
        return a.whole < b.whole;
    }
    let width = a.fraction.len().max(b.fraction.len());
    let ab = a.fraction.as_bytes();
    let bb = b.fraction.as_bytes();
    for i in 0..width {
        let da = if i < ab.len() { ab[i] } else { b'0' };
        let db = if i < bb.len() { bb[i] } else { b'0' };
        if da != db {
            return da < db;
        }
    }
    true
}

// ---- Responses --------------------------------------------------------------

fn usage_counts(value: &Json) -> CoreResult<(u64, u64)> {
    let u = need(value, "usage")?;
    let _ = object(u)?;
    let i = need(u, "input_tokens")?;
    let o = need(u, "output_tokens")?;
    Ok((scalar_of(i, 0, NAT_MAX)?, scalar_of(o, 0, NAT_MAX)?))
}

pub fn usage(value: &Json) -> CoreResult<(u64, u64)> {
    codec::validate(value)?;
    usage_counts(value)
}

fn probability_of(value: &Json) -> CoreResult<Decimal> {
    decimal_of(value, 1)
}

fn common(answer: &Json, expected: &[Member]) -> CoreResult<(Json, Json)> {
    let confidence = need(answer, "confidence")?;
    probability_of(confidence)?;
    let p = need(answer, "probabilities")?;
    let fields = object(p)?;
    if fields.len() != expected.len() {
        return fail(22, "probability key count mismatch");
    }
    let mut sum = Decimal::zero();
    for (key, _) in expected {
        let pv = probability_of(need(p, key)?)?;
        sum = decimal_add(&sum, &pv);
    }
    let mass_low = Decimal {
        whole: 0,
        fraction: "98".to_string(),
    };
    let mass_high = Decimal {
        whole: 1,
        fraction: "02".to_string(),
    };
    if !decimal_le(&mass_low, &sum) || !decimal_le(&sum, &mass_high) {
        return fail(22, "probability mass outside tolerance");
    }
    let mut rows = Vec::with_capacity(expected.len());
    for (key, _) in expected {
        rows.push((key.clone(), need(p, key)?.clone()));
    }
    Ok((confidence.clone(), Json::Obj(rows)))
}

fn answer_kind(kind: &str, q: &Json, a: &Json) -> CoreResult<Json> {
    match kind {
        "noul" => {
            let n = need(a, "noul")?;
            probability_of(n)?;
            Ok(Json::Obj(vec![
                ("type".to_string(), Json::Str("noul".to_string())),
                ("noul".to_string(), n.clone()),
            ]))
        }
        "choice" => {
            let expected = object(need(q, "criteria")?)?;
            let selected = need(a, "choice")?;
            let key = string(selected)?;
            if !expected.iter().any(|(k, _)| k == key) {
                return fail(22, "unknown selected choice");
            }
            let (confidence, probabilities) = common(a, expected)?;
            Ok(Json::Obj(vec![
                ("type".to_string(), Json::Str("choice".to_string())),
                ("choice".to_string(), selected.clone()),
                ("confidence".to_string(), confidence),
                ("probabilities".to_string(), probabilities),
            ]))
        }
        "score" => {
            let levels = array_of(need(q, "criteria")?)?;
            let expected: Vec<Member> = levels
                .iter()
                .enumerate()
                .map(|(i, level)| (alloc::format!("{}", i), level.clone()))
                .collect();
            let score = need(a, "score")?;
            let max_score = levels.len().saturating_sub(1) as u64;
            decimal_of(score, max_score)?;
            let (confidence, probabilities) = common(a, &expected)?;
            Ok(Json::Obj(vec![
                ("type".to_string(), Json::Str("score".to_string())),
                ("score".to_string(), score.clone()),
                ("confidence".to_string(), confidence),
                ("probabilities".to_string(), probabilities),
                ("legend".to_string(), Json::Obj(expected)),
            ]))
        }
        _ => fail(22, "unknown answer type"),
    }
}

fn check_answer(q: &Json, a: &Json) -> CoreResult<Json> {
    let _ = object(a)?;
    let kind = string(need(q, "type")?)?;
    let actual = string(need(a, "type")?)?;
    if kind != actual {
        return fail(22, "answer type mismatch");
    }
    answer_kind(kind, q, a)
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Reply {
    pub value: Json,
    pub input: u64,
    pub output: u64,
}

fn normalize(value: &Json, req: &Json) -> CoreResult<Reply> {
    let _ = object(value)?;
    let m = need(value, "model")?;
    model(m)?;
    let (input, output) = usage_counts(value)?;
    let u = need(value, "usage")?;
    let input_lex = need(u, "input_tokens")?;
    let output_lex = need(u, "output_tokens")?;
    let qfields = object(need(req, "questions")?)?;
    let raw_answers = need(value, "answers")?;
    let afields = object(raw_answers)?;
    if qfields.len() != afields.len() {
        return fail(22, "answer key count mismatch");
    }
    let mut safe = Vec::with_capacity(qfields.len());
    for (id, q) in qfields {
        safe.push((id.clone(), check_answer(q, need(raw_answers, id)?)?));
    }
    let normalized = Json::Obj(vec![
        ("model".to_string(), m.clone()),
        ("answers".to_string(), Json::Obj(safe)),
        (
            "usage".to_string(),
            Json::Obj(vec![
                ("input_tokens".to_string(), input_lex.clone()),
                ("output_tokens".to_string(), output_lex.clone()),
            ]),
        ),
    ]);
    Ok(Reply {
        value: normalized,
        input,
        output,
    })
}

pub fn reply(text: &str, req: &Json) -> CoreResult<Reply> {
    check_request(req)?;
    let value = codec::read(text)?;
    normalize(&value, req)
}

pub fn response(text: &str, req: &Json) -> CoreResult<Json> {
    reply(text, req).map(|r| r.value)
}

pub fn reply_usage(r: &Reply) -> CoreResult<(u64, u64)> {
    codec::validate(&r.value)?;
    Ok((r.input, r.output))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn exact_mass_tolerance() {
        let req = request(
            r#"{"state":{},"questions":{"q":{"type":"choice","instructions":"x","criteria":{"a":null,"b":null}}}}"#,
        )
        .unwrap();
        let ok = r#"{"model":"jev","answers":{"q":{"type":"choice","choice":"a","confidence":1,"probabilities":{"a":0.98,"b":0}}},"usage":{"input_tokens":0,"output_tokens":0}}"#;
        assert!(response(ok, &req).is_ok());
        let low = r#"{"model":"jev","answers":{"q":{"type":"choice","choice":"a","confidence":1,"probabilities":{"a":0.9799999999999999,"b":0}}},"usage":{"input_tokens":0,"output_tokens":0}}"#;
        assert_eq!(response(low, &req).unwrap_err().message, "probability mass outside tolerance");
        let high = r#"{"model":"jev","answers":{"q":{"type":"choice","choice":"a","confidence":1,"probabilities":{"a":1,"b":0.0200000000000001}}},"usage":{"input_tokens":0,"output_tokens":0}}"#;
        assert_eq!(response(high, &req).unwrap_err().message, "probability mass outside tolerance");
    }
}
