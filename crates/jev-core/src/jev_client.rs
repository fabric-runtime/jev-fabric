//! Pure Jev client policy (`src/jev/jev-core.ts`) and step-driven evaluation
//! state machine.

use alloc::string::String;
use alloc::vec::Vec;

use crate::codec::{self, Json};
use crate::jev_core::{self as budget_core, Budget};
use crate::result::{fail, CoreResult};
use crate::wire;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Route {
    pub endpoint: &'static str,
    pub key_env: &'static str,
    pub model: &'static str,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Settings {
    pub endpoint: String,
    pub model: String,
    pub command: String,
    pub timeout: u64,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Client {
    pub settings: Settings,
    pub budget: Budget,
    pub key: String,
}

pub const ROUTE_TYPESAFE: Route = Route {
    endpoint: "https://api.typesafe.ai/v1/systemone",
    key_env: "TYPESAFE_API_KEY",
    model: "jev-latest",
};
pub const ROUTE_OPENROUTER: Route = Route {
    endpoint: "https://openrouter.ai/api/alpha/decisions",
    key_env: "OPENROUTER_API_KEY",
    model: "~typesafe/jev-latest",
};
pub const ROUTE_VERCEL: Route = Route {
    endpoint: "https://ai-gateway.vercel.sh/typesafe/v1/systemone",
    key_env: "AI_GATEWAY_API_KEY",
    model: "typesafe-ai/jev",
};
pub const ROUTE_SUBQ: Route = Route {
    endpoint: "https://api.subq.ai/v1/systemone",
    key_env: "SUBQ_API_KEY",
    model: "subq-snap-preview",
};

pub fn route(provider: &str) -> CoreResult<Route> {
    match provider {
        "" | "typesafe" => Ok(ROUTE_TYPESAFE),
        "openrouter" => Ok(ROUTE_OPENROUTER),
        "vercel" => Ok(ROUTE_VERCEL),
        "subq" => Ok(ROUTE_SUBQ),
        _ => fail(
            1,
            "JEV_PROVIDER must be typesafe, openrouter, vercel, or subq",
        ),
    }
}

pub fn pick_model<'a>(override_model: &'a str, fallback: &'a str) -> &'a str {
    if override_model.is_empty() {
        fallback
    } else {
        override_model
    }
}

pub fn make(
    settings: Settings,
    key: String,
    calls: u64,
    tokens: u64,
    valid: bool,
) -> CoreResult<Client> {
    if !valid {
        return fail(1, "Invalid Jev timeout or model");
    }
    Ok(Client {
        settings,
        budget: budget_core::budget(calls, tokens),
        key,
    })
}

const OVER: &str = "Jev reported-token budget exceeded; final request may still be billed";

pub fn account(
    settings: Settings,
    b: Budget,
    key: String,
    response: Json,
    input: u64,
    output: u64,
) -> (Client, CoreResult<Json>) {
    if input > b.limit || output > b.limit {
        let saturated = Budget {
            remaining: 0,
            evaluations: b.evaluations,
            tokens: b.limit.saturating_add(1),
            limit: b.limit,
        };
        return (
            Client {
                settings,
                budget: saturated,
                key,
            },
            fail(1, OVER),
        );
    }
    let next = budget_core::account(b, input.saturating_add(output));
    let res = if budget_core::within(next) {
        Ok(response)
    } else {
        fail(1, OVER)
    };
    (
        Client {
            settings,
            budget: next,
            key,
        },
        res,
    )
}

pub fn response_ready(
    settings: Settings,
    b: Budget,
    key: String,
    response: CoreResult<wire::Reply>,
) -> (Client, CoreResult<Json>) {
    let Ok(reply) = response else {
        return (
            Client {
                settings,
                budget: b,
                key,
            },
            fail(1, "Invalid typed Jev response"),
        );
    };
    let Ok((input, output)) = wire::reply_usage(&reply) else {
        return (
            Client {
                settings,
                budget: b,
                key,
            },
            fail(1, "Invalid Jev usage"),
        );
    };
    account(settings, b, key, reply.value, input, output)
}

pub fn decoded(
    settings: Settings,
    b: Budget,
    key: String,
    request: &Json,
    text: CoreResult<String>,
) -> (Client, CoreResult<Json>) {
    let Ok(s) = text else {
        return (
            Client {
                settings,
                budget: b,
                key,
            },
            fail(1, "Invalid UTF-8 Jev response"),
        );
    };
    response_ready(settings, b, key, wire::reply(&s, request))
}

pub fn received(
    settings: Settings,
    b: Budget,
    key: String,
    request: &Json,
    raw: CoreResult<Vec<u8>>,
) -> (Client, CoreResult<Json>) {
    let Ok(bytes) = raw else {
        return (
            Client {
                settings,
                budget: b,
                key,
            },
            Err(raw.unwrap_err()),
        );
    };
    decoded(settings, b, key, request, codec::decode_utf8(&bytes))
}

// ---- Pure step-driven evaluation walk (matches `Policy.evaluation`) ---------

pub enum EvalStep {
    NeedStartNow(EvalStartNow),
    NeedCredential {
        walk: EvalCred,
        key: String,
        command: String,
        timeout: u64,
    },
    NeedPostNow(EvalPostNow),
    NeedPost {
        walk: EvalPost,
        url: String,
        key: String,
        body: String,
        timeout_ms: u64,
    },
    Done(Client, CoreResult<Json>),
}

pub struct EvalStartNow {
    settings: Settings,
    before: Budget,
    reservation: Budget,
    key: String,
    request: Json,
    body: String,
}

pub struct EvalCred {
    settings: Settings,
    before: Budget,
    reservation: Budget,
    request: Json,
    body: String,
    started: u64,
}

pub struct EvalPostNow {
    settings: Settings,
    before: Budget,
    reservation: Budget,
    request: Json,
    body: String,
    started: u64,
    resolved_key: String,
}

pub struct EvalPost {
    settings: Settings,
    reservation: Budget,
    request: Json,
    resolved_key: String,
}

pub fn start_evaluation(c: Client, request_json: &str) -> EvalStep {
    let Client {
        settings,
        budget: b,
        key,
    } = c;
    let Ok(request) = wire::request(request_json) else {
        return EvalStep::Done(
            Client {
                settings,
                budget: b,
                key,
            },
            fail(1, "Invalid Jev request"),
        );
    };
    let Ok(body) = wire::body(&request, &settings.model) else {
        return EvalStep::Done(
            Client {
                settings,
                budget: b,
                key,
            },
            fail(1, "Invalid Jev request model"),
        );
    };
    let Some(reservation) = budget_core::reserve(b) else {
        return EvalStep::Done(
            Client {
                settings,
                budget: b,
                key,
            },
            fail(1, "Jev budget exhausted"),
        );
    };
    EvalStep::NeedStartNow(EvalStartNow {
        settings,
        before: b,
        reservation,
        key,
        request,
        body,
    })
}

impl EvalStartNow {
    pub fn resume(self, started: u64) -> EvalStep {
        let key = self.key;
        let command = self.settings.command.clone();
        let timeout = self.settings.timeout;
        EvalStep::NeedCredential {
            walk: EvalCred {
                settings: self.settings,
                before: self.before,
                reservation: self.reservation,
                request: self.request,
                body: self.body,
                started,
            },
            key,
            command,
            timeout,
        }
    }
}

impl EvalCred {
    pub fn resume(self, resolved: CoreResult<String>) -> EvalStep {
        let Ok(resolved_key) = resolved else {
            return EvalStep::Done(
                Client {
                    settings: self.settings,
                    budget: self.before,
                    key: String::new(),
                },
                Err(resolved.unwrap_err()),
            );
        };
        EvalStep::NeedPostNow(EvalPostNow {
            settings: self.settings,
            before: self.before,
            reservation: self.reservation,
            request: self.request,
            body: self.body,
            started: self.started,
            resolved_key,
        })
    }
}

impl EvalPostNow {
    pub fn resume(self, now: u64) -> EvalStep {
        let elapsed = now.saturating_sub(self.started);
        if elapsed >= self.settings.timeout {
            return EvalStep::Done(
                Client {
                    settings: self.settings,
                    budget: self.before,
                    key: self.resolved_key,
                },
                fail(1, "Jev request timed out before dispatch"),
            );
        }
        let url = self.settings.endpoint.clone();
        let key = self.resolved_key.clone();
        let body = self.body;
        let timeout_ms = self.settings.timeout - elapsed;
        EvalStep::NeedPost {
            walk: EvalPost {
                settings: self.settings,
                reservation: self.reservation,
                request: self.request,
                resolved_key: self.resolved_key,
            },
            url,
            key,
            body,
            timeout_ms,
        }
    }
}

impl EvalPost {
    pub fn resume(self, raw: CoreResult<Vec<u8>>) -> EvalStep {
        let (next, res) = received(
            self.settings,
            self.reservation,
            self.resolved_key,
            &self.request,
            raw,
        );
        EvalStep::Done(next, res)
    }
}
