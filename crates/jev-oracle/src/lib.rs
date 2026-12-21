//! Oracle exposing Rust `jev-core` (and `jev-fabric::store`) for native
//! `gdp-wired` law checks (`laws/*.ts`) via both C FFI (`cdylib`) and stdio.

use jev_core::codec::{self, field, Json};
use jev_core::print::{boolean, quote};
use jev_core::store as store_core;
use jev_core::time as time_core;
use jev_core::wire;

fn str_field<'a>(obj: &'a Json, key: &str) -> &'a str {
    match field(obj, key) {
        Some(Json::Str(s)) => s.as_str(),
        _ => "",
    }
}

fn u64_field(obj: &Json, key: &str) -> Option<u64> {
    match field(obj, key) {
        Some(Json::Num(lex)) => lex.parse::<u64>().ok(),
        _ => None,
    }
}

fn bool_field(obj: &Json, key: &str) -> bool {
    matches!(field(obj, key), Some(Json::Bool(true)))
}

fn handle(req: &Json) -> String {
    let op = str_field(req, "op");
    match op {
        "time.parsed" => {
            let given = bool_field(req, "given");
            let ms = u64_field(req, "ms").unwrap_or(0);
            let max = u64_field(req, "max").unwrap_or(0);
            match time_core::parsed(if given { Some(ms) } else { None }, max) {
                Ok(v) => format!("{{\"ok\":true,\"value\":{}}}", v),
                Err(e) => format!(
                    "{{\"ok\":false,\"code\":{},\"message\":{}}}",
                    e.code,
                    quote(&e.message)
                ),
            }
        }
        "time.parse" => {
            let raw = str_field(req, "raw");
            let max = u64_field(req, "max").unwrap_or(0);
            match time_core::parse(raw, max) {
                Ok(v) => format!("{{\"ok\":true,\"value\":{}}}", v),
                Err(e) => format!(
                    "{{\"ok\":false,\"code\":{},\"message\":{}}}",
                    e.code,
                    quote(&e.message)
                ),
            }
        }
        "time.config" => {
            let raw = str_field(req, "raw");
            let fallback = u64_field(req, "fallback").unwrap_or(0);
            let max = u64_field(req, "max").unwrap_or(0);
            match time_core::config(raw, fallback, max) {
                Ok(v) => format!("{{\"ok\":true,\"value\":{}}}", v),
                Err(e) => format!(
                    "{{\"ok\":false,\"code\":{},\"message\":{}}}",
                    e.code,
                    quote(&e.message)
                ),
            }
        }
        "time.remaining" => {
            let started = u64_field(req, "started").unwrap_or(0);
            let duration = u64_field(req, "duration").unwrap_or(0);
            let now = u64_field(req, "now").unwrap_or(0);
            let left = time_core::remaining(time_core::Budget { started, duration }, now);
            format!("{{\"left\":{}}}", left)
        }
        "time.cap" => {
            let left = u64_field(req, "left").unwrap_or(0);
            let local = u64_field(req, "local").unwrap_or(0);
            format!("{{\"ms\":{}}}", time_core::cap(left, local))
        }
        "store.decide" => {
            let answer = str_field(req, "answer");
            let mutating = bool_field(req, "mutating");
            match store_core::decide(answer, mutating) {
                store_core::Decision::Accept => "{\"d\":\"accept\"}".to_string(),
                store_core::Decision::Adopt => "{\"d\":\"adopt\"}".to_string(),
                store_core::Decision::Refuse(msg) => {
                    format!("{{\"d\":\"refuse\",\"message\":{}}}", quote(&msg))
                }
            }
        }
        "store.versioned" => {
            let n = u64_field(req, "n").unwrap_or(0);
            let shown = str_field(req, "shown");
            match store_core::versioned(n, shown) {
                store_core::Decision::Accept => "{\"d\":\"accept\"}".to_string(),
                store_core::Decision::Adopt => "{\"d\":\"adopt\"}".to_string(),
                store_core::Decision::Refuse(msg) => {
                    format!("{{\"d\":\"refuse\",\"message\":{}}}", quote(&msg))
                }
            }
        }
        "store.hostAttempt" => {
            let home = str_field(req, "home");
            let mutating = bool_field(req, "mutating");
            match jev_fabric::store::store_attempt_at(Some(home), mutating) {
                Ok(()) => "{\"ok\":true}".to_string(),
                Err(e) => format!(
                    "{{\"ok\":false,\"code\":{},\"message\":{}}}",
                    e.code,
                    quote(&e.message)
                ),
            }
        }
        "codec.decodeUtf8" => {
            let bytes: Vec<u8> = match field(req, "bytes") {
                Some(Json::Arr(items)) => items
                    .iter()
                    .filter_map(|v| match v {
                        Json::Num(lex) => lex.parse::<u8>().ok(),
                        _ => None,
                    })
                    .collect(),
                _ => Vec::new(),
            };
            match codec::decode_utf8(&bytes) {
                Ok(s) => {
                    let cps: Vec<String> = s.chars().map(|c| (c as u32).to_string()).collect();
                    format!("{{\"ok\":true,\"cps\":[{}]}}", cps.join(","))
                }
                Err(e) => format!(
                    "{{\"ok\":false,\"code\":{},\"message\":{}}}",
                    e.code,
                    quote(&e.message)
                ),
            }
        }
        "codec.scanStep" => {
            let mut s = codec::Scan {
                quoted: bool_field(req, "quoted"),
                escaped: bool_field(req, "escaped"),
                depth: u64_field(req, "depth").unwrap_or(0) as u32,
                work: u64_field(req, "work").unwrap_or(0) as u32,
            };
            let c = u64_field(req, "c").unwrap_or(0) as u32;
            let wide = bool_field(req, "wide");
            codec::scan_step(&mut s, c, wide);
            format!(
                "{{\"quoted\":{},\"escaped\":{},\"depth\":{},\"work\":{}}}",
                boolean(s.quoted),
                boolean(s.escaped),
                s.depth,
                s.work
            )
        }
        "codec.scanText" => {
            let text = str_field(req, "text");
            let bytes = u64_field(req, "bytes").unwrap_or(0) as usize;
            let work = u64_field(req, "work").unwrap_or(0) as u32;
            let error = str_field(req, "error");
            match codec::scan_text(text, bytes, work, error) {
                Ok(()) => "{\"ok\":true}".to_string(),
                Err(e) => format!(
                    "{{\"ok\":false,\"code\":{},\"message\":{}}}",
                    e.code,
                    quote(&e.message)
                ),
            }
        }
        "codec.parse" => {
            let text = str_field(req, "text");
            match codec::parse(text) {
                Ok(v) => {
                    let first_num = match &v {
                        Json::Arr(items) => match items.first() {
                            Some(Json::Num(lex)) => format!(",\"firstNum\":{}", quote(lex)),
                            _ => String::new(),
                        },
                        _ => String::new(),
                    };
                    format!("{{\"ok\":true{}}}", first_num)
                }
                Err(e) => format!(
                    "{{\"ok\":false,\"code\":{},\"message\":{}}}",
                    e.code,
                    quote(&e.message)
                ),
            }
        }
        "codec.writeWithFuel" => {
            let fuel = u64_field(req, "fuel").unwrap_or(0) as u32;
            let Some(val) = field(req, "value") else {
                return "{\"ok\":false,\"code\":22,\"message\":\"missing value\"}".to_string();
            };
            match codec::write_with_fuel(fuel, val) {
                Ok(text) => format!("{{\"ok\":true,\"value\":{}}}", quote(&text)),
                Err(e) => format!(
                    "{{\"ok\":false,\"code\":{},\"message\":{}}}",
                    e.code,
                    quote(&e.message)
                ),
            }
        }
        "wire.response" => {
            let request_text = str_field(req, "request");
            let response_text = str_field(req, "response");
            let parsed_req = match wire::request(request_text) {
                Ok(r) => r,
                Err(e) => {
                    return format!(
                        "{{\"ok\":false,\"stage\":\"request\",\"code\":{},\"message\":{}}}",
                        e.code,
                        quote(&e.message)
                    );
                }
            };
            match wire::response(response_text, &parsed_req) {
                Ok(_) => "{\"ok\":true}".to_string(),
                Err(e) => format!(
                    "{{\"ok\":false,\"stage\":\"response\",\"code\":{},\"message\":{}}}",
                    e.code,
                    quote(&e.message)
                ),
            }
        }
        _ => format!("{{\"ok\":false,\"message\":{}}}", quote("unknown op")),
    }
}

pub fn dispatch(line: &str) -> String {
    match codec::read(line) {
        Ok(req) => handle(&req),
        Err(e) => format!(
            "{{\"ok\":false,\"code\":{},\"message\":{}}}",
            e.code,
            quote(&e.message)
        ),
    }
}

#[no_mangle]
pub unsafe extern "C" fn jev_oracle_call(
    ptr: *const u8,
    len: usize,
    out_len: *mut usize,
) -> *mut u8 {
    let slice = std::slice::from_raw_parts(ptr, len);
    let input = std::str::from_utf8(slice).unwrap_or("");
    let reply = dispatch(input);
    let bytes = reply.into_bytes().into_boxed_slice();
    let reply_len = bytes.len();
    let raw = Box::into_raw(bytes) as *mut u8;
    *out_len = reply_len;
    raw
}

#[no_mangle]
pub unsafe extern "C" fn jev_oracle_free(ptr: *mut u8, len: usize) {
    if !ptr.is_null() {
        let slice = std::ptr::slice_from_raw_parts_mut(ptr, len);
        drop(Box::from_raw(slice));
    }
}
