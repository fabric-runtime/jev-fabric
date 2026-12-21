//! Decision HTTP policy (`src/decision/http-core.ts`).

use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec;
use alloc::vec::Vec;

use crate::codec::{self, Json};
use crate::jev_http::{key_valid, quote_curl, visible};
use crate::result::{fail, CoreResult};
use crate::text::cp_length;

pub const BYTES_MAX: usize = 16_777_216;
pub const CAPTURE_LIMIT: usize = 16_777_220;

pub const TRANSPORT_FAILED: &str =
    "Decision transport failed, timed out, was interrupted, or exceeded its output bound";

pub const EXTRA_HEADERS: &[&str] = &[
    "TypeSafe-Danger-Zone-Images: true",
    "TypeSafe-Danger-Zone-Long-Context: true",
];

pub const ARGV: &[&str] = &[
    "curl",
    "--disable",
    "--silent",
    "--show-error",
    "--globoff",
    "--proto",
    "=https,http",
    "--proto-redir",
    "=https",
    "--max-redirs",
    "0",
    "--proxy",
    "",
    "--noproxy",
    "*",
    "--connect-timeout",
    "10",
    "--max-filesize",
    "16777216",
    "--write-out",
    "\n%{http_code}",
    "--config",
    "-",
];

fn port(s: &str) -> bool {
    if s.is_empty() {
        return false;
    }
    let mut value: u32 = 0;
    for b in s.bytes() {
        if !b.is_ascii_digit() || value > 6553 {
            return false;
        }
        value = value * 10 + (b - b'0') as u32;
    }
    (1..=65535).contains(&value)
}

fn suffix(s: &str) -> bool {
    s.is_empty() || s.strip_prefix(':').is_some_and(port)
}

pub fn host_chars(s: &str) -> bool {
    s.bytes()
        .all(|b| b.is_ascii_alphanumeric() || b == b'.' || b == b'-')
}

fn host(s: &str) -> bool {
    !s.is_empty() && host_chars(s)
}

fn host_port(a: &str) -> bool {
    let mut parts = a.split(':');
    match (parts.next(), parts.next(), parts.next()) {
        (Some(h), None, None) => host(h),
        (Some(h), Some(p), None) => host(h) && port(p),
        _ => false,
    }
}

fn authority_valid(a: &str, ipv6: bool) -> bool {
    if ipv6 {
        a.strip_prefix("[::1]").is_some_and(suffix)
    } else {
        host_port(a)
    }
}

pub fn authority(url: &str) -> &str {
    let rest = if let Some(r) = url.strip_prefix("https://") {
        r
    } else {
        let mut chars = url.chars();
        for _ in 0..7 {
            chars.next();
        }
        chars.as_str()
    };
    rest.split('/').next().unwrap_or("")
}

fn local_authority(s: &str) -> bool {
    s.strip_prefix("127.0.0.1").is_some_and(suffix) || s.strip_prefix("[::1]").is_some_and(suffix)
}

pub fn is_local(url: &str) -> bool {
    (url.starts_with("https://") || url.starts_with("http://")) && local_authority(authority(url))
}

pub fn url_valid(url: &str, allow_local: bool) -> bool {
    let a = authority(url);
    cp_length(url) <= 4096
        && visible(url)
        && !url.contains('?')
        && !url.contains('#')
        && !url.contains('\\')
        && authority_valid(a, a.starts_with("[::1]"))
        && (url.starts_with("https://")
            || (allow_local && url.starts_with("http://") && local_authority(a)))
}

pub fn auth_valid(key: &str, local: bool, auth: &str) -> bool {
    match auth {
        "bearer" => key_valid(key) || (local && key.is_empty()),
        "anthropic" | "google" => key_valid(key),
        "none" => local && key.is_empty(),
        _ => false,
    }
}

pub fn auth_headers(key: &str, auth: &str) -> Vec<(String, String)> {
    match auth {
        "bearer" => {
            if key.is_empty() {
                Vec::new()
            } else {
                vec![("Authorization".to_string(), format!("Bearer {}", key))]
            }
        }
        "anthropic" => vec![
            ("x-api-key".to_string(), key.to_string()),
            ("anthropic-version".to_string(), "2023-06-01".to_string()),
        ],
        "google" => vec![("x-goog-api-key".to_string(), key.to_string())],
        _ => Vec::new(),
    }
}

pub fn headers_config(key: &str, auth: &str) -> String {
    let mut out = String::new();
    for (n, v) in auth_headers(key, auth) {
        if n == "anthropic-version" {
            out.push_str(&format!("header = \"{}: {}\"\n", n, v));
        } else {
            out.push_str(&format!("header = {}\n", quote_curl(&format!("{}: {}", n, v))));
        }
    }
    out
}

pub fn safe_chunk(s: &str) -> String {
    if let Some(rest) = s.strip_prefix('@') {
        format!("\\u0040{}", rest)
    } else {
        s.to_string()
    }
}

pub fn body_config(body: &str, mut budget: usize) -> CoreResult<String> {
    let mut out = String::new();
    let chars: Vec<char> = body.chars().collect();
    let mut i = 0usize;
    loop {
        let end = (i + 16_384).min(chars.len());
        let chunk: String = chars[i..end].iter().collect();
        let extra = if chunk.starts_with('@') { 5 } else { 0 };
        if budget < extra {
            return fail(22, "Decision encoded request exceeds 16 MiB");
        }
        budget -= extra;
        out.push_str(&format!("json = {}\n", quote_curl(&safe_chunk(&chunk))));
        i = end;
        if i >= chars.len() {
            break;
        }
    }
    Ok(out)
}

pub fn extra_valid(extra: &[String]) -> bool {
    extra.iter().all(|line| EXTRA_HEADERS.contains(&line.as_str()))
}

pub fn config(
    url: &str,
    key: &str,
    data: &str,
    ms: u64,
    auth: &str,
    extra: &[String],
) -> String {
    let mut extra_lines = String::new();
    for line in extra {
        extra_lines.push_str(&format!("header = {}\n", quote_curl(line)));
    }
    format!(
        "url = {}\nrequest = \"POST\"\nheader = \"Content-Type: application/json\"\n{}{}{}max-time = {}\n",
        quote_curl(url),
        headers_config(key, auth),
        extra_lines,
        data,
        (ms + 999) / 1000
    )
}

#[derive(Debug, Clone)]
pub struct DecisionHttpRequest {
    pub url: String,
    pub key: String,
    pub body: String,
    pub timeout: u64,
    pub auth: String,
    pub extra: Vec<String>,
    pub config: String,
}

pub fn request_with(
    url: &str,
    key: &str,
    body: &str,
    timeout: u64,
    allow_local: bool,
    auth: &str,
    extra: &[String],
) -> CoreResult<DecisionHttpRequest> {
    if !extra_valid(extra) {
        return fail(22, "Invalid decision header");
    }
    if !url_valid(url, allow_local) {
        return fail(22, "Invalid decision endpoint");
    }
    if !auth_valid(key, allow_local && is_local(url), auth) {
        return fail(22, "Invalid decision authentication");
    }
    if !(1..=3_600_000).contains(&timeout) {
        return fail(22, "Invalid decision timeout");
    }
    let checked = codec::read_with_limit(body, BYTES_MAX)?;
    if !matches!(checked, Json::Obj(_)) {
        return fail(22, "Decision request body must be a JSON object");
    }
    if body.len() > BYTES_MAX {
        return fail(22, "JSON string/byte limit");
    }
    let left = BYTES_MAX - body.len();
    let data = body_config(body, left)?;
    let cfg = config(url, key, &data, timeout, auth, extra);
    Ok(DecisionHttpRequest {
        url: url.to_string(),
        key: key.to_string(),
        body: body.to_string(),
        timeout,
        auth: auth.to_string(),
        extra: extra.to_vec(),
        config: cfg,
    })
}

#[derive(Debug, Clone)]
pub struct Exchange {
    pub status: u16,
    pub bytes: Vec<u8>,
}

pub fn exchange_of(status: u16, bytes: Vec<u8>) -> CoreResult<Exchange> {
    if !(100..=599).contains(&status) {
        return fail(22, "Invalid decision HTTP status");
    }
    if bytes.len() > BYTES_MAX {
        return fail(22, "Decision response exceeds 16 MiB");
    }
    Ok(Exchange { status, bytes })
}

pub fn exchange_status(bytes: &[u8]) -> CoreResult<Exchange> {
    let n = bytes.len();
    if n < 4 {
        return fail(1, "Missing decision HTTP status");
    }
    let (nl, a, b, c) = (bytes[n - 4], bytes[n - 3], bytes[n - 2], bytes[n - 1]);
    if nl != b'\n' || !a.is_ascii_digit() || !b.is_ascii_digit() || !c.is_ascii_digit() {
        return fail(1, "Invalid decision HTTP status");
    }
    let code = ((a - b'0') as u16) * 100 + ((b - b'0') as u16) * 10 + ((c - b'0') as u16);
    exchange_of(code, bytes[..n - 4].to_vec())
}

pub fn captured_exchange(result: CoreResult<(i32, u32, Vec<u8>)>) -> CoreResult<Exchange> {
    let Ok((code, flags, stdout)) = result else {
        return fail(1, "Decision transport could not start");
    };
    if code != 0 || flags != 0 {
        return fail(1, TRANSPORT_FAILED);
    }
    exchange_status(&stdout)
}

pub fn accept_exchange(e: Exchange) -> CoreResult<Vec<u8>> {
    if (200..300).contains(&e.status) {
        Ok(e.bytes)
    } else {
        fail(e.status as i32, format!("Decision HTTP {}; no automatic retry", e.status))
    }
}
