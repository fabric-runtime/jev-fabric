//! Pure target resolution (`src/decision/targets-core.ts`).

use alloc::string::{String, ToString};
use alloc::vec;

use crate::codec::{self, field, Json};
use crate::decision::{config, local_core, profiles, wire};
use crate::result::CoreResult;

pub const LIMIT: usize = 16_777_216;

#[derive(Debug, Clone)]
pub struct PreparedTarget {
    pub config: config::Settings,
    pub request: Json,
    pub body: String,
    pub profile: String,
}

#[derive(Debug, Clone, Default)]
pub struct Ambient {
    pub selector: String,
    pub provider: String,
    pub model: String,
    pub endpoint: String,
    pub account: String,
}

fn build_body(request: &Json, api: &str, model: &str) -> CoreResult<String> {
    if api == "llama-cpp" {
        local_core::preflight(request)?;
        Ok(String::new())
    } else {
        wire::body(request, api, model)
    }
}

pub fn resolve_with(text: &str, profiles_text: &str, ambient: &Ambient) -> CoreResult<PreparedTarget> {
    let req = codec::read_with_limit(text, LIMIT)?;
    let selected = profiles::apply(&req, profiles_text, &ambient.selector)?;
    let checked = wire::validate_request(&selected.request)?;
    let cfg = config::resolve(
        &checked,
        &ambient.provider,
        &ambient.model,
        &ambient.endpoint,
        &ambient.account,
    )?;
    let effective = profiles::merge(
        &checked,
        &Json::Obj(vec![(
            "provider".to_string(),
            Json::Str(cfg.provider.clone()),
        )]),
    )?;
    let body = build_body(&effective, &cfg.api, &cfg.model)?;
    Ok(PreparedTarget {
        config: cfg,
        request: effective,
        body,
        profile: selected.profile,
    })
}

fn image_support(provider: &str, api: &str, model: &str, endpoint: &str) -> &'static str {
    if config::vercel_endpoint(endpoint) || !config::image_capable(provider, api, model) {
        "unsupported"
    } else if api == "llama-system-one" {
        "model-dependent"
    } else {
        "supported"
    }
}

pub fn resolution(ready: &PreparedTarget) -> Json {
    let cfg = &ready.config;
    let mut target = vec![
        ("provider".to_string(), Json::Str(cfg.provider.clone())),
        ("api".to_string(), Json::Str(cfg.api.clone())),
        ("model".to_string(), Json::Str(cfg.model.clone())),
        ("endpoint".to_string(), Json::Str(cfg.endpoint.clone())),
        ("allowLocal".to_string(), Json::Bool(cfg.allow_local)),
        (
            "allowGenerated".to_string(),
            Json::Bool(local_core::enabled(field(&ready.request, "allowGenerated"))),
        ),
    ];
    target.extend(wire::optional_member(
        "providerOptions",
        field(&ready.request, "providerOptions"),
    ));
    target.extend(wire::optional_member(
        "temperature",
        field(&ready.request, "temperature"),
    ));

    let mut out = vec![
        ("target".to_string(), Json::Obj(target)),
        (
            "credential".to_string(),
            Json::Obj(vec![
                ("env".to_string(), Json::Str(cfg.key_env.clone())),
                ("resolved".to_string(), Json::Bool(false)),
            ]),
        ),
        (
            "imageSupport".to_string(),
            Json::Str(image_support(&cfg.provider, &cfg.api, &cfg.model, &cfg.endpoint).to_string()),
        ),
        (
            "generated".to_string(),
            Json::Bool(cfg.api == "anthropic" || cfg.api == "google"),
        ),
    ];
    if !ready.profile.is_empty() {
        out.push(("profile".to_string(), Json::Str(ready.profile.clone())));
    }
    Json::Obj(out)
}
