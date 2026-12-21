//! Decision target resolution driver (`src/decision/targets.ts`).

use jev_core::codec;
use jev_core::decision::profiles::PROFILES_LIMIT;
use jev_core::decision::targets_core::{self as core, Ambient, PreparedTarget};
use jev_core::result::{fail, CoreResult};

use crate::jev::read_input_limit;

fn env_var(name: &str) -> String {
    std::env::var(name).unwrap_or_default()
}

fn nonempty(text: CoreResult<String>) -> CoreResult<String> {
    match text {
        Ok(ref s) if s.is_empty() => fail(22, "Configured decision profiles document is empty"),
        other => other,
    }
}

pub fn profiles_source() -> CoreResult<String> {
    if let Ok(inline) = std::env::var("DECISION_PROFILES") {
        return nonempty(Ok(inline));
    }
    let path = env_var("DECISION_PROFILES_FILE");
    if path.is_empty() {
        return Ok(String::new());
    }
    nonempty(read_input_limit(&path, PROFILES_LIMIT))
}

pub fn ambient_from_env() -> Ambient {
    Ambient {
        selector: env_var("DECISION_PROFILE"),
        provider: env_var("DECISION_PROVIDER"),
        model: env_var("DECISION_MODEL"),
        endpoint: env_var("DECISION_ENDPOINT"),
        account: env_var("CLOUDFLARE_ACCOUNT_ID"),
    }
}

pub fn resolve(text: &str) -> CoreResult<PreparedTarget> {
    let profiles = profiles_source()?;
    core::resolve_with(text, &profiles, &ambient_from_env())
}

pub fn offline(text: &str) -> CoreResult<String> {
    let ready = resolve(text)?;
    codec::encode_with_limit(&core::resolution(&ready), core::LIMIT)
}
