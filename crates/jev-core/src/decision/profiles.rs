//! Decision profiles (`src/decision/profiles.ts`).

use alloc::string::{String, ToString};
use alloc::vec;
use alloc::vec::Vec;

use crate::codec::{self, field, find_field, Json, Member};
use crate::decision::{config, http_core as http, w, wire};
use crate::result::{fail, CoreResult};
use crate::text::to_lower;

pub const PROFILES_LIMIT: usize = 65_536;

#[derive(Debug, Clone)]
pub struct Document {
    pub profiles: Vec<Member>,
    pub default: String,
}

#[derive(Debug, Clone)]
pub struct Selected {
    pub request: Json,
    pub profile: String,
}

fn check_name(text: &str) -> CoreResult<&str> {
    if wire::profile_name(text) {
        Ok(text)
    } else {
        fail(22, "Invalid decision profile name")
    }
}

fn selector(value: Option<&Json>) -> CoreResult<&str> {
    match value {
        None => Ok(""),
        Some(Json::Str(s)) => check_name(s),
        Some(_) => fail(22, "Decision profile must be a string"),
    }
}

const SECRET_WORDS: &[&str] = &[
    "secret",
    "password",
    "credential",
    "apikey",
    "authorization",
];
const SECRET_KEYS: &[&str] = &[
    "auth",
    "headers",
    "token",
    "accesstoken",
    "refreshtoken",
    "privatekey",
];

pub fn secret_key(text: &str) -> bool {
    let key: String = to_lower(text)
        .chars()
        .filter(|c| c.is_ascii_alphanumeric())
        .collect();
    SECRET_WORDS.iter().any(|w| key.contains(w)) || SECRET_KEYS.contains(&key.as_str())
}

enum Work<'a> {
    Member(&'a str, &'a Json),
    Val(&'a Json),
}

pub fn secret_free(mut fuel: usize, root: &Json) -> bool {
    let mut work = vec![Work::Val(root)];
    while let Some(item) = work.pop() {
        if fuel == 0 {
            return false;
        }
        fuel -= 1;
        match item {
            Work::Member(k, v) => {
                if secret_key(k) {
                    return false;
                }
                work.push(Work::Val(v));
            }
            Work::Val(Json::Obj(fields)) => {
                for (k, v) in fields.iter().rev() {
                    work.push(Work::Member(k, v));
                }
            }
            Work::Val(Json::Arr(items)) => {
                for v in items.iter().rev() {
                    work.push(Work::Val(v));
                }
            }
            Work::Val(_) => {}
        }
    }
    true
}

fn check_endpoint(value: Option<&Json>) -> CoreResult<()> {
    let Some(v) = value else { return Ok(()) };
    let Json::Str(s) = v else {
        return fail(22, "Decision endpoint must be a string");
    };
    if http::url_valid(s, true) {
        Ok(())
    } else {
        fail(
            22,
            "Invalid decision target endpoint; credentials and URL query options are forbidden",
        )
    }
}

fn check_api(value: Option<&Json>) -> CoreResult<()> {
    let Some(v) = value else { return Ok(()) };
    let Json::Str(s) = v else {
        return fail(22, "Decision API must be a known API string");
    };
    if config::APIS.contains(&s.as_str()) {
        Ok(())
    } else {
        fail(22, "Invalid decision target API")
    }
}

const TARGET_FIELDS: &[&str] = &[
    "provider",
    "api",
    "model",
    "endpoint",
    "allowLocal",
    "allowGenerated",
    "providerOptions",
    "temperature",
];

fn check_target(value: &Json) -> CoreResult<()> {
    if !secret_free(32_768, value) {
        return fail(22, "Decision targets must not contain credential or secret fields");
    }
    let fields = w::object(value)?;
    if !w::only(fields, TARGET_FIELDS) {
        return fail(22, "Unknown decision target field");
    }
    let provider = w::string(w::need(value, "provider")?)?;
    config::preset(config::canonical(provider))?;
    wire::optional_string(field(value, "provider"), 128)?;
    check_api(field(value, "api"))?;
    wire::optional_model(field(value, "model"))?;
    wire::optional_string(field(value, "endpoint"), 4096)?;
    check_endpoint(field(value, "endpoint"))?;
    wire::optional_bool(field(value, "allowLocal"))?;
    wire::optional_bool(field(value, "allowGenerated"))?;
    wire::check_options(field(value, "providerOptions"))?;
    wire::optional_temperature(field(value, "temperature"))?;
    Ok(())
}

pub fn document(value: &Json) -> CoreResult<Document> {
    let fields = w::object(value)?;
    if !w::only(fields, &["version", "defaultProfile", "profiles"]) {
        return fail(22, "Unknown decision profiles document field");
    }
    let v = w::scalar(w::need(value, "version")?, 0, 1)?;
    if v != 1 {
        return fail(22, "Decision profiles version must be 1");
    }
    let entries = w::object(w::need(value, "profiles")?)?;
    if entries.len() > 128 {
        return fail(22, "Too many decision profiles");
    }
    for (key, t) in entries {
        check_name(key)?;
        check_target(t)?;
    }
    let dflt = selector(field(value, "defaultProfile"))?;
    if !dflt.is_empty() && find_field(entries, dflt).is_none() {
        return fail(22, "Unknown default decision profile");
    }
    Ok(Document {
        profiles: entries.to_vec(),
        default: dflt.to_string(),
    })
}

pub fn read(text: &str) -> CoreResult<Document> {
    if text.is_empty() {
        return Ok(Document {
            profiles: Vec::new(),
            default: String::new(),
        });
    }
    let val = codec::read_with_limit(text, PROFILES_LIMIT)?;
    document(&val)
}

pub fn missing(fields: &[Member], overrides: &Json) -> Vec<Member> {
    fields
        .iter()
        .filter(|(key, _)| field(overrides, key).is_none())
        .cloned()
        .collect()
}

pub fn merge(base: &Json, overrides: &Json) -> CoreResult<Json> {
    let fields = w::object(base)?;
    let extra = w::object(overrides)?;
    let mut out = missing(fields, overrides);
    out.extend(extra.iter().cloned());
    Ok(Json::Obj(out))
}

pub fn remove(fields: &[Member], key: &str) -> Vec<Member> {
    fields
        .iter()
        .filter(|(k, _)| k != key)
        .cloned()
        .collect()
}

fn compatible(value: Option<&Json>, provider: &str) -> CoreResult<()> {
    let Some(v) = value else { return Ok(()) };
    let Json::Str(s) = v else {
        return fail(22, "Decision provider must be a string");
    };
    if config::canonical(s) == config::canonical(provider) {
        Ok(())
    } else {
        fail(22, "Decision profile conflicts with explicit provider")
    }
}

fn selected(request: Json, profile: &str, entries: &[Member]) -> CoreResult<Selected> {
    if profile.is_empty() {
        return Ok(Selected {
            request,
            profile: String::new(),
        });
    }
    check_name(profile)?;
    let entries_obj = Json::Obj(entries.to_vec());
    let t = w::need(&entries_obj, profile)?;
    let provider = w::string(w::need(t, "provider")?)?;
    compatible(field(&request, "provider"), provider)?;
    let merged = merge(t, &request)?;
    Ok(Selected {
        request: merged,
        profile: profile.to_string(),
    })
}

pub fn choose_profile<'a>(
    explicit: &'a str,
    provider: Option<&Json>,
    ambient: &'a str,
    dflt: &'a str,
) -> &'a str {
    config::fallback(
        explicit,
        if provider.is_some() {
            ""
        } else {
            config::fallback(ambient, dflt)
        },
    )
}

pub fn apply_document(request: &Json, doc: &Document, ambient: &str) -> CoreResult<Selected> {
    let fields = w::object(request)?;
    let explicit = selector(field(request, "profile"))?;
    let profile = choose_profile(explicit, field(request, "provider"), ambient, &doc.default);
    selected(Json::Obj(remove(fields, "profile")), profile, &doc.profiles)
}

pub fn apply(request: &Json, text: &str, ambient: &str) -> CoreResult<Selected> {
    let doc = read(text)?;
    apply_document(request, &doc, ambient)
}
