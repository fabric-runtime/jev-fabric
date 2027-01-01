//! One decision evaluation on the session's Jev client & budget
//! (`src/decision/decision.ts`).

use std::sync::atomic::{AtomicBool, Ordering};
use std::time::Instant;

use jev_core::codec::{self, field, Json};
use jev_core::decision::decision_core::{self as d, Usage};
use jev_core::decision::http_core::{self as http_policy, Exchange};
use jev_core::decision::targets_core::PreparedTarget;
use jev_core::decision::wire;
use jev_core::jev_client::{self as jev_policy, Client};
use jev_core::jev_core::{self as budget_core, Budget};
use jev_core::result::{fail, CoreResult};

#[cfg(feature = "http")]
use crate::http::HttpClient;
use crate::jev;

use super::{http, local, targets};

fn env_var(name: &str) -> String {
    std::env::var(name).unwrap_or_default()
}

pub fn credential_env(name: &str) -> String {
    let alias = |primary: &str, other: &str| {
        let p = env_var(primary);
        if p.is_empty() {
            env_var(other)
        } else {
            p
        }
    };
    match name {
        "CLOUDFLARE_API_TOKEN" => alias("CLOUDFLARE_API_TOKEN", "CLOUDFLARE_API_KEY"),
        "GEMINI_API_KEY" => alias("GEMINI_API_KEY", "GOOGLE_API_KEY"),
        other => env_var(other),
    }
}

struct Ctx {
    settings: jev_policy::Settings,
    original: Budget,
    cached: String,
}

impl Ctx {
    fn back(self, b: Budget, result: CoreResult<Json>) -> (Client, CoreResult<Json>) {
        (
            Client {
                settings: self.settings,
                budget: b,
                key: self.cached,
            },
            result,
        )
    }
}

fn normalized(
    c: Ctx,
    b: Budget,
    reason: &str,
    prepared: &PreparedTarget,
    text: &str,
    usage: Usage,
    result: CoreResult<Json>,
) -> (Client, CoreResult<Json>) {
    match result {
        Ok(v) => c.back(b, Ok(d::decorate(d::status(v), b, reason))),
        Err(e) => c.back(
            b,
            Ok(d::decorate(
                d::invalid_response(&prepared.config, text, usage, &e),
                b,
                reason,
            )),
        ),
    }
}

fn responded(
    c: Ctx,
    b: Budget,
    prepared: &PreparedTarget,
    text: &str,
    http_status: u16,
) -> (Client, CoreResult<Json>) {
    let cfg = &prepared.config;
    let usage = d::usage_of(wire::raw_usage(text, &cfg.api));
    let reply = if (200..300).contains(&http_status) {
        wire::reply(text, &prepared.request, &cfg.provider, &cfg.api, &cfg.model)
    } else {
        fail(
            http_status as i32,
            format!("decision HTTP status {}", http_status),
        )
    };
    let (next, reason) = d::account(b, usage);
    normalized(c, next, reason, prepared, text, usage, reply)
}

fn received(
    c: Ctx,
    b: Budget,
    prepared: &PreparedTarget,
    response: CoreResult<Exchange>,
) -> (Client, CoreResult<Json>) {
    let ex = match response {
        Ok(e) => e,
        Err(e) => return c.back(d::stop_budget(b), Err(e)),
    };
    let status = ex.status;
    let text = codec::decode_utf8_with_limit(&ex.bytes, d::LIMIT);
    let (client, result) = match text {
        Ok(t) => responded(c, b, prepared, &t, status),
        Err(e) => c.back(d::stop_budget(b), Err(e)),
    };
    (client, d::with_http_status(result, status))
}

fn local_returned(c: Ctx, b: Budget, result: CoreResult<Json>) -> (Client, CoreResult<Json>) {
    let value = match result {
        Ok(v) => v,
        Err(e) => return c.back(d::stop_budget(b), Err(e)),
    };
    let u = d::usage_of(wire::maybe_usage(
        field(&value, "usage"),
        "input_tokens",
        "output_tokens",
    ));
    let (next, reason) = d::account(b, u);
    c.back(next, Ok(d::decorate(d::status(value), next, reason)))
}

fn send(
    c: Ctx,
    b: Budget,
    prepared: &PreparedTarget,
    key: &str,
    timeout: u64,
    #[cfg(feature = "http")] cached: Option<&HttpClient>,
) -> (Client, CoreResult<Json>) {
    let cfg = &prepared.config;
    if cfg.api == "llama-cpp" {
        #[cfg(feature = "http")]
        let res = local::evaluate(
            &prepared.request,
            &cfg.provider,
            &cfg.model,
            &cfg.endpoint,
            key,
            timeout,
            cfg.allow_local,
            cached,
        );
        #[cfg(not(feature = "http"))]
        let res = local::evaluate(
            &prepared.request,
            &cfg.provider,
            &cfg.model,
            &cfg.endpoint,
            key,
            timeout,
            cfg.allow_local,
        );
        return local_returned(c, b, res);
    }
    let extra = wire::headers(&prepared.request, &cfg.provider, &cfg.api);
    #[cfg(feature = "http")]
    let response = http::exchange_with(
        &cfg.endpoint,
        key,
        &prepared.body,
        timeout,
        cfg.allow_local,
        &cfg.auth,
        &extra,
        cached,
    );
    #[cfg(not(feature = "http"))]
    let response = http::exchange_with(
        &cfg.endpoint,
        key,
        &prepared.body,
        timeout,
        cfg.allow_local,
        &cfg.auth,
        &extra,
    );
    received(c, b, prepared, response)
}

pub fn evaluate(
    client: Client,
    request_json: &str,
    credential: &str,
    #[cfg(feature = "http")] cached: Option<&HttpClient>,
) -> (Client, CoreResult<Json>) {
    let started = Instant::now();
    let timeout = client.settings.timeout;
    let c = Ctx {
        settings: client.settings,
        original: client.budget,
        cached: client.key,
    };
    let prepared = match targets::resolve(request_json) {
        Ok(p) => p,
        Err(e) => {
            let orig = c.original;
            return c.back(orig, Err(e));
        }
    };
    let Some(reservation) = budget_core::reserve(c.original) else {
        let orig = c.original;
        return c.back(orig, fail(1, "decision budget exhausted"));
    };

    let elapsed = started.elapsed().as_millis() as u64;
    if elapsed >= timeout {
        let orig = c.original;
        return c.back(orig, fail(124, "decision deadline expired before credentials"));
    }
    let left = timeout - elapsed;
    let cfg = &prepared.config;
    let inherited = credential_env(&cfg.key_env);
    let command = env_var("DECISION_CREDENTIAL_COMMAND");
    let key = jev_policy::pick_model(credential, &inherited);
    let anonymous = cfg.allow_local
        && cfg.auth == "bearer"
        && http_policy::is_local(&cfg.endpoint)
        && key.is_empty()
        && command.is_empty();
    let resolved = if anonymous {
        Ok(String::new())
    } else {
        jev::resolve_credential(key, &command, left)
    };
    let resolved_key = match resolved {
        Ok(k) => k,
        Err(e) => {
            let orig = c.original;
            return c.back(orig, Err(e));
        }
    };
    let elapsed2 = started.elapsed().as_millis() as u64;
    if elapsed2 >= timeout {
        let orig = c.original;
        return c.back(orig, fail(124, "decision deadline expired before dispatch"));
    }
    #[cfg(feature = "http")]
    {
        send(c, reservation, &prepared, &resolved_key, timeout - elapsed2, cached)
    }
    #[cfg(not(feature = "http"))]
    {
        send(c, reservation, &prepared, &resolved_key, timeout - elapsed2)
    }
}

pub fn evaluate_for(
    scope_remaining: u64,
    client: Client,
    request_json: &str,
    credential: &str,
    cap: u64,
    #[cfg(feature = "http")] cached: Option<&HttpClient>,
) -> (Client, CoreResult<Json>) {
    let bounded = cap.min(client.settings.timeout);
    if !(1..=3_600_000).contains(&bounded) {
        return (
            client,
            fail(2, "timeout must be an integer within the operation limit"),
        );
    }
    let ms = scope_remaining.min(bounded);
    if ms == 0 {
        return (client, fail(124, "scope deadline expired before decision"));
    }
    let orig_settings = client.settings.clone();
    let mut lowered = client.settings;
    lowered.timeout = ms;
    let lowered_client = Client {
        settings: lowered,
        budget: client.budget,
        key: client.key,
    };
    #[cfg(feature = "http")]
    let (after, res) = evaluate(lowered_client, request_json, credential, cached);
    #[cfg(not(feature = "http"))]
    let (after, res) = evaluate(lowered_client, request_json, credential);
    (
        Client {
            settings: orig_settings,
            budget: after.budget,
            key: after.key,
        },
        res,
    )
}

pub fn encoded((c, res): (Client, CoreResult<Json>)) -> (Client, CoreResult<String>) {
    let out = match res {
        Ok(v) => d::encode(&v),
        Err(e) => Err(e),
    };
    (c, out)
}

/// Atomic budget callbacks for concurrent (`--decision-concurrency N > 1`)
/// decision execution. Implementations synchronize access to the shared
/// session `ConcurrentBudget`.
pub trait DecisionBudgetSink {
    /// Atomically reserve one evaluation slot from the shared budget before
    /// credential resolution and dispatch. Returns `None` if exhausted/stopped.
    fn try_reserve(&self) -> Option<Budget>;
    /// Release an un-dispatched reservation after pre-dispatch failure.
    fn abort_before_dispatch(&self);
    /// Atomically account reported usage after dispatch and return the updated
    /// budget snapshot and exhaustion reason.
    fn account(&self, usage: Usage) -> (Budget, &'static str);
    /// Atomically account reported usage in speculative/cancelled mode: known
    /// usage is strictly charged (and token exhaustion still stops the budget),
    /// while unknown/invalid usage does not poison future calls.
    fn account_speculative(&self, usage: Usage) -> (Budget, &'static str) {
        self.account(usage)
    }
    /// Atomically stop future dispatches after a transport/decode uncertainty.
    fn stop_budget(&self) -> Budget;
}

/// Execute one decision concurrently against a shared session budget,
/// validating and resolving targets offline before acquiring a slot.
pub fn evaluate_prepared_concurrent(
    started: Instant,
    ms: u64,
    prepared: &PreparedTarget,
    credential: &str,
    sink: &dyn DecisionBudgetSink,
    #[cfg(feature = "http")] cached: Option<&HttpClient>,
) -> CoreResult<String> {
    evaluate_prepared_concurrent_opts(
        started,
        ms,
        prepared,
        credential,
        sink,
        false,
        None,
        #[cfg(feature = "http")]
        cached,
    )
}

pub fn evaluate_prepared_concurrent_opts(
    started: Instant,
    ms: u64,
    prepared: &PreparedTarget,
    credential: &str,
    sink: &dyn DecisionBudgetSink,
    speculative: bool,
    cancelled: Option<&AtomicBool>,
    #[cfg(feature = "http")] cached: Option<&HttpClient>,
) -> CoreResult<String> {
    let is_cancelled = || cancelled.is_some_and(|c| c.load(Ordering::SeqCst));
    if is_cancelled() {
        return fail(130, "decision cancelled");
    }
    if sink.try_reserve().is_none() {
        return fail(1, "decision budget exhausted");
    }

    let elapsed = started.elapsed().as_millis() as u64;
    if is_cancelled() {
        sink.abort_before_dispatch();
        return fail(130, "decision cancelled");
    }
    if elapsed >= ms {
        sink.abort_before_dispatch();
        return fail(124, "decision deadline expired before credentials");
    }
    let left = ms - elapsed;
    let cfg = &prepared.config;
    let inherited = credential_env(&cfg.key_env);
    let command = env_var("DECISION_CREDENTIAL_COMMAND");
    let key = jev_policy::pick_model(credential, &inherited);
    let anonymous = cfg.allow_local
        && cfg.auth == "bearer"
        && http_policy::is_local(&cfg.endpoint)
        && key.is_empty()
        && command.is_empty();
    let resolved = if anonymous {
        Ok(String::new())
    } else {
        jev::resolve_credential(key, &command, left)
    };
    let resolved_key = match resolved {
        Ok(k) => k,
        Err(e) => {
            sink.abort_before_dispatch();
            return Err(e);
        }
    };
    if is_cancelled() {
        sink.abort_before_dispatch();
        return fail(130, "decision cancelled");
    }
    let elapsed2 = started.elapsed().as_millis() as u64;
    if elapsed2 >= ms {
        sink.abort_before_dispatch();
        return fail(124, "decision deadline expired before dispatch");
    }
    let dispatch_ms = ms - elapsed2;

    let result = if cfg.api == "llama-cpp" {
        #[cfg(feature = "http")]
        let res = local::evaluate(
            &prepared.request,
            &cfg.provider,
            &cfg.model,
            &cfg.endpoint,
            &resolved_key,
            dispatch_ms,
            cfg.allow_local,
            cached,
        );
        #[cfg(not(feature = "http"))]
        let res = local::evaluate(
            &prepared.request,
            &cfg.provider,
            &cfg.model,
            &cfg.endpoint,
            &resolved_key,
            dispatch_ms,
            cfg.allow_local,
        );
        match res {
            Err(e) => {
                if !speculative && !is_cancelled() {
                    sink.stop_budget();
                }
                Err(e)
            }
            Ok(value) => {
                let u = d::usage_of(wire::maybe_usage(
                    field(&value, "usage"),
                    "input_tokens",
                    "output_tokens",
                ));
                let (next, reason) = if speculative || is_cancelled() {
                    sink.account_speculative(u)
                } else {
                    sink.account(u)
                };
                Ok(d::decorate(d::status(value), next, reason))
            }
        }
    } else {
        let extra = wire::headers(&prepared.request, &cfg.provider, &cfg.api);
        #[cfg(feature = "http")]
        let response = http::exchange_with(
            &cfg.endpoint,
            &resolved_key,
            &prepared.body,
            dispatch_ms,
            cfg.allow_local,
            &cfg.auth,
            &extra,
            cached,
        );
        #[cfg(not(feature = "http"))]
        let response = http::exchange_with(
            &cfg.endpoint,
            &resolved_key,
            &prepared.body,
            dispatch_ms,
            cfg.allow_local,
            &cfg.auth,
            &extra,
        );
        match response {
            Err(e) => {
                if !speculative && !is_cancelled() {
                    sink.stop_budget();
                }
                Err(e)
            }
            Ok(ex) => {
                let status = ex.status;
                let text = codec::decode_utf8_with_limit(&ex.bytes, d::LIMIT);
                let inner = match text {
                    Err(e) => {
                        if !speculative && !is_cancelled() {
                            sink.stop_budget();
                        }
                        Err(e)
                    }
                    Ok(t) => {
                        let usage = d::usage_of(wire::raw_usage(&t, &cfg.api));
                        let reply = if (200..300).contains(&status) {
                            wire::reply(
                                &t,
                                &prepared.request,
                                &cfg.provider,
                                &cfg.api,
                                &cfg.model,
                            )
                        } else {
                            fail(
                                status as i32,
                                format!("decision HTTP status {}", status),
                            )
                        };
                        let (next, reason) = if speculative || is_cancelled() {
                            sink.account_speculative(usage)
                        } else {
                            sink.account(usage)
                        };
                        match reply {
                            Ok(v) => Ok(d::decorate(d::status(v), next, reason)),
                            Err(e) => Ok(d::decorate(
                                d::invalid_response(cfg, &t, usage, &e),
                                next,
                                reason,
                            )),
                        }
                    }
                };
                d::with_http_status(inner, status)
            }
        }
    };

    if is_cancelled() {
        return fail(130, "decision cancelled");
    }
    d::encode(&result?)
}
