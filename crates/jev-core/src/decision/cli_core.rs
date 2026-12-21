//! `decide` and `resolve-decision` CLI argument parser (`src/decision/cli-core.ts`).

use alloc::string::{String, ToString};
use alloc::vec::Vec;

use crate::codec::{self, field, find_field, Json, Member};
use crate::decision::{config, profiles, w};
use crate::result::{fail, CoreResult};
use crate::time as time_core;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Arguments {
    pub path: String,
    pub tokens: String,
    pub timeout: Option<u64>,
    pub overrides: String,
}

fn flag_key(text: &str) -> &'static str {
    match text {
        "--provider" => "provider",
        "--model" => "model",
        "--profile" => "profile",
        "--api" => "api",
        "--endpoint" => "endpoint",
        "--timeout-ms" => "timeout",
        _ => "",
    }
}

fn unique(previous: Option<u64>, value: u64) -> CoreResult<u64> {
    if previous.is_some() {
        fail(2, "specify the timeout only once")
    } else {
        Ok(value)
    }
}

fn parse_timeout(raw: &str, max: u64) -> CoreResult<u64> {
    time_core::parse(raw, max)
}

fn is_digits(text: &str) -> bool {
    text.bytes().all(|b| b.is_ascii_digit())
}

pub fn parse(args: &[String], offline: bool) -> CoreResult<Arguments> {
    let mut fields: Vec<Member> = Vec::new();
    let mut timeout: Option<u64> = None;
    let mut pending: &str = "";
    let mut positional: Vec<String> = Vec::new();
    let mut literal = false;

    for text in args {
        if !pending.is_empty() {
            if pending == "timeout" {
                let ms = parse_timeout(text, 3_600_000)?;
                timeout = Some(unique(timeout, ms)?);
            } else {
                if text.is_empty() {
                    return fail(22, "Decision flag requires a nonempty value");
                }
                fields.insert(0, (pending.to_string(), Json::Str(text.clone())));
            }
            pending = "";
            positional.clear();
            literal = false;
            continue;
        }
        if literal || !text.starts_with('-') {
            positional.push(text.clone());
            continue;
        }
        if !positional.is_empty() {
            return fail(22, "Decision flags must precede the request file");
        }
        let key = flag_key(text);
        if key.is_empty() && text != "--" {
            return fail(22, "Unknown decision flag");
        }
        if !key.is_empty() && find_field(&fields, key).is_some() {
            return fail(22, "Duplicate decision flag");
        }
        pending = key;
        literal = text == "--";
    }

    if !pending.is_empty() {
        return fail(22, "Decision flag requires a value");
    }
    let overrides = codec::encode(&Json::Obj(fields))?;

    match positional.len() {
        1 => Ok(Arguments {
            path: positional[0].clone(),
            tokens: "100000".to_string(),
            timeout,
            overrides,
        }),
        2 => {
            if offline {
                return fail(22, "resolve-decision requires one request file");
            }
            let first = &positional[0];
            let second = &positional[1];
            if !literal && !first.is_empty() && is_digits(first) {
                let ms = unique(timeout, parse_timeout(first, 3_600_000)?)?;
                Ok(Arguments {
                    path: second.clone(),
                    tokens: "100000".to_string(),
                    timeout: Some(ms),
                    overrides,
                })
            } else {
                Ok(Arguments {
                    path: first.clone(),
                    tokens: second.clone(),
                    timeout,
                    overrides,
                })
            }
        }
        3 => {
            if offline || literal {
                return fail(22, "Unexpected decision arguments");
            }
            let ms = unique(timeout, parse_timeout(&positional[0], 3_600_000)?)?;
            Ok(Arguments {
                path: positional[1].clone(),
                tokens: positional[2].clone(),
                timeout: Some(ms),
                overrides,
            })
        }
        _ => fail(2, "Decision command requires a request file"),
    }
}

fn different_provider(old: Option<&Json>, next: Option<&Json>) -> bool {
    match (old, next) {
        (Some(Json::Str(a)), Some(Json::Str(b))) => config::canonical(a) != config::canonical(b),
        _ => false,
    }
}

pub fn request(text: &str, overrides: &str) -> CoreResult<String> {
    let value = codec::read_with_limit(text, 16_777_216)?;
    let flags = codec::read(overrides)?;
    let base = if different_provider(field(&value, "provider"), field(&flags, "provider")) {
        Json::Obj(profiles::remove(w::object(&value)?, "providerOptions"))
    } else {
        value
    };
    let merged = profiles::merge(&base, &flags)?;
    codec::encode_with_limit(&merged, 16_777_216)
}
