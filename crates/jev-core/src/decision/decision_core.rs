//! Decision budget accounting & response decoration (`src/decision/decision-core.ts`).

use alloc::string::{String, ToString};
use alloc::vec;

use crate::codec::{self, field, find_field, Json};
use crate::decision::config::Settings;
use crate::decision::wire::Counts;
use crate::jev_core::{self, Budget};
use crate::result::{CoreResult, ErrInfo};

pub const LIMIT: usize = 16_777_216;

pub fn encode(value: &Json) -> CoreResult<String> {
    if matches!(field(value, "api"), Some(Json::Str(s)) if s == "llama-cpp") {
        codec::encode_profile(value, LIMIT, 524_288)
    } else {
        codec::encode_with_limit(value, LIMIT)
    }
}

pub const fn stop_budget(b: Budget) -> Budget {
    Budget { remaining: 0, ..b }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Usage {
    Known { input: u64, output: u64 },
    Unknown,
    Invalid,
}

pub fn usage_of(value: CoreResult<Counts>) -> Usage {
    match value {
        Err(_) => Usage::Invalid,
        Ok(None) => Usage::Unknown,
        Ok(Some((input, output))) => Usage::Known { input, output },
    }
}

pub fn usage_value(u: Usage) -> Json {
    match u {
        Usage::Known { input, output } => Json::Obj(vec![
            ("input_tokens".to_string(), Json::Num(input.to_string())),
            ("output_tokens".to_string(), Json::Num(output.to_string())),
        ]),
        Usage::Unknown | Usage::Invalid => Json::Obj(vec![
            ("input_tokens".to_string(), Json::Null),
            ("output_tokens".to_string(), Json::Null),
        ]),
    }
}

pub const fn overshot(b: Budget) -> Budget {
    Budget {
        remaining: 0,
        evaluations: b.evaluations,
        tokens: b.limit.saturating_add(1),
        limit: b.limit,
    }
}

pub fn account(b: Budget, u: Usage) -> (Budget, &'static str) {
    match u {
        Usage::Unknown => (stop_budget(b), "unknown-usage"),
        Usage::Invalid => (stop_budget(b), "invalid-usage"),
        Usage::Known { input, output } => {
            let left = b.limit.saturating_sub(b.tokens);
            let sum = input.saturating_add(output);
            if input > b.limit || output > b.limit || sum > left {
                (overshot(b), "reported-token-limit")
            } else {
                (jev_core::account(b, sum), "")
            }
        }
    }
}

pub const fn exhausted(b: Budget) -> bool {
    b.remaining == 0 || b.tokens >= b.limit
}

pub fn decorate(value: Json, b: Budget, reason: &str) -> Json {
    let Json::Obj(fields) = value else {
        return value;
    };
    let mut out = vec![(
        "budget".to_string(),
        Json::Obj(vec![
            ("exhausted".to_string(), Json::Bool(exhausted(b))),
            ("reason".to_string(), Json::Str(reason.to_string())),
        ]),
    )];
    out.extend(fields);
    Json::Obj(out)
}

pub fn status(value: Json) -> Json {
    let Json::Obj(fields) = value else {
        return value;
    };
    if find_field(&fields, "status").is_some() {
        return Json::Obj(fields);
    }
    let mut out = vec![("status".to_string(), Json::Str("ok".to_string()))];
    out.extend(fields);
    Json::Obj(out)
}

pub fn invalid_response(config: &Settings, text: &str, usage: Usage, error: &ErrInfo) -> Json {
    let raw_member = match codec::read_with_limit(text, LIMIT) {
        Ok(parsed) => ("raw".to_string(), parsed),
        Err(_) => ("rawText".to_string(), Json::Str(text.to_string())),
    };
    Json::Obj(vec![
        ("status".to_string(), Json::Str("error".to_string())),
        ("provider".to_string(), Json::Str(config.provider.clone())),
        ("api".to_string(), Json::Str(config.api.clone())),
        ("model".to_string(), Json::Str(config.model.clone())),
        ("answers".to_string(), Json::Obj(vec![])),
        ("usage".to_string(), usage_value(usage)),
        ("rawJson".to_string(), Json::Str(text.to_string())),
        (
            "error".to_string(),
            Json::Obj(vec![
                ("code".to_string(), Json::Num(error.code.to_string())),
                ("message".to_string(), Json::Str(error.message.clone())),
            ]),
        ),
        raw_member,
    ])
}

pub fn with_http_status(result: CoreResult<Json>, http_status: u16) -> CoreResult<Json> {
    let Ok(Json::Obj(fields)) = result else {
        return result;
    };
    let mut out = vec![(
        "httpStatus".to_string(),
        Json::Num(http_status.to_string()),
    )];
    out.extend(fields);
    Ok(Json::Obj(out))
}
