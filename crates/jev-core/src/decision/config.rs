//! Decision provider presets & target resolution (`src/decision/config.ts`).

use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec;

use crate::codec::{self, field, Json};
use crate::decision::http_core as http;
use crate::result::{fail, CoreResult};
use crate::text::{cp_length, to_lower};

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Settings {
    pub provider: String,
    pub api: String,
    pub endpoint: String,
    pub model: String,
    pub key_env: String,
    pub auth: String,
    pub allow_local: bool,
}

pub fn fallback<'a>(value: &'a str, other: &'a str) -> &'a str {
    if value.is_empty() {
        other
    } else {
        value
    }
}

fn string_option<'a>(value: Option<&'a Json>, dflt: &'a str) -> CoreResult<&'a str> {
    match value {
        None => Ok(dflt),
        Some(Json::Str(s)) => {
            if s.is_empty() {
                fail(22, "Decision option must not be empty")
            } else {
                Ok(s.as_str())
            }
        }
        Some(_) => fail(22, "Decision option must be a string"),
    }
}

fn bool_option(value: Option<&Json>) -> CoreResult<bool> {
    match value {
        None => Ok(false),
        Some(Json::Bool(b)) => Ok(*b),
        Some(_) => fail(22, "Decision opt-in must be a boolean"),
    }
}

pub fn canonical(provider: &str) -> &str {
    match provider {
        "vercel-ai-gateway" => "vercel",
        "gemini-decisions" | "google-decisions" => "gemini",
        other => other,
    }
}

pub const APIS: &[&str] = &[
    "system-one",
    "cloudflare",
    "openai-decisions",
    "gemini-decisions",
    "vercel-evaluate",
    "llama-cpp",
    "llama-system-one",
    "anthropic",
    "google",
];

fn api_valid(api: &str) -> bool {
    APIS.contains(&api)
}

pub fn auth_for(api: &str) -> &'static str {
    match api {
        "anthropic" => "anthropic",
        "google" | "gemini-decisions" => "google",
        _ => "bearer",
    }
}

#[derive(Clone, Copy)]
pub struct StaticPreset {
    pub provider: &'static str,
    pub api: &'static str,
    pub endpoint: &'static str,
    pub model: &'static str,
    pub key_env: &'static str,
    pub auth: &'static str,
}

impl StaticPreset {
    pub fn to_settings(self) -> Settings {
        Settings {
            provider: self.provider.to_string(),
            api: self.api.to_string(),
            endpoint: self.endpoint.to_string(),
            model: self.model.to_string(),
            key_env: self.key_env.to_string(),
            auth: self.auth.to_string(),
            allow_local: false,
        }
    }
}

pub const PRESETS: &[StaticPreset] = &[
    StaticPreset {
        provider: "typesafe",
        api: "system-one",
        endpoint: "https://api.typesafe.ai/v1/systemone",
        model: "jev-latest",
        key_env: "TYPESAFE_API_KEY",
        auth: "bearer",
    },
    StaticPreset {
        provider: "subq",
        api: "system-one",
        endpoint: "https://api.subq.ai/v1/systemone",
        model: "subq-snap-preview",
        key_env: "SUBQ_API_KEY",
        auth: "bearer",
    },
    StaticPreset {
        provider: "openrouter",
        api: "system-one",
        endpoint: "https://openrouter.ai/api/v1/systemone",
        model: "~typesafe/jev-latest",
        key_env: "OPENROUTER_API_KEY",
        auth: "bearer",
    },
    StaticPreset {
        provider: "vercel",
        api: "system-one",
        endpoint: "https://ai-gateway.vercel.sh/typesafe/v1/systemone",
        model: "typesafe-ai/jev",
        key_env: "AI_GATEWAY_API_KEY",
        auth: "bearer",
    },
    StaticPreset {
        provider: "vercel-evaluate",
        api: "vercel-evaluate",
        endpoint: "https://ai-gateway.vercel.sh/v1/evaluate",
        model: "typesafe-ai/jev",
        key_env: "AI_GATEWAY_API_KEY",
        auth: "bearer",
    },
    StaticPreset {
        provider: "vercel-decisions",
        api: "openai-decisions",
        endpoint: "https://ai-gateway.vercel.sh/v1/decisions",
        model: "openai/gpt-6-luna-decisions",
        key_env: "AI_GATEWAY_API_KEY",
        auth: "bearer",
    },
    StaticPreset {
        provider: "openai",
        api: "openai-decisions",
        endpoint: "https://api.openai.com/v1/decisions",
        model: "gpt-6-luna",
        key_env: "OPENAI_API_KEY",
        auth: "bearer",
    },
    StaticPreset {
        provider: "gemini",
        api: "gemini-decisions",
        endpoint: "https://generativelanguage.googleapis.com/v1beta/decisions",
        model: "gemini-decision-2",
        key_env: "GEMINI_API_KEY",
        auth: "google",
    },
    StaticPreset {
        provider: "cloudflare-workers-ai",
        api: "cloudflare",
        endpoint: "",
        model: "typesafe/jev",
        key_env: "CLOUDFLARE_API_TOKEN",
        auth: "bearer",
    },
    StaticPreset {
        provider: "opencode",
        api: "system-one",
        endpoint: "https://opencode.ai/zen/v1/systemone",
        model: "jev-1.13",
        key_env: "OPENCODE_API_KEY",
        auth: "bearer",
    },
    StaticPreset {
        provider: "llama.cpp",
        api: "llama-cpp",
        endpoint: "http://127.0.0.1:8080",
        model: "local",
        key_env: "LLAMA_API_KEY",
        auth: "bearer",
    },
    StaticPreset {
        provider: "llama-system-one",
        api: "llama-system-one",
        endpoint: "http://127.0.0.1:8080/v1/systemone",
        model: "local",
        key_env: "LLAMA_API_KEY",
        auth: "bearer",
    },
    StaticPreset {
        provider: "anthropic",
        api: "anthropic",
        endpoint: "https://api.anthropic.com/v1/messages",
        model: "claude-haiku-4-5-20251001",
        key_env: "ANTHROPIC_API_KEY",
        auth: "anthropic",
    },
    StaticPreset {
        provider: "google",
        api: "google",
        endpoint: "",
        model: "gemini-2.5-flash",
        key_env: "GEMINI_API_KEY",
        auth: "google",
    },
    StaticPreset {
        provider: "custom",
        api: "",
        endpoint: "",
        model: "",
        key_env: "DECISION_API_KEY",
        auth: "",
    },
];

pub fn preset(provider: &str) -> CoreResult<Settings> {
    PRESETS
        .iter()
        .find(|p| p.provider == provider)
        .map(|p| p.to_settings())
        .ok_or_else(|| crate::result::ErrInfo::new(22, "Unknown decision provider"))
}

fn is_hex(s: &str) -> bool {
    s.bytes().all(|b| b.is_ascii_hexdigit())
}

fn model_text(value: &str) -> bool {
    value.chars().all(|ch| {
        let n = ch as u32;
        n >= 32 && n != 127
    })
}

pub fn model_valid(model: &str) -> bool {
    !model.is_empty() && cp_length(model) <= 256 && model_text(model)
}

fn cloud_alias(model: &str) -> &str {
    match model {
        "@cf/cloudflare/clef" => "clef",
        "@cf/cloudflare/clef-flash" => "clef-flash",
        other => other,
    }
}

pub fn canonical_model<'a>(model: &'a str, api: &str) -> &'a str {
    if api == "cloudflare" {
        cloud_alias(model)
    } else {
        model
    }
}

pub fn cloud_model(model: &str) -> bool {
    model == "clef" || model == "clef-flash"
}

fn cloud_endpoint(model: &str, account: &str, known: bool) -> CoreResult<String> {
    if known {
        return Ok(format!(
            "https://api.cloudflare.com/client/v4/accounts/{}/ai/run/@cf/cloudflare/{}",
            account, model
        ));
    }
    if model != "typesafe/jev" {
        return fail(22, "Unknown Cloudflare model requires an explicit endpoint");
    }
    Ok(format!(
        "https://api.cloudflare.com/client/v4/accounts/{}/ai/run",
        account
    ))
}

fn default_endpoint(
    provider: &str,
    endpoint: &str,
    model: &str,
    account: &str,
) -> CoreResult<String> {
    if provider == "cloudflare-workers-ai" {
        if cp_length(account) != 32 || !is_hex(account) {
            return fail(
                22,
                "CLOUDFLARE_ACCOUNT_ID must be a 32-character hexadecimal account ID",
            );
        }
        return cloud_endpoint(model, account, cloud_model(model));
    }
    if provider == "google" {
        if !http::host_chars(model) {
            return fail(22, "Invalid Google model path");
        }
        return Ok(format!(
            "https://generativelanguage.googleapis.com/v1beta/models/{}:generateContent",
            model
        ));
    }
    Ok(endpoint.to_string())
}

fn images_present(value: Option<&Json>) -> CoreResult<bool> {
    match value {
        None => Ok(false),
        Some(Json::Arr(items)) => Ok(!items.is_empty()),
        Some(_) => fail(22, "Decision images must be an array"),
    }
}

fn media_present(value: Option<&Json>) -> CoreResult<(bool, bool)> {
    let Some(v) = value else {
        return Ok((false, false));
    };
    let Json::Arr(items) = v else {
        return fail(22, "Decision media must be an array");
    };
    let mut has_image = false;
    let mut has_non_image = false;
    for item in items {
        let t = match item {
            Json::Obj(_) => field(item, "type"),
            _ => None,
        };
        if matches!(t, Some(Json::Str(s)) if s == "image") {
            has_image = true;
        } else {
            has_non_image = true;
        }
    }
    Ok((has_image, has_non_image))
}

fn question_images_present(value: Option<&Json>) -> bool {
    let Some(Json::Obj(fields)) = value else {
        return false;
    };
    for (_, q) in fields {
        if let Json::Obj(_) = q {
            if let Some(Json::Arr(items)) = field(q, "images") {
                if !items.is_empty() {
                    return true;
                }
            }
        }
    }
    false
}

pub fn image_capable(provider: &str, api: &str, model: &str) -> bool {
    (api == "cloudflare" && cloud_model(model))
        || api == "llama-system-one"
        || (api == "system-one" && (provider == "subq" || provider == "typesafe"))
        || (api == "openai-decisions" && provider != "vercel-decisions")
        || api == "gemini-decisions"
        || api == "anthropic"
        || api == "google"
}

fn check_temperature(value: Option<&Json>, api: &str) -> CoreResult<()> {
    match value {
        None => Ok(()),
        Some(Json::Num(_)) => {
            if api == "llama-cpp" || api == "google" {
                Ok(())
            } else {
                fail(22, "Temperature is unsupported by this decision transport")
            }
        }
        Some(_) => fail(22, "Decision temperature must be a number"),
    }
}

const OPTION_PROVIDERS: &[&str] = &[
    "openrouter",
    "vercel",
    "typesafe",
    "vercel-evaluate",
    "vercel-decisions",
];
const OPTION_APIS: &[&str] = &["vercel-evaluate", "anthropic", "google", "openai-decisions"];

fn check_provider_options(value: Option<&Json>, provider: &str, api: &str) -> CoreResult<()> {
    match value {
        None => Ok(()),
        Some(Json::Obj(_)) => {
            if OPTION_PROVIDERS.contains(&provider) || OPTION_APIS.contains(&api) {
                Ok(())
            } else {
                fail(
                    22,
                    "providerOptions is unsupported by this decision transport",
                )
            }
        }
        Some(_) => fail(22, "Decision providerOptions must be an object"),
    }
}

fn custom_explicit(request: &Json, custom: bool) -> CoreResult<()> {
    if !custom {
        return Ok(());
    }
    let api = string_option(field(request, "api"), "")?;
    let model = string_option(field(request, "model"), "")?;
    let endpoint = string_option(field(request, "endpoint"), "")?;
    if api.is_empty() || model.is_empty() || endpoint.is_empty() {
        return fail(22, "custom requires explicit api, endpoint and model");
    }
    Ok(())
}

pub fn vercel_endpoint(endpoint: &str) -> bool {
    let lower = to_lower(http::authority(endpoint));
    lower.split(':').next().unwrap_or("") == "ai-gateway.vercel.sh"
}

fn configure(
    request: &Json,
    settings: &Settings,
    model_env: &str,
    endpoint_env: &str,
    account: &str,
) -> CoreResult<Settings> {
    custom_explicit(request, settings.provider == "custom")?;
    let api = string_option(field(request, "api"), &settings.api)?;
    if !api_valid(api) {
        return fail(22, "Unknown decision API");
    }
    if settings.provider != "custom" && api != settings.api {
        return fail(22, "Decision API does not match provider preset");
    }
    let raw_model = string_option(field(request, "model"), fallback(model_env, &settings.model))?;
    let selected_model = canonical_model(raw_model, api);
    if !model_valid(selected_model) {
        return fail(22, "Invalid decision model");
    }
    let override_ep = string_option(field(request, "endpoint"), endpoint_env)?;
    let selected_endpoint = if override_ep.is_empty() {
        default_endpoint(&settings.provider, &settings.endpoint, selected_model, account)?
    } else {
        override_ep.to_string()
    };
    let allow_local = bool_option(field(request, "allowLocal"))?;
    let allow_generated = bool_option(field(request, "allowGenerated"))?;
    if !http::url_valid(&selected_endpoint, allow_local) {
        return fail(
            22,
            "Invalid decision endpoint; HTTP requires exact loopback and allowLocal:true",
        );
    }
    if (api == "llama-cpp" || api == "llama-system-one") && !allow_local {
        return fail(22, "Local decision APIs require allowLocal:true");
    }
    if (api == "anthropic" || api == "google") && !allow_generated {
        return fail(22, "Generated decisions require allowGenerated:true");
    }
    let images = images_present(field(request, "images"))?;
    let (has_image, has_non_image) = media_present(field(request, "media"))?;
    if (images || has_image)
        && !(image_capable(&settings.provider, api, selected_model)
            && !vercel_endpoint(&selected_endpoint))
    {
        return fail(22, "Images are unsupported by this decision transport");
    }
    if has_non_image && api != "gemini-decisions" {
        return fail(
            22,
            "Audio, video and document media are supported only by gemini-decisions",
        );
    }
    if question_images_present(field(request, "questions"))
        && !(api == "openai-decisions"
            && settings.provider != "vercel-decisions"
            && !vercel_endpoint(&selected_endpoint))
    {
        return fail(
            22,
            "Per-question images are supported only by direct openai-decisions",
        );
    }
    check_temperature(field(request, "temperature"), api)?;
    check_provider_options(field(request, "providerOptions"), &settings.provider, api)?;
    Ok(Settings {
        provider: settings.provider.clone(),
        api: api.to_string(),
        endpoint: selected_endpoint,
        model: selected_model.to_string(),
        key_env: settings.key_env.clone(),
        auth: auth_for(api).to_string(),
        allow_local,
    })
}

pub fn configure_explicit(
    request: &Json,
    settings: &Settings,
    model_env: &str,
    endpoint_env: &str,
    account: &str,
    explicit: Option<&Json>,
) -> CoreResult<Settings> {
    if explicit.is_none() {
        configure(request, settings, model_env, endpoint_env, account)
    } else {
        configure(request, settings, "", "", account)
    }
}

pub fn resolve(
    request: &Json,
    provider_env: &str,
    model_env: &str,
    endpoint_env: &str,
    account: &str,
) -> CoreResult<Settings> {
    codec::validate_with_limit(request, 16_777_216)?;
    if !matches!(request, Json::Obj(_)) {
        return fail(22, "Decision request must be an object");
    }
    let provider = string_option(field(request, "provider"), fallback(provider_env, "typesafe"))?;
    let settings = preset(canonical(provider))?;
    configure_explicit(
        request,
        &settings,
        model_env,
        endpoint_env,
        account,
        field(request, "provider"),
    )
}

fn discovery_endpoint(provider: &str, endpoint: &str, model: &str) -> String {
    if provider == "cloudflare-workers-ai" {
        "https://api.cloudflare.com/client/v4/accounts/{account}/ai/run".to_string()
    } else if provider == "google" {
        format!(
            "https://generativelanguage.googleapis.com/v1beta/models/{}:generateContent",
            model
        )
    } else {
        endpoint.to_string()
    }
}

fn image_support(provider: &str, api: &str) -> &'static str {
    if provider == "custom" || api == "cloudflare" || api == "llama-system-one" {
        "model-dependent"
    } else if provider == "openai"
        || provider == "subq"
        || provider == "typesafe"
        || api == "gemini-decisions"
        || api == "anthropic"
        || api == "google"
    {
        "supported"
    } else {
        "unsupported"
    }
}

pub fn descriptor(p: &StaticPreset) -> Json {
    Json::Obj(vec![
        ("provider".to_string(), Json::Str(p.provider.to_string())),
        ("api".to_string(), Json::Str(p.api.to_string())),
        ("defaultModel".to_string(), Json::Str(p.model.to_string())),
        (
            "endpoint".to_string(),
            Json::Str(discovery_endpoint(p.provider, p.endpoint, p.model)),
        ),
        (
            "credentialEnv".to_string(),
            Json::Str(p.key_env.to_string()),
        ),
        (
            "imageSupport".to_string(),
            Json::Str(image_support(p.provider, p.api).to_string()),
        ),
        (
            "generated".to_string(),
            Json::Bool(p.api == "anthropic" || p.api == "google"),
        ),
    ])
}

pub fn providers() -> Json {
    Json::Arr(PRESETS.iter().map(descriptor).collect())
}
