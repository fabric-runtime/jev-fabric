//! Pure policy (`src/serve/core.ts`) and hub bookkeeping (`src/serve/hub.ts`)
//! for `serve` (Protocol 2 concurrent JSONL session).

use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec;
use alloc::vec::Vec;

use crate::cli::{self, FEATURES, PROTOCOL};
use crate::codec::{self, field, Json};
use crate::jobs as jobs_core;
use crate::print::quote;
use crate::result::{fail, CoreResult, ErrInfo};
use crate::store as store_core;
use crate::streams;
use crate::text::{cp_length, cp_take, trim};
use crate::time as time_core;
use crate::wire;

pub const LINE_MAX: usize = 16_777_216;
pub const CAPTURE_MAX: usize = 1_048_577;
pub const ARGV_MAX: usize = 57;
pub const GRACE: u64 = 2_000;
pub const CONTROL_MAX: u64 = 15_000;
pub const READS_MAX: usize = 16_777_216;
pub const READ_CHUNK: usize = 65_536;
pub const MAX_TIMEOUT: u64 = 3_600_000;

pub const CHILDREN_MAX: usize = 16;
pub const PENDING_MAX: usize = 64;
pub const WORKER_GRACE: u64 = 5_000;

pub const UNKNOWN_OP: &str = "unknown op: use exec, start, spawn, write, closeInput, read, status, events, wait, stop, watch, list, capabilities, validate, jev, decide, validateDecision, decisionProviders, resolveDecision or cancel";

pub const EXPIRED_CODE: i32 = 124;
pub const EXPIRED_MSG: &str = "serve deadline expired";
pub const UNKNOWN_CHILD_MSG: &str = "unknown session child for this connection";
pub const TOO_MANY_CHILDREN_MSG: &str = "this connection already has 16 running session children";
pub const TOO_MANY_PENDING_MSG: &str = "too many pending requests for this session child";
pub const CLOSED_MSG: &str = "session child stdin is closed";
pub const GONE_MSG: &str = "session child is no longer reading its input";
pub const NOT_STARTED_MSG: &str = "session child did not start";

pub fn features() -> &'static [&'static str] {
    FEATURES
}

// ---- Line framing -----------------------------------------------------------

#[derive(Debug, Default, Clone)]
pub struct Framer {
    pub pending: Vec<Vec<u8>>,
    pub size: usize,
}

impl Framer {
    pub fn new() -> Self {
        Self::default()
    }
}

fn join_strip_cr(pieces: &[Vec<u8>], tail: Option<&[u8]>) -> Vec<u8> {
    let mut total = 0usize;
    for p in pieces {
        total += p.len();
    }
    if let Some(t) = tail {
        total += t.len();
    }
    let mut out = Vec::with_capacity(total);
    for p in pieces {
        out.extend_from_slice(p);
    }
    if let Some(t) = tail {
        out.extend_from_slice(t);
    }
    if out.last() == Some(&b'\r') {
        out.pop();
    }
    out
}

pub fn frame(mut f: Framer, bytes: &[u8]) -> (Vec<Vec<u8>>, Framer) {
    let mut lines = Vec::new();
    let mut from = 0usize;
    while let Some(rel) = bytes[from..].iter().position(|&b| b == b'\n') {
        let nl = from + rel;
        lines.push(join_strip_cr(&f.pending, Some(&bytes[from..nl])));
        f.pending.clear();
        f.size = 0;
        from = nl + 1;
    }
    if from < bytes.len() {
        f.pending.push(bytes[from..].to_vec());
        f.size += bytes.len() - from;
    }
    (lines, f)
}

pub const fn overflowed(f: &Framer) -> bool {
    f.size > LINE_MAX
}

pub fn last(f: &Framer) -> Vec<Vec<u8>> {
    if f.pending.is_empty() {
        Vec::new()
    } else {
        vec![join_strip_cr(&f.pending, None)]
    }
}

// ---- Session options & banner -----------------------------------------------

pub fn deadline(raw: Option<&str>) -> CoreResult<u64> {
    match raw.and_then(time_core::read_u32) {
        Some(ms) => Ok(ms as u64),
        None => fail(2, "serve timeout must be 1..86400000 milliseconds"),
    }
}

const BUDGETS: &str = "serve budgets must be integers: [max-evaluations [max-tokens]]";

fn count(raw: &str) -> CoreResult<u32> {
    time_core::read_u32(raw).ok_or_else(|| ErrInfo::new(2, BUDGETS))
}

pub fn budget(args: &[String]) -> CoreResult<(u32, u32)> {
    match args.len() {
        0 => Ok((1, 100_000)),
        1 => Ok((count(&args[0])?, 100_000)),
        2 => Ok((count(&args[0])?, count(&args[1])?)),
        _ => fail(2, "usage: serve [--timeout-ms N] [max-evaluations [max-tokens]]"),
    }
}

pub fn serve_options(args: &[String]) -> CoreResult<(u32, u32, u32)> {
    let (concurrency, rest) = if args.first().map(String::as_str) == Some("--decision-concurrency") {
        let Some(raw) = args.get(1) else {
            return fail(2, cli::DECISION_CONCURRENCY_ERROR);
        };
        (cli::decision_concurrency_checked(raw)?, &args[2..])
    } else {
        (cli::DECISION_CONCURRENCY_DEFAULT, args)
    };
    let (calls, tokens) = budget(rest)?;
    Ok((concurrency, calls, tokens))
}

pub fn banner(version: &str, platform: &str, timeout: u64, calls: u32, tokens: u32) -> String {
    banner_with_concurrency(
        version,
        platform,
        timeout,
        calls,
        tokens,
        cli::DECISION_CONCURRENCY_DEFAULT,
    )
}

pub fn banner_with_concurrency(
    version: &str,
    platform: &str,
    timeout: u64,
    calls: u32,
    tokens: u32,
    decision_concurrency: u32,
) -> String {
    if decision_concurrency <= cli::DECISION_CONCURRENCY_DEFAULT {
        format!(
            "{{\"ready\":{{\"protocol\":{},\"version\":{},\"timeoutMs\":{},\"maxEvaluations\":{},\"maxTokens\":{},\"store\":{},\"platform\":{},\"features\":{}}}}}",
            PROTOCOL,
            quote(version),
            timeout,
            calls,
            tokens,
            store_core::VERSION,
            quote(platform),
            cli::features_json()
        )
    } else {
        format!(
            "{{\"ready\":{{\"protocol\":{},\"version\":{},\"timeoutMs\":{},\"maxEvaluations\":{},\"maxTokens\":{},\"decisionConcurrency\":{},\"store\":{},\"platform\":{},\"features\":{}}}}}",
            PROTOCOL,
            quote(version),
            timeout,
            calls,
            tokens,
            decision_concurrency,
            store_core::VERSION,
            quote(platform),
            cli::features_json()
        )
    }
}

// ---- Requests ---------------------------------------------------------------

#[derive(Debug, Clone)]
pub enum Op {
    Exec {
        argv: Vec<String>,
        input: String,
        timeout: Option<u64>,
        cwd: String,
    },
    Start {
        argv: Vec<String>,
        timeout: Option<u64>,
        label: String,
        cwd: String,
        pipe: bool,
    },
    Spawn {
        argv: Vec<String>,
        pipe: bool,
        timeout: Option<u64>,
        label: String,
        cwd: String,
        spool_bytes: u64,
    },
    Status {
        job: String,
    },
    Events {
        job: String,
        after: u32,
        wait: Option<u64>,
    },
    Wait {
        job: String,
        timeout: Option<u64>,
    },
    Stop {
        job: String,
    },
    Watch {
        job: String,
        literal: String,
        timeout: Option<u64>,
    },
    Write {
        job: String,
        text: String,
    },
    CloseInput {
        job: String,
    },
    Read {
        job: String,
        stream: String,
        offset: u64,
        max: u64,
        wait: Option<u64>,
        base64: bool,
    },
    List {
        sessions: bool,
    },
    Capabilities,
    Validate {
        request: Json,
    },
    DecisionProviders,
    ResolveDecision {
        request: Json,
    },
    ValidateDecision {
        request: Json,
    },
    Decide {
        request: Json,
        timeout: Option<u64>,
        credential: String,
        speculative: bool,
    },
    Cancel {
        target_id: Json,
    },
    Jev {
        request: Json,
        timeout: Option<u64>,
        provider: String,
        credential: String,
    },
}

pub fn id(value: &Json) -> Json {
    match field(value, "id") {
        Some(v @ Json::Str(_)) | Some(v @ Json::Num(_)) => v.clone(),
        _ => Json::Null,
    }
}

fn id_valid(found: Option<&Json>) -> CoreResult<()> {
    match found {
        None | Some(Json::Num(_)) => Ok(()),
        Some(Json::Str(s)) => {
            if cp_length(s) <= 128 {
                Ok(())
            } else {
                fail(22, "id must be at most 128 characters")
            }
        }
        Some(_) => fail(2, "id must be a string or number"),
    }
}

fn find<'a>(fields: &'a [(String, Json)], key: &str) -> Option<&'a Json> {
    fields.iter().find(|(k, _)| k == key).map(|(_, v)| v)
}

fn need<'a>(fields: &'a [(String, Json)], key: &str) -> CoreResult<&'a Json> {
    find(fields, key).ok_or_else(|| ErrInfo::new(2, format!("missing field: {}", key)))
}

fn as_str<'a>(value: &'a Json, key: &str) -> CoreResult<&'a str> {
    match value {
        Json::Str(s) => Ok(s.as_str()),
        _ => fail(2, format!("{} must be a string", key)),
    }
}

fn text_field<'a>(fields: &'a [(String, Json)], key: &str) -> CoreResult<&'a str> {
    as_str(need(fields, key)?, key)
}

fn optional_text(found: Option<&Json>, key: &str) -> CoreResult<String> {
    match found {
        None => Ok(String::new()),
        Some(v) => Ok(as_str(v, key)?.to_string()),
    }
}

fn job_field(fields: &[(String, Json)]) -> CoreResult<String> {
    let raw = text_field(fields, "job")?;
    if raw.is_empty() || raw.starts_with('-') {
        return fail(2, "job must be an id returned by start");
    }
    Ok(raw.to_string())
}

fn within(value: &Json, max: u64, message: &str) -> CoreResult<u64> {
    match value {
        Json::Num(lex) => match time_core::parse(lex, max) {
            Ok(ms) => Ok(ms),
            Err(_) => fail(2, message),
        },
        _ => fail(2, message),
    }
}

fn timeout_field(fields: &[(String, Json)], max: u64) -> CoreResult<Option<u64>> {
    match find(fields, "timeoutMs") {
        None => Ok(None),
        Some(v) => Ok(Some(within(
            v,
            max,
            &format!("timeoutMs must be an integer from 1 to {}", max),
        )?)),
    }
}

fn wait_ms_field(fields: &[(String, Json)]) -> CoreResult<Option<u64>> {
    match find(fields, "waitMs") {
        None => Ok(None),
        Some(v) => Ok(Some(within(
            v,
            300_000,
            "waitMs must be an integer from 1 to 300000",
        )?)),
    }
}

fn label_field(found: Option<&Json>) -> CoreResult<String> {
    match found {
        None => Ok(String::new()),
        Some(Json::Str(s)) => jobs_core::label_checked(s),
        Some(_) => fail(2, "label must be a string"),
    }
}

fn cwd_field(fields: &[(String, Json)]) -> CoreResult<String> {
    match find(fields, "cwd") {
        None => Ok(String::new()),
        Some(Json::Str(s)) => cli::cwd_checked(s),
        Some(_) => fail(2, "cwd must be a string"),
    }
}

fn choice<'a>(
    found: Option<&'a Json>,
    fallback: &'a str,
    choices: &[&str],
    message: &str,
) -> CoreResult<&'a str> {
    match found {
        None => Ok(fallback),
        Some(Json::Str(s)) if choices.contains(&s.as_str()) => Ok(s.as_str()),
        _ => fail(2, message),
    }
}

fn cursor_field(fields: &[(String, Json)]) -> CoreResult<u32> {
    match find(fields, "after") {
        None => Ok(0),
        Some(Json::Num(lex)) => time_core::read_u32(lex)
            .ok_or_else(|| ErrInfo::new(2, "after must be an event sequence number")),
        _ => fail(2, "after must be an event sequence number"),
    }
}

fn offset_field(found: Option<&Json>) -> CoreResult<u64> {
    match found {
        None => Ok(0),
        Some(Json::Num(lex)) => time_core::read_nat(lex)
            .ok_or_else(|| ErrInfo::new(2, "offset must be a byte offset (a non-negative integer)")),
        _ => fail(2, "offset must be a byte offset (a non-negative integer)"),
    }
}

fn max_field(found: Option<&Json>) -> CoreResult<u64> {
    match found {
        None => Ok(crate::spool::READ_DEFAULT),
        Some(v) => within(
            v,
            crate::spool::READ_MAX,
            "max must be an integer from 1 to 4194304",
        ),
    }
}

fn spool_bytes_field(found: Option<&Json>) -> CoreResult<u64> {
    match found {
        None => Ok(crate::spool::RING),
        Some(v) => {
            let n = within(
                v,
                crate::spool::RING_MAX,
                "spoolBytes must be an integer from 1048576 to 16777216",
            )?;
            if n < crate::spool::RING {
                return fail(2, "spoolBytes must be an integer from 1048576 to 16777216");
            }
            Ok(n)
        }
    }
}

fn optional_bool(found: Option<&Json>, key: &str) -> CoreResult<bool> {
    match found {
        None => Ok(false),
        Some(Json::Bool(b)) => Ok(*b),
        _ => fail(2, format!("{} must be a boolean", key)),
    }
}

fn target_id_field(fields: &[(String, Json)]) -> CoreResult<Json> {
    let v = need(fields, "targetId")?;
    match v {
        Json::Num(_) => Ok(v.clone()),
        Json::Str(s) => {
            if cp_length(s) <= 128 {
                Ok(v.clone())
            } else {
                fail(22, "targetId must be at most 128 characters")
            }
        }
        _ => fail(2, "targetId must be a string or number"),
    }
}

fn write_text_field(fields: &[(String, Json)]) -> CoreResult<String> {
    let raw = text_field(fields, "text")?;
    if cp_length(raw) > crate::spool::WRITE_MAX {
        return fail(2, "text must be at most 1048576 characters");
    }
    Ok(raw.to_string())
}

fn credential_field(found: Option<&Json>) -> CoreResult<String> {
    match found {
        None => Ok(String::new()),
        Some(Json::Str(s)) if !s.is_empty() => Ok(s.clone()),
        _ => fail(2, "credential must be a non-empty string"),
    }
}

const ARGV_ERROR: &str = "argv must be an array of 1 to 57 strings";

fn argv_field(fields: &[(String, Json)]) -> CoreResult<Vec<String>> {
    let value = need(fields, "argv")?;
    let Json::Arr(items) = value else {
        return fail(2, ARGV_ERROR);
    };
    let mut list = Vec::with_capacity(items.len());
    for item in items {
        list.push(as_str(item, "argv entries")?.to_string());
    }
    if list.is_empty() || list.len() > ARGV_MAX {
        return fail(2, ARGV_ERROR);
    }
    if list[0].is_empty() {
        return fail(2, "argv[0] must name a command");
    }
    Ok(list)
}

fn allowed(fields: &[(String, Json)], keys: &[&str]) -> CoreResult<()> {
    for (key, _) in fields {
        if key != "id" && key != "op" && !keys.contains(&key.as_str()) {
            return fail(2, format!("unknown request field: {}", key));
        }
    }
    Ok(())
}

const PROVIDERS: &[&str] = &["typesafe", "openrouter", "vercel", "subq"];
const WIDE: &[&str] = &["decide", "validateDecision", "resolveDecision", "write"];

fn op_of(name: &str, f: &[(String, Json)]) -> CoreResult<Op> {
    match name {
        "exec" => {
            allowed(f, &["argv", "stdin", "timeoutMs", "cwd"])?;
            Ok(Op::Exec {
                argv: argv_field(f)?,
                input: optional_text(find(f, "stdin"), "stdin")?,
                timeout: timeout_field(f, MAX_TIMEOUT)?,
                cwd: cwd_field(f)?,
            })
        }
        "start" => {
            allowed(f, &["argv", "timeoutMs", "label", "cwd", "input"])?;
            let argv = argv_field(f)?;
            let timeout = timeout_field(f, time_core::JOB_MAX)?;
            let label = label_field(find(f, "label"))?;
            let cwd = cwd_field(f)?;
            let input = choice(
                find(f, "input"),
                "null",
                &["pipe", "null"],
                "input must be \"pipe\" or \"null\"",
            )?;
            Ok(Op::Start {
                argv,
                timeout,
                label,
                cwd,
                pipe: input == "pipe",
            })
        }
        "spawn" => {
            allowed(f, &["argv", "stdin", "timeoutMs", "label", "cwd", "spoolBytes"])?;
            let argv = argv_field(f)?;
            let input = choice(
                find(f, "stdin"),
                "pipe",
                &["pipe", "null"],
                "stdin must be \"pipe\" or \"null\"",
            )?;
            let timeout = timeout_field(f, time_core::JOB_MAX)?;
            let label = label_field(find(f, "label"))?;
            let cwd = cwd_field(f)?;
            let spool_bytes = spool_bytes_field(find(f, "spoolBytes"))?;
            Ok(Op::Spawn {
                argv,
                pipe: input == "pipe",
                timeout,
                label,
                cwd,
                spool_bytes,
            })
        }
        "write" => {
            allowed(f, &["job", "text"])?;
            Ok(Op::Write {
                job: job_field(f)?,
                text: write_text_field(f)?,
            })
        }
        "closeInput" => {
            allowed(f, &["job"])?;
            Ok(Op::CloseInput {
                job: job_field(f)?,
            })
        }
        "read" => {
            allowed(f, &["job", "stream", "offset", "max", "waitMs", "encoding"])?;
            let job = job_field(f)?;
            let stream = choice(
                find(f, "stream"),
                "",
                &["stdout", "stderr"],
                "stream must be \"stdout\" or \"stderr\"",
            )?;
            if stream.is_empty() {
                return fail(2, "missing field: stream");
            }
            let offset = offset_field(find(f, "offset"))?;
            let max = max_field(find(f, "max"))?;
            let wait = wait_ms_field(f)?;
            let encoding = choice(
                find(f, "encoding"),
                "text",
                &["text", "base64"],
                "encoding must be \"text\" or \"base64\"",
            )?;
            Ok(Op::Read {
                job,
                stream: stream.to_string(),
                offset,
                max,
                wait,
                base64: encoding == "base64",
            })
        }
        "capabilities" => {
            allowed(f, &[])?;
            Ok(Op::Capabilities)
        }
        "status" => {
            allowed(f, &["job"])?;
            Ok(Op::Status {
                job: job_field(f)?,
            })
        }
        "events" => {
            allowed(f, &["job", "after", "waitMs"])?;
            Ok(Op::Events {
                job: job_field(f)?,
                after: cursor_field(f)?,
                wait: wait_ms_field(f)?,
            })
        }
        "wait" => {
            allowed(f, &["job", "timeoutMs"])?;
            Ok(Op::Wait {
                job: job_field(f)?,
                timeout: timeout_field(f, MAX_TIMEOUT)?,
            })
        }
        "stop" => {
            allowed(f, &["job"])?;
            Ok(Op::Stop {
                job: job_field(f)?,
            })
        }
        "watch" => {
            allowed(f, &["job", "literal", "timeoutMs"])?;
            Ok(Op::Watch {
                job: job_field(f)?,
                literal: text_field(f, "literal")?.to_string(),
                timeout: timeout_field(f, 300_000)?,
            })
        }
        "list" => {
            allowed(f, &["scope"])?;
            let scope = choice(
                find(f, "scope"),
                "store",
                &["store", "session"],
                "scope must be \"store\" or \"session\"",
            )?;
            Ok(Op::List {
                sessions: scope == "session",
            })
        }
        "validate" => {
            allowed(f, &["request"])?;
            Ok(Op::Validate {
                request: need(f, "request")?.clone(),
            })
        }
        "jev" => {
            allowed(f, &["request", "timeoutMs", "provider", "credential"])?;
            let request = need(f, "request")?.clone();
            let timeout = timeout_field(f, MAX_TIMEOUT)?;
            let provider = choice(
                find(f, "provider"),
                "",
                PROVIDERS,
                "provider must be typesafe, openrouter, vercel or subq",
            )?
            .to_string();
            let credential = credential_field(find(f, "credential"))?;
            Ok(Op::Jev {
                request,
                timeout,
                provider,
                credential,
            })
        }
        "decide" => {
            allowed(f, &["request", "timeoutMs", "credential", "speculative"])?;
            Ok(Op::Decide {
                request: need(f, "request")?.clone(),
                timeout: timeout_field(f, MAX_TIMEOUT)?,
                credential: credential_field(find(f, "credential"))?,
                speculative: optional_bool(find(f, "speculative"), "speculative")?,
            })
        }
        "cancel" => {
            allowed(f, &["targetId"])?;
            Ok(Op::Cancel {
                target_id: target_id_field(f)?,
            })
        }
        "validateDecision" => {
            allowed(f, &["request"])?;
            Ok(Op::ValidateDecision {
                request: need(f, "request")?.clone(),
            })
        }
        "decisionProviders" => {
            allowed(f, &[])?;
            Ok(Op::DecisionProviders)
        }
        "resolveDecision" => {
            allowed(f, &["request"])?;
            Ok(Op::ResolveDecision {
                request: need(f, "request")?.clone(),
            })
        }
        _ => fail(2, UNKNOWN_OP),
    }
}

pub fn request(value: &Json) -> CoreResult<Op> {
    let Json::Obj(fields) = value else {
        return fail(2, "request must be a JSON object");
    };
    id_valid(find(fields, "id"))?;
    let name = text_field(fields, "op")?;
    if WIDE.contains(&name) {
        codec::validate_with_limit(value, LINE_MAX)?;
    } else {
        codec::encode(value)?;
    }
    op_of(name, fields)
}

pub fn read_line(bytes: &[u8]) -> CoreResult<Json> {
    codec::read_bytes_with_limit(bytes, LINE_MAX)
        .map_err(|e| ErrInfo::new(e.code, format!("request line is not strict JSON: {}", e.message)))
}

// ---- CLI child plans --------------------------------------------------------

#[derive(Debug, Clone, Copy)]
pub struct Defaults {
    pub work: u64,
    pub wait: u64,
    pub watch: u64,
}

#[derive(Debug, Clone)]
pub struct Call {
    pub argv: Vec<String>,
    pub input: String,
    pub timeout: u64,
    pub many: bool,
}

pub fn expired<T>() -> CoreResult<T> {
    fail(EXPIRED_CODE, EXPIRED_MSG)
}

pub const fn left(remaining: u64) -> u64 {
    if remaining > GRACE {
        remaining - GRACE
    } else {
        0
    }
}

pub fn inner(requested: Option<u64>, fallback: u64, remaining: u64) -> u64 {
    requested.unwrap_or(fallback).min(left(remaining))
}

pub fn timed(argv: Vec<String>, input: String, ms: u64, many: bool) -> CoreResult<Call> {
    if ms == 0 {
        expired()
    } else {
        Ok(Call {
            argv,
            input,
            timeout: ms + GRACE,
            many,
        })
    }
}

pub fn control(argv: Vec<String>, remaining: u64, many: bool) -> CoreResult<Call> {
    if remaining > GRACE {
        Ok(Call {
            argv,
            input: String::new(),
            timeout: remaining.min(CONTROL_MAX),
            many,
        })
    } else {
        expired()
    }
}

pub fn cli_argv(self_argv: &[String], args: &[String]) -> Vec<String> {
    let mut out = Vec::with_capacity(self_argv.len() + 1 + args.len());
    out.extend(self_argv.iter().cloned());
    out.push("--RTS".to_string());
    out.extend(args.iter().cloned());
    out
}

pub fn plan(self_argv: &[String], op: &Op, defaults: Defaults, remaining: u64) -> CoreResult<Call> {
    match op {
        Op::Exec {
            argv,
            input,
            timeout,
            cwd,
        } => {
            let ms = inner(*timeout, MAX_TIMEOUT, remaining);
            let mut args = vec![
                "exec".to_string(),
                "--timeout-ms".to_string(),
                ms.to_string(),
                "--stdin".to_string(),
            ];
            if !cwd.is_empty() {
                args.push("--cwd".to_string());
                args.push(cwd.clone());
            }
            args.push("--".to_string());
            args.extend(argv.iter().cloned());
            timed(cli_argv(self_argv, &args), input.clone(), ms, false)
        }
        Op::Start {
            argv,
            timeout,
            label,
            cwd,
            pipe,
        } => {
            let lifetime = timeout.unwrap_or(defaults.work);
            let mut args = vec![
                "start".to_string(),
                "--timeout-ms".to_string(),
                lifetime.to_string(),
            ];
            if !label.is_empty() {
                args.push("--label".to_string());
                args.push(label.clone());
            }
            if !cwd.is_empty() {
                args.push("--cwd".to_string());
                args.push(cwd.clone());
            }
            if *pipe {
                args.push("--input".to_string());
                args.push("pipe".to_string());
            }
            args.push("--".to_string());
            args.extend(argv.iter().cloned());
            control(cli_argv(self_argv, &args), remaining, false)
        }
        Op::Status { job } => {
            let args = vec!["status".to_string(), job.clone()];
            control(cli_argv(self_argv, &args), remaining, false)
        }
        Op::Events { job, after, wait } => match wait {
            None => {
                let args = vec!["events".to_string(), job.clone(), after.to_string()];
                control(cli_argv(self_argv, &args), remaining, true)
            }
            Some(w) => {
                let ms = (*w).min(left(remaining));
                let args = vec![
                    "events".to_string(),
                    "--timeout-ms".to_string(),
                    ms.to_string(),
                    job.clone(),
                    after.to_string(),
                ];
                timed(cli_argv(self_argv, &args), String::new(), ms, true)
            }
        },
        Op::Wait { job, timeout } => {
            let ms = inner(*timeout, defaults.wait, remaining);
            let args = vec![
                "wait".to_string(),
                "--timeout-ms".to_string(),
                ms.to_string(),
                job.clone(),
            ];
            timed(cli_argv(self_argv, &args), String::new(), ms, false)
        }
        Op::Stop { job } => {
            let args = vec!["stop".to_string(), job.clone()];
            control(cli_argv(self_argv, &args), remaining, false)
        }
        Op::Watch {
            job,
            literal,
            timeout,
        } => {
            let ms = inner(*timeout, defaults.watch, remaining);
            let args = vec![
                "watch".to_string(),
                "--timeout-ms".to_string(),
                ms.to_string(),
                job.clone(),
                literal.clone(),
            ];
            timed(cli_argv(self_argv, &args), String::new(), ms, true)
        }
        Op::List { .. } => {
            let args = vec!["list".to_string()];
            control(cli_argv(self_argv, &args), remaining, false)
        }
        _ => fail(2, "this request runs in process"),
    }
}

// ---- CLI child output & response formatting ---------------------------------

pub fn message(stderr: &[u8]) -> String {
    let decoded = streams::text(stderr);
    let t = trim(&decoded);
    if t.is_empty() {
        "jev-fabric command failed".to_string()
    } else {
        cp_take(t, 1024).to_string()
    }
}

pub fn output(code: i32, stdout: &[u8], stderr: &[u8], many: bool) -> CoreResult<String> {
    let (mut lines, rest) = frame(Framer::new(), stdout);
    lines.extend(last(&rest));
    let mut items = Vec::new();
    for l in lines {
        if l.is_empty() {
            continue;
        }
        items.push(codec::read_bytes(&l)?);
    }
    if many {
        return codec::encode(&Json::Arr(items));
    }
    if let Some(first) = items.first() {
        return codec::encode(first);
    }
    fail(if code == 0 { 1 } else { code }, message(stderr))
}

pub fn outcome(
    raw: CoreResult<(i32, u32, Vec<u8>, Vec<u8>)>,
    many: bool,
) -> CoreResult<String> {
    let (code, flags, stdout, stderr) = match raw {
        Ok(v) => v,
        Err(e) => {
            return fail(
                e.code,
                format!("jev-fabric could not run the request: {}", e.message),
            )
        }
    };
    if flags == 0 {
        return output(code, &stdout, &stderr, many);
    }
    if (flags & 1) != 0 {
        return expired();
    }
    fail(1, "jev-fabric command output exceeded 1 MiB")
}

pub fn relayed(code: i32, lines: &[String], error: Option<&str>, many: bool) -> CoreResult<String> {
    let mut stdout = Vec::new();
    for l in lines {
        stdout.extend_from_slice(l.as_bytes());
        stdout.push(b'\n');
    }
    let mut stderr = Vec::new();
    if let Some(e) = error {
        stderr.extend_from_slice(e.as_bytes());
        stderr.push(b'\n');
    }
    if stdout.len() > CAPTURE_MAX || stderr.len() > CAPTURE_MAX {
        return fail(1, "jev-fabric command output exceeded 1 MiB");
    }
    output(code, &stdout, &stderr, many)
}

pub fn validated(req: &Json) -> CoreResult<String> {
    wire::validate_request(req)?;
    codec::encode(req)
}

pub fn validated_decision(req: &Json) -> CoreResult<String> {
    let checked = crate::decision::wire::validate_request(req)?;
    codec::encode_with_limit(&checked, LINE_MAX)
}

pub fn encoded_id(value: &Json) -> String {
    codec::encode(value).unwrap_or_else(|_| "null".to_string())
}

pub fn respond(id: &Json, result: &CoreResult<String>) -> String {
    match result {
        Ok(val) => format!("{{\"id\":{},\"ok\":true,\"result\":{}}}", encoded_id(id), val),
        Err(e) => format!(
            "{{\"id\":{},\"ok\":false,\"error\":{{\"code\":{},\"message\":{}}}}}",
            encoded_id(id),
            e.code,
            quote(&e.message)
        ),
    }
}

// ---- Session child helpers --------------------------------------------------

pub fn session_dir(job: &str) -> Option<&str> {
    job.strip_prefix("s-")
}

pub fn child_lifetime(requested: Option<u64>, left_ms: u64) -> u64 {
    requested.unwrap_or(left_ms).min(left_ms)
}

pub fn worker_timeout(lifetime: u64) -> u64 {
    lifetime.saturating_add(WORKER_GRACE).min(time_core::JOB_MAX)
}

pub fn job_of(op: &Op) -> Option<&str> {
    match op {
        Op::Status { job }
        | Op::Events { job, .. }
        | Op::Wait { job, .. }
        | Op::Stop { job }
        | Op::Watch { job, .. }
        | Op::Write { job, .. }
        | Op::CloseInput { job }
        | Op::Read { job, .. } => Some(job.as_str()),
        _ => None,
    }
}

pub fn session_target(op: &Op) -> Option<&str> {
    let j = job_of(op)?;
    if j.starts_with("s-") {
        Some(j)
    } else {
        None
    }
}

pub fn retarget(op: Op, dir: String) -> Op {
    match op {
        Op::Status { .. } => Op::Status { job: dir },
        Op::Events { after, wait, .. } => Op::Events {
            job: dir,
            after,
            wait,
        },
        Op::Wait { timeout, .. } => Op::Wait { job: dir, timeout },
        Op::Watch {
            literal, timeout, ..
        } => Op::Watch {
            job: dir,
            literal,
            timeout,
        },
        other => other,
    }
}

// ---- Hub bookkeeping (`src/serve/hub.ts`) -----------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Group {
    None,
    Listed,
    Reaped,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Child {
    pub live: bool,
    pub finished: bool,
    pub pending: usize,
    pub ready: bool,
    pub group: Group,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Ending {
    pub code: i32,
    pub message: String,
}

#[derive(Debug, Default, Clone)]
pub struct Hub {
    pub children: Vec<(String, Child)>,
    pub open: usize,
    pub accepted: usize,
    pub answered: usize,
    pub ending: Option<Ending>,
    pub concluded: bool,
}

impl Hub {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn get(&self, dir: &str) -> Option<&Child> {
        self.children.iter().find(|(d, _)| d == dir).map(|(_, c)| c)
    }

    pub fn get_mut(&mut self, dir: &str) -> Option<&mut Child> {
        self.children
            .iter_mut()
            .find(|(d, _)| d == dir)
            .map(|(_, c)| c)
    }

    pub fn serving(&self) -> bool {
        self.ending.is_none()
    }

    pub fn accept(&mut self) -> Result<(), &'static str> {
        if !self.serving() {
            return Err("serve: a request accepted after the session began to end");
        }
        self.open += 1;
        self.accepted += 1;
        Ok(())
    }

    pub fn answer(&mut self) -> Result<(), &'static str> {
        if self.open == 0 {
            return Err("serve: an answer without an open request");
        }
        self.open -= 1;
        self.answered += 1;
        Ok(())
    }

    pub fn running(&self) -> usize {
        self.children
            .iter()
            .filter(|(_, c)| c.live && !c.finished)
            .count()
    }

    pub fn room(&self) -> bool {
        self.running() < CHILDREN_MAX
    }

    pub fn starting(&mut self, dir: &str) -> Result<(), &'static str> {
        if !self.room() {
            return Err("serve: a session child started past the bound");
        }
        if !self.serving() {
            return Err("serve: a session child started after the session began to end");
        }
        let child = Child {
            live: true,
            finished: false,
            pending: 0,
            ready: false,
            group: Group::None,
        };
        if let Some(existing) = self.get_mut(dir) {
            *existing = child;
        } else {
            self.children.push((dir.to_string(), child));
        }
        Ok(())
    }

    pub fn ready(&mut self, dir: &str) {
        if let Some(c) = self.get_mut(dir) {
            c.ready = true;
        }
    }

    pub fn finished(&mut self, dir: &str) {
        if let Some(c) = self.get_mut(dir) {
            c.finished = true;
        }
    }

    pub fn spawned(&mut self, dir: &str) -> Result<(), &'static str> {
        let Some(c) = self.get_mut(dir) else {
            return Err("serve: a session child started twice, or after its supervision ended");
        };
        if !c.live || c.group != Group::None {
            return Err("serve: a session child started twice, or after its supervision ended");
        }
        c.group = Group::Listed;
        Ok(())
    }

    pub fn reaped(&mut self, dir: &str) -> Result<(), &'static str> {
        let Some(c) = self.get_mut(dir) else {
            return Err("serve: a session child reaped twice, or never started");
        };
        if c.group != Group::Listed {
            return Err("serve: a session child reaped twice, or never started");
        }
        c.group = Group::Reaped;
        Ok(())
    }

    pub fn listed(&self) -> Vec<String> {
        self.children
            .iter()
            .filter(|(_, c)| c.group == Group::Listed)
            .map(|(d, _)| d.clone())
            .collect()
    }

    pub fn exited(&mut self, dir: &str) -> Result<(), &'static str> {
        if let Some(c) = self.get_mut(dir) {
            if c.group == Group::Listed {
                return Err("serve: a session child left supervision with its group unreaped");
            }
            c.live = false;
            c.finished = true;
        }
        Ok(())
    }

    pub fn addressed(&self, dir: &str) -> Option<&Child> {
        self.get(dir).filter(|c| c.ready)
    }

    pub fn queue(&mut self, dir: &str) -> bool {
        let Some(c) = self.get_mut(dir) else {
            return false;
        };
        if c.pending >= PENDING_MAX {
            return false;
        }
        c.pending += 1;
        true
    }

    pub fn fed(&mut self, dir: &str) {
        if let Some(c) = self.get_mut(dir) {
            if c.pending > 0 {
                c.pending -= 1;
            }
        }
    }

    pub fn end(&mut self, code: i32, message: impl Into<String>) -> bool {
        if self.ending.is_some() {
            return false;
        }
        self.ending = Some(Ending {
            code,
            message: message.into(),
        });
        true
    }

    pub fn dirs(&self) -> Vec<String> {
        self.children.iter().map(|(d, _)| d.clone()).collect()
    }

    pub fn started(&self) -> Vec<String> {
        self.children
            .iter()
            .filter(|(_, c)| c.ready)
            .map(|(d, _)| d.clone())
            .collect()
    }

    pub fn settled(&self) -> bool {
        self.children.iter().all(|(_, c)| !c.live && c.pending == 0)
    }

    pub fn drained(&self) -> bool {
        self.ending.is_some() && self.open == 0 && self.settled()
    }

    pub fn conclude(&mut self) -> bool {
        if !self.drained() {
            return false;
        }
        self.concluded = true;
        true
    }
}

// ---- Per-child stdin feeder (`src/serve/hub.ts`) ----------------------------

pub enum FeederItem<I> {
    Write { id: I, text: String },
    Close { id: I },
}

pub enum FeederEffect<I> {
    Write {
        id: I,
        text: String,
    },
    Respond {
        id: I,
        error: Option<ErrInfo>,
        closed: bool,
        bytes: usize,
    },
    Close,
}

pub struct Feeder<I> {
    pub input_open: bool,
    pub busy: bool,
    pub queue: Vec<FeederItem<I>>,
    pub ending: bool,
    pub released: bool,
}

impl<I> Feeder<I> {
    pub fn new(pipe: bool) -> Self {
        Self {
            input_open: pipe,
            busy: false,
            queue: Vec::new(),
            ending: false,
            released: false,
        }
    }

    fn apply(&mut self, item: FeederItem<I>, out: &mut Vec<FeederEffect<I>>) {
        match item {
            FeederItem::Write { id, text } => {
                if !self.input_open {
                    out.push(FeederEffect::Respond {
                        id,
                        error: Some(ErrInfo::new(1, CLOSED_MSG)),
                        closed: false,
                        bytes: 0,
                    });
                    return;
                }
                self.busy = true;
                out.push(FeederEffect::Write { id, text });
            }
            FeederItem::Close { id } => {
                if self.input_open {
                    out.push(FeederEffect::Close);
                }
                self.input_open = false;
                out.push(FeederEffect::Respond {
                    id,
                    error: None,
                    closed: true,
                    bytes: 0,
                });
            }
        }
    }

    fn drain(&mut self, out: &mut Vec<FeederEffect<I>>) {
        while !self.busy && !self.queue.is_empty() {
            let item = self.queue.remove(0);
            self.apply(item, out);
        }
        if self.ending && !self.busy && self.queue.is_empty() && !self.released {
            if self.input_open {
                out.push(FeederEffect::Close);
            }
            self.input_open = false;
            self.released = true;
        }
    }

    pub fn arrive(&mut self, item: FeederItem<I>) -> Vec<FeederEffect<I>> {
        let mut out = Vec::new();
        self.queue.push(item);
        self.drain(&mut out);
        out
    }

    pub fn wrote(&mut self, id: I, ok: bool, bytes: usize) -> Vec<FeederEffect<I>> {
        self.busy = false;
        let mut out = vec![FeederEffect::Respond {
            id,
            error: if ok {
                None
            } else {
                Some(ErrInfo::new(1, GONE_MSG))
            },
            closed: false,
            bytes,
        }];
        self.drain(&mut out);
        out
    }

    pub fn end(&mut self) -> Vec<FeederEffect<I>> {
        let mut out = Vec::new();
        self.ending = true;
        self.drain(&mut out);
        out
    }
}
