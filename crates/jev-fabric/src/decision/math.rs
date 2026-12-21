//! Label softmax statistics (`src/decision/math.ts`).

use jev_core::result::{fail, CoreResult};
use jev_core::text::cp_length;

fn is_json_number(s: &str) -> bool {
    let b = s.as_bytes();
    let n = b.len();
    if n == 0 || n > 1024 {
        return false;
    }
    let mut i = 0;
    if b[i] == b'-' {
        i += 1;
        if i == n {
            return false;
        }
    }
    if b[i] == b'0' {
        i += 1;
    } else if (b'1'..=b'9').contains(&b[i]) {
        i += 1;
        while i < n && b[i].is_ascii_digit() {
            i += 1;
        }
    } else {
        return false;
    }
    if i < n && b[i] == b'.' {
        i += 1;
        if i == n || !b[i].is_ascii_digit() {
            return false;
        }
        while i < n && b[i].is_ascii_digit() {
            i += 1;
        }
    }
    if i < n && (b[i] == b'e' || b[i] == b'E') {
        i += 1;
        if i < n && (b[i] == b'+' || b[i] == b'-') {
            i += 1;
        }
        if i == n || !b[i].is_ascii_digit() {
            return false;
        }
        while i < n && b[i].is_ascii_digit() {
            i += 1;
        }
    }
    i == n
}

fn parse_number(s: &str) -> Option<f64> {
    if !is_json_number(s) {
        return None;
    }
    let v: f64 = s.parse().ok()?;
    if v.is_finite() {
        Some(v)
    } else {
        None
    }
}

fn nonzero_mantissa(s: &str) -> bool {
    for b in s.bytes() {
        if b == b'e' || b == b'E' {
            return false;
        }
        if (b'1'..=b'9').contains(&b) {
            return true;
        }
    }
    false
}

/// C's `printf("%.17g")`.
pub fn g17(value: f64) -> String {
    if value == 0.0 {
        return "0".to_string();
    }
    let exp_str = format!("{:.16e}", value);
    let (mant, exp_text) = exp_str.split_once('e').unwrap_or((&exp_str, "0"));
    let exp: i32 = exp_text.parse().unwrap_or(0);
    if exp < -4 || exp >= 17 {
        let m = if mant.contains('.') {
            mant.trim_end_matches('0').trim_end_matches('.')
        } else {
            mant
        };
        let sign = if exp < 0 { '-' } else { '+' };
        return format!("{}e{}{:02}", m, sign, exp.abs());
    }
    let prec = (16 - exp).max(0) as usize;
    let fixed = format!("{:.*}", prec, value);
    if fixed.contains('.') {
        fixed.trim_end_matches('0').trim_end_matches('.').to_string()
    } else {
        fixed
    }
}

fn emit(value: f64) -> Option<String> {
    if !value.is_finite() {
        return None;
    }
    let text = g17(if value == 0.0 { 0.0 } else { value });
    let back = parse_number(&text)?;
    if back == value {
        Some(text)
    } else {
        None
    }
}

fn compute(temp: &str, input: &str) -> Option<String> {
    if temp.len() > 1024 || input.len() > 63_550 {
        return None;
    }
    let t = parse_number(temp)?;
    if !(t > 0.0) {
        return None;
    }
    if input.is_empty() {
        return Some("{}".to_string());
    }
    let lines: Vec<&str> = input.split('\n').collect();
    if lines.len() > 1 && lines.last() == Some(&"") {
        return None;
    }
    if lines.len() > 62 {
        return None;
    }
    let mut values = Vec::with_capacity(lines.len());
    let mut peak = f64::NEG_INFINITY;
    let mut best = 0usize;
    for line in &lines {
        let v = parse_number(line)?;
        if v > 0.0 || (!line.starts_with('-') && nonzero_mantissa(line)) {
            return None;
        }
        if v > peak {
            peak = v;
            best = values.len();
        }
        values.push(v);
    }
    if values.len() < 2 || peak <= -1e30 {
        return None;
    }
    let mut weights = Vec::with_capacity(values.len());
    let mut total = 0.0f64;
    for &v in &values {
        let scaled = (v - peak) / t;
        if scaled.is_nan() || scaled > 0.0 {
            return None;
        }
        let w = if scaled == f64::NEG_INFINITY {
            0.0
        } else {
            scaled.exp()
        };
        if !w.is_finite() {
            return None;
        }
        weights.push(w);
        total += w;
    }
    if !total.is_finite() || total <= 0.0 {
        return None;
    }
    let mut parts = Vec::with_capacity(weights.len());
    let mut score = 0.0f64;
    for (i, &w) in weights.iter().enumerate() {
        let p = w / total;
        score += (i as f64) * p;
        parts.push(emit(p)?);
    }
    let n = weights.len() as f64;
    let confidence = (((n * weights[best]) / total - 1.0) / (n - 1.0)).clamp(0.0, 1.0);
    let c = emit(confidence)?;
    let sc = emit(score)?;
    let out = format!(
        "{{\"probabilities\":[{}],\"best\":{},\"confidence\":{},\"score\":{}}}",
        parts.join(","),
        best,
        c,
        sc
    );
    if out.len() < 8192 {
        Some(out)
    } else {
        None
    }
}

pub fn statistics(temperature: &str, values: &str) -> CoreResult<String> {
    if !(cp_length(temperature) <= 1024 && cp_length(values) <= 63_550) {
        return fail(22, "local math input limit");
    }
    match compute(temperature, values) {
        Some(out) => Ok(out),
        None => fail(22, "invalid/nonfinite local probability statistics"),
    }
}
