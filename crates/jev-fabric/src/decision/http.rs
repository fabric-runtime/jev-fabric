//! Decision HTTP exchange driver (`src/decision/http.ts`).

use jev_core::decision::http_core::{self as policy, Exchange};
use jev_core::result::{fail, CoreResult};

#[cfg(feature = "http")]
use crate::http::HttpClient;

#[cfg(feature = "http")]
fn send_pooled(req: &policy::DecisionHttpRequest, cached: Option<&HttpClient>) -> CoreResult<Exchange> {
    let ca = std::env::var("CURL_CA_BUNDLE").ok();
    let owned;
    let client = match cached {
        Some(c) if ca.as_deref().unwrap_or("").is_empty() => c,
        _ => {
            owned = HttpClient::new(ca.as_deref())
                .map_err(|_| jev_core::result::ErrInfo::new(1, policy::TRANSPORT_FAILED))?;
            &owned
        }
    };

    let mut owned_headers: Vec<(String, String)> = vec![
        ("Content-Type".to_string(), "application/json".to_string()),
        ("Accept".to_string(), "application/json".to_string()),
        ("Accept-Encoding".to_string(), "identity".to_string()),
    ];
    owned_headers.extend(policy::auth_headers(&req.key, &req.auth));
    for line in &req.extra {
        if let Some((k, v)) = line.split_once(": ") {
            owned_headers.push((k.to_string(), v.to_string()));
        }
    }
    let header_refs: Vec<(&str, &str)> = owned_headers
        .iter()
        .map(|(k, v)| (k.as_str(), v.as_str()))
        .collect();

    let (status, bytes) = client
        .post_bounded(
            &req.url,
            &header_refs,
            &req.body,
            req.timeout,
            policy::BYTES_MAX,
        )
        .map_err(|_| jev_core::result::ErrInfo::new(1, policy::TRANSPORT_FAILED))?;
    policy::exchange_of(status, bytes)
}

#[cfg(not(feature = "http"))]
fn send_pooled(req: &policy::DecisionHttpRequest) -> CoreResult<Exchange> {
    let argv: Vec<String> = policy::ARGV.iter().map(|s| s.to_string()).collect();
    let raw = crate::proc::capture(
        &argv,
        req.config.as_bytes(),
        req.timeout,
        policy::CAPTURE_LIMIT,
        None,
        None,
    )
    .map(|r| (r.code, r.flags, r.stdout));
    policy::captured_exchange(raw)
}

pub fn exchange_with(
    url: &str,
    key: &str,
    body: &str,
    timeout: u64,
    allow_local: bool,
    auth: &str,
    headers: &[String],
    #[cfg(feature = "http")] cached: Option<&HttpClient>,
) -> CoreResult<Exchange> {
    let plan = policy::request_with(url, key, body, timeout, allow_local, auth, headers)?;
    #[cfg(feature = "http")]
    {
        send_pooled(&plan, cached)
    }
    #[cfg(not(feature = "http"))]
    {
        send_pooled(&plan)
    }
}

pub fn exchange(
    url: &str,
    key: &str,
    body: &str,
    timeout: u64,
    allow_local: bool,
    auth: &str,
    #[cfg(feature = "http")] cached: Option<&HttpClient>,
) -> CoreResult<Exchange> {
    #[cfg(feature = "http")]
    {
        exchange_with(url, key, body, timeout, allow_local, auth, &[], cached)
    }
    #[cfg(not(feature = "http"))]
    {
        exchange_with(url, key, body, timeout, allow_local, auth, &[])
    }
}

#[allow(dead_code)]
pub fn post(
    url: &str,
    key: &str,
    body: &str,
    timeout: u64,
    allow_local: bool,
    auth: &str,
    #[cfg(feature = "http")] cached: Option<&HttpClient>,
) -> CoreResult<Vec<u8>> {
    #[cfg(feature = "http")]
    let ex = exchange(url, key, body, timeout, allow_local, auth, cached)?;
    #[cfg(not(feature = "http"))]
    let ex = exchange(url, key, body, timeout, allow_local, auth)?;
    policy::accept_exchange(ex)
}

#[allow(dead_code)]
fn _unused_fail() {
    let _ = fail::<()>(1, "");
}
