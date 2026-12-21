//! Decision CLI verbs (`src/decision/cli.ts`).

use jev_core::codec;
use jev_core::decision::{cli_core, config, decision_core as d, wire};
use jev_core::result::{fail, CoreResult};
use jev_core::time as time_core;

#[cfg(feature = "http")]
use crate::http::HttpClient;
use crate::jev::{self, read_input_limit};

use super::{decision, targets};

fn target_file(path: &str, overrides: &str) -> CoreResult<String> {
    let text = read_input_limit(path, d::LIMIT)?;
    cli_core::request(&text, overrides)
}

fn decided(request: CoreResult<String>, ms: u64, limit: u64) -> CoreResult<String> {
    let req = request?;
    let client = jev::from_env(ms, 1, limit)?;
    #[cfg(feature = "http")]
    let http = HttpClient::new(std::env::var("CURL_CA_BUNDLE").ok().as_deref()).ok();
    #[cfg(feature = "http")]
    let (_, result) = decision::evaluate(client, &req, "", http.as_ref());
    #[cfg(not(feature = "http"))]
    let (_, result) = decision::evaluate(client, &req, "");
    let value = result?;
    d::encode(&value)
}

pub fn decide_flags_file(timeout: &str, path: &str, tokens: &str, overrides: &str) -> CoreResult<String> {
    let (Some(ms), Some(limit)) = (time_core::read_u32(timeout), time_core::read_u32(tokens)) else {
        return fail(2, "decision timeout and token limit must be integers");
    };
    decided(target_file(path, overrides), ms as u64, limit as u64)
}

pub fn decide_file(timeout: &str, path: &str, tokens: Option<&str>) -> CoreResult<String> {
    let ms = time_core::read_u32(timeout);
    let limit = match tokens {
        None => Some(100_000),
        Some(raw) => time_core::read_u32(raw),
    };
    let (Some(ms), Some(limit)) = (ms, limit) else {
        return fail(2, "decision timeout and token limit must be integers");
    };
    decided(read_input_limit(path, d::LIMIT), ms as u64, limit as u64)
}

pub fn resolve_decision_file(path: &str, overrides: &str) -> CoreResult<String> {
    let req = target_file(path, overrides)?;
    targets::offline(&req)
}

pub fn validate_decision_file(path: &str) -> CoreResult<String> {
    let text = read_input_limit(path, d::LIMIT)?;
    let value = wire::request(&text)?;
    d::encode(&value)
}

pub fn decision_providers() -> CoreResult<String> {
    codec::encode(&config::providers())
}
