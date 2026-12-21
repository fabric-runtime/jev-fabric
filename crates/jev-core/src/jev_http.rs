//! HTTPS transport policy (`src/jev/http-core.ts`) and credential validation
//! (`src/jev/credential-core.ts`).

use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;

use crate::codec::{self, Json};
use crate::result::{fail, CoreResult};
use crate::text::{cp_length, trim};

pub const BODY_LIMIT: usize = 1_048_576;
pub const URL_MAX: usize = 4096;
pub const KEY_MAX: usize = 16_384;
pub const CONNECT_TIMEOUT_MS: u64 = 10_000;
pub const TIMEOUT_MAX_MS: u64 = 3_600_000;
pub const CAPTURE_LIMIT: usize = 1_048_580;

pub const ARGV: &[&str] = &[
    "curl",
    "--disable",
    "--silent",
    "--show-error",
    "--globoff",
    "--proto",
    "=https",
    "--proxy",
    "",
    "--noproxy",
    "*",
    "--connect-timeout",
    "10",
    "--max-filesize",
    "1048576",
    "--write-out",
    "\n%{http_code}",
    "--config",
    "-",
];

pub fn quote_curl(s: &str) -> String {
    let mut out = String::with_capacity(s.len() + 2);
    out.push('"');
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            '\u{000b}' => out.push_str("\\v"),
            other => out.push(other),
        }
    }
    out.push('"');
    out
}

pub fn visible(s: &str) -> bool {
    s.bytes().all(|b| (33..=126).contains(&b))
}

pub fn no_nul(s: &str) -> bool {
    !s.as_bytes().contains(&0)
}

pub fn key_valid(key: &str) -> bool {
    !key.is_empty() && cp_length(key) <= KEY_MAX && visible(key)
}

pub fn config(url: &str, key: &str, body: &str, ms: u64) -> String {
    let seconds = (ms + 999) / 1000;
    let auth = format!("Authorization: Bearer {}", key);
    format!(
        "url = {}\nrequest = \"POST\"\nheader = \"Content-Type: application/json\"\nheader = {}\ndata-binary = {}\nmax-time = {}\n",
        quote_curl(url),
        quote_curl(&auth),
        quote_curl(body),
        seconds
    )
}

pub fn valid(url: &str, key: &str, body: &str, timeout: u64) -> bool {
    url.starts_with("https://")
        && visible(url)
        && cp_length(url) <= URL_MAX
        && key_valid(key)
        && body.starts_with('{')
        && no_nul(body)
        && cp_length(body) <= BODY_LIMIT
        && (1..=TIMEOUT_MAX_MS).contains(&timeout)
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct HttpRequest {
    pub config: String,
    pub timeout: u64,
}

pub fn request(url: &str, key: &str, body: &str, timeout: u64) -> CoreResult<HttpRequest> {
    if !valid(url, key, body, timeout) {
        return fail(1, "Invalid HTTPS request configuration");
    }
    Ok(HttpRequest {
        config: config(url, key, body, timeout),
        timeout,
    })
}

pub fn http_error<T>(code: u16) -> CoreResult<T> {
    fail(1, format!("Jev HTTP {}; no automatic retry", code))
}

pub fn transport_failed<T>() -> CoreResult<T> {
    fail(
        1,
        "Jev transport failed, was interrupted, or exceeded its output bound",
    )
}

pub fn unavailable<T>() -> CoreResult<T> {
    fail(
        1,
        "Pooled HTTPS transport unavailable: libcurl could not be loaded",
    )
}

pub fn status(bytes: &[u8]) -> CoreResult<Vec<u8>> {
    let n = bytes.len();
    if n < 4 {
        return fail(1, "Missing HTTP transport status");
    }
    let (nl, a, b, c) = (bytes[n - 4], bytes[n - 3], bytes[n - 2], bytes[n - 1]);
    if nl != b'\n' || !a.is_ascii_digit() || !b.is_ascii_digit() || !c.is_ascii_digit() {
        return fail(1, "Invalid HTTP transport status");
    }
    let code = ((a - b'0') as u16) * 100 + ((b - b'0') as u16) * 10 + ((c - b'0') as u16);
    if (200..300).contains(&code) {
        Ok(bytes[..n - 4].to_vec())
    } else {
        http_error(code)
    }
}

pub fn captured(result: CoreResult<(i32, u32, Vec<u8>)>) -> CoreResult<Vec<u8>> {
    let Ok((code, flags, stdout)) = result else {
        return fail(1, "Jev transport could not start");
    };
    if code != 0 || flags != 0 {
        return transport_failed();
    }
    status(&stdout)
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Transport {
    Auto,
    Pooled,
    Exec,
}

pub fn transport(mode: &str) -> CoreResult<Transport> {
    match mode {
        "" | "auto" => Ok(Transport::Auto),
        "pooled" => Ok(Transport::Pooled),
        "exec" => Ok(Transport::Exec),
        _ => fail(1, "JEV_FABRIC_HTTP must be auto, pooled or exec"),
    }
}

pub fn pooled_status(code: u16, bytes: Vec<u8>) -> CoreResult<Vec<u8>> {
    if (200..300).contains(&code) {
        Ok(bytes)
    } else {
        http_error(code)
    }
}

// ---- Credential validation (`src/jev/credential-core.ts`) -------------------

pub fn check_credential(raw: &str) -> CoreResult<String> {
    let key = trim(raw);
    if key_valid(key) {
        Ok(key.to_string())
    } else {
        fail(1, "Invalid private credential")
    }
}

pub fn cred_output(bytes: &[u8], ok: bool) -> CoreResult<String> {
    if !ok {
        return fail(1, "Private credential command failed");
    }
    let Ok(text) = codec::decode_utf8(bytes) else {
        return fail(1, "Private credential command returned invalid text");
    };
    check_credential(&text)
}

pub fn cred_captured(result: CoreResult<(i32, u32, &[u8])>) -> CoreResult<String> {
    let Ok((code, flags, stdout)) = result else {
        return fail(1, "Private credential command failed");
    };
    cred_output(stdout, code == 0 && flags == 0)
}

const ARGV_ERROR: &str = "Credential command must be a JSON argv array";

pub fn cred_command(text: &str) -> CoreResult<Vec<String>> {
    let Ok(Json::Arr(items)) = codec::read(text) else {
        return fail(1, ARGV_ERROR);
    };
    let mut out = Vec::with_capacity(items.len());
    for item in items {
        let Json::Str(s) = item else {
            return fail(1, ARGV_ERROR);
        };
        out.push(s);
    }
    Ok(out)
}
