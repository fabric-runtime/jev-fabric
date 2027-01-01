use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec;
use alloc::vec::Vec;

use crate::jobs::label_checked;
use crate::print::quote;
use crate::result::{fail, CoreResult};
use crate::text::{cp_length, is_ascii_digits};
use crate::time;

pub const RELEASE: &str = env!("CARGO_PKG_VERSION");
pub const VERSION: &str = concat!(env!("CARGO_PKG_VERSION"), "-native");
pub const PROTOCOL: u32 = 2;
pub const STORE: u32 = 1;

pub const FEATURES: &[&str] = &[
    "follow",
    "list",
    "label",
    "start-24h",
    "serve-24h",
    "serve-concurrent",
    "sessions",
    "cwd",
    "durable-input",
    "read",
    "jev-request-credential",
    "decisions",
    "decision-targets",
    "gemini-decisions",
    "decision-media",
    "decision-concurrency",
    "decision-cancel",
    "wide-io",
];

pub fn platform_of(os: &str, arch: &str) -> String {
    let o = match os {
        "macos" | "darwin" => "darwin",
        "linux" => "linux",
        "windows" | "win32" => "win32",
        _ => "unknown",
    };
    let c = match arch {
        "aarch64" | "arm64" => "arm64",
        "x86_64" | "x64" => "x64",
        _ => "unknown",
    };
    format!("{}-{}", o, c)
}

pub fn version_line(runtime: &str, platform: &str) -> String {
    format!("{} ({}; {})", VERSION, runtime, platform)
}

pub fn features_json() -> String {
    let quoted: Vec<String> = FEATURES.iter().map(|f| quote(f)).collect();
    format!("[{}]", quoted.join(","))
}

pub fn capability_fields(version: &str, platform: &str) -> String {
    format!(
        "\"version\":{},\"protocol\":{},\"store\":{},\"platform\":{},\"features\":{}",
        quote(version),
        PROTOCOL,
        STORE,
        quote(platform),
        features_json()
    )
}

pub fn capabilities(version: &str, platform: &str) -> String {
    format!("{{{}}}", capability_fields(version, platform))
}

pub const USAGE: &str = "\
jev-fabric native (Rust)
usage: jev-fabric -- <command>
  exec [--timeout-ms N] [--stdin] [--cwd DIR] [--] <command> [args...]
  validate <request.json>
  jev [--timeout-ms N] <request.json> [max-tokens]
  decide [--timeout-ms N] [target flags] <request.json> [max-tokens]
  validate-decision <request.json>
  resolve-decision [target flags] <request.json> (offline preflight)
  target flags: --provider --model --profile --api --endpoint (each takes a value)
  decision-providers (registered endpoints and capabilities, without credentials)
  start [--timeout-ms N] [--label TEXT] [--cwd DIR] [--] <command> [args...]
  status <id> | list | events [--timeout-ms N] <id> [after-sequence]
  follow [--timeout-ms N] <id> [after-sequence] (live JSONL events)
  watch [--timeout-ms N] <id> <literal>
  wait [--timeout-ms N] <id> | stop <id>
  serve [--timeout-ms N] [--decision-concurrency N] [max-evaluations [max-tokens]] (JSONL session on stdin/stdout)
  capabilities (version, protocol, store format, platform and features, as JSON)
  update (reinstall the latest release via curl | sh)
Defaults: work 1h, Jev 30s, wait 30s, follow 30s, watch 5s; start and serve allow up to 24h.
Timers are ceilings, not delays.
Configure JEV_FABRIC_TIMEOUT_MS, JEV_FABRIC_JEV_TIMEOUT_MS, JEV_FABRIC_WAIT_MS, JEV_FABRIC_WATCH_MS.
Legacy positional milliseconds remain supported. Prefix options stop at the command/file; -- escapes numeric command names.
Native trusted code, not a sandbox. Shell interpretation is explicit.
Jev uses provider environment credentials or JEV_CREDENTIAL_COMMAND, HTTPS via rustls (JEV_FABRIC_HTTP=exec: one curl per request), and no automatic retries.";

pub const UPDATE_COMMAND: &str =
    "curl -fsSL https://raw.githubusercontent.com/fabric-runtime/jev-fabric/main/install.sh | sh";
pub const UPDATE_TIMEOUT: u64 = 600_000;

pub const CWD_MAX: usize = 4096;
pub const DECISION_CONCURRENCY_DEFAULT: u32 = 1;
pub const DECISION_CONCURRENCY_MAX: u32 = 32;
pub const DECISION_CONCURRENCY_ERROR: &str =
    "--decision-concurrency must be an integer from 1 to 32";

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct Launch {
    pub label: String,
    pub cwd: String,
    pub pipe: bool,
    pub decision_concurrency: Option<u32>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Plan {
    Timed {
        command: String,
        args: Vec<String>,
        timeout: Option<u64>,
        input: bool,
        launch: Launch,
    },
    Pass {
        args: Vec<String>,
    },
}

pub fn max_timeout(command: &str) -> u64 {
    match command {
        "watch" | "events" => 300_000,
        "start" | "serve" => time::JOB_MAX,
        _ => 3_600_000,
    }
}

pub fn is_absolute_cwd(path: &str) -> bool {
    if path.starts_with('/') {
        return true;
    }
    if cfg!(windows) {
        let b = path.as_bytes();
        // Drive-letter absolute (C:\... or C:/...) or UNC/extended path (\\...)
        if b.len() >= 3 && b[0].is_ascii_alphabetic() && b[1] == b':' && (b[2] == b'\\' || b[2] == b'/') {
            return true;
        }
        if b.len() >= 2 && b[0] == b'\\' && b[1] == b'\\' {
            return true;
        }
    }
    false
}

pub fn cwd_checked(path: &str) -> CoreResult<String> {
    if is_absolute_cwd(path) && cp_length(path) <= CWD_MAX {
        Ok(path.to_string())
    } else {
        fail(2, "cwd must be an absolute path")
    }
}

fn unique(previous: Option<u64>, value: u64) -> CoreResult<u64> {
    match previous {
        None => Ok(value),
        Some(_) => fail(2, "specify the timeout only once"),
    }
}

fn input_allowed(allowed: bool, duplicate: bool) -> CoreResult<()> {
    if !allowed || duplicate {
        fail(2, "--stdin is supported once, for exec only")
    } else {
        Ok(())
    }
}

fn label_once(allowed: bool, previous: &Option<String>, value: &str) -> CoreResult<String> {
    if !allowed {
        return fail(2, "--label is supported for start only");
    }
    if previous.is_some() {
        return fail(2, "specify the label only once");
    }
    label_checked(value)
}

fn cwd_once(allowed: bool, previous: &Option<String>, value: &str) -> CoreResult<String> {
    if !allowed {
        return fail(2, "--cwd is supported for exec and start only");
    }
    if previous.is_some() {
        return fail(2, "specify the cwd only once");
    }
    cwd_checked(value)
}

fn pipe_once(allowed: bool, previous: bool, value: &str) -> CoreResult<bool> {
    if !allowed {
        return fail(2, "--input is supported for start only");
    }
    if previous {
        return fail(2, "specify the input only once");
    }
    if value == "pipe" {
        Ok(true)
    } else {
        fail(2, "--input takes pipe")
    }
}

pub fn decision_concurrency_checked(raw: &str) -> CoreResult<u32> {
    if !is_ascii_digits(raw) {
        return fail(2, DECISION_CONCURRENCY_ERROR);
    }
    match time::read_u32(raw) {
        Some(n) if (1..=DECISION_CONCURRENCY_MAX).contains(&n) => Ok(n),
        _ => fail(2, DECISION_CONCURRENCY_ERROR),
    }
}

fn decision_concurrency_once(
    allowed: bool,
    previous: Option<u32>,
    value: &str,
) -> CoreResult<u32> {
    if !allowed {
        return fail(2, "--decision-concurrency is supported for serve only");
    }
    if previous.is_some() {
        return fail(2, "specify --decision-concurrency only once");
    }
    decision_concurrency_checked(value)
}

struct Options {
    args: Vec<String>,
    timeout: Option<u64>,
    input: bool,
    literal: bool,
    label: Option<String>,
    cwd: Option<String>,
    pipe: bool,
    decision_concurrency: Option<u32>,
}

fn parse_options(
    args: &[String],
    allow_input: bool,
    allow_label: bool,
    allow_cwd: bool,
    allow_concurrency: bool,
    limit: u64,
) -> CoreResult<Options> {
    let mut timeout: Option<u64> = None;
    let mut label: Option<String> = None;
    let mut cwd: Option<String> = None;
    let mut pipe = false;
    let mut input = false;
    let mut decision_concurrency: Option<u32> = None;
    let mut i = 0usize;
    loop {
        let Some(first) = args.get(i) else {
            return Ok(Options {
                args: args[i..].to_vec(),
                timeout,
                input,
                literal: false,
                label,
                cwd,
                pipe,
                decision_concurrency,
            });
        };
        let value = args.get(i + 1);
        match first.as_str() {
            "--timeout-ms" => {
                let Some(v) = value else {
                    return fail(2, "--timeout-ms requires milliseconds");
                };
                timeout = Some(unique(timeout, time::parse(v, limit)?)?);
                i += 2;
            }
            "--decision-concurrency" => {
                let Some(v) = value else {
                    return fail(
                        2,
                        if allow_concurrency {
                            DECISION_CONCURRENCY_ERROR
                        } else {
                            "--decision-concurrency is supported for serve only"
                        },
                    );
                };
                decision_concurrency = Some(decision_concurrency_once(
                    allow_concurrency,
                    decision_concurrency,
                    v,
                )?);
                i += 2;
            }
            "--label" => {
                let Some(v) = value else {
                    return fail(2, "--label requires text");
                };
                label = Some(label_once(allow_label, &label, v)?);
                i += 2;
            }
            "--cwd" => {
                let Some(v) = value else {
                    return fail(2, "--cwd requires a directory");
                };
                cwd = Some(cwd_once(allow_cwd, &cwd, v)?);
                i += 2;
            }
            "--input" => {
                let Some(v) = value else {
                    return fail(2, "--input takes pipe");
                };
                pipe = pipe_once(allow_label, pipe, v)?;
                i += 2;
            }
            "--stdin" => {
                input_allowed(allow_input, input)?;
                input = true;
                i += 1;
            }
            "--" => {
                i += 1;
                return Ok(Options {
                    args: args[i..].to_vec(),
                    timeout,
                    input,
                    literal: true,
                    label,
                    cwd,
                    pipe,
                    decision_concurrency,
                });
            }
            s if s.starts_with('-') => {
                return fail(2, "unknown option; use -- before a literal command");
            }
            _ => {
                return Ok(Options {
                    args: args[i..].to_vec(),
                    timeout,
                    input,
                    literal: false,
                    label,
                    cwd,
                    pipe,
                    decision_concurrency,
                });
            }
        }
    }
}

fn legacy(
    command: &str,
    args: &[String],
    timeout: Option<u64>,
    input: bool,
    launch: Launch,
    raw: &str,
) -> CoreResult<Plan> {
    let ms = unique(timeout, time::parse(raw, max_timeout(command))?)?;
    if command != "exec" {
        return Ok(Plan::Timed {
            command: command.to_string(),
            args: args.to_vec(),
            timeout: Some(ms),
            input,
            launch,
        });
    }
    if args.first().map(String::as_str) == Some("--stdin") {
        input_allowed(true, input)?;
        return Ok(Plan::Timed {
            command: "exec".to_string(),
            args: args[1..].to_vec(),
            timeout: Some(ms),
            input: true,
            launch: Launch::default(),
        });
    }
    Ok(Plan::Timed {
        command: "exec".to_string(),
        args: args.to_vec(),
        timeout: Some(ms),
        input,
        launch: Launch::default(),
    })
}

fn parse_launch(
    command: &str,
    args: &[String],
    timeout: Option<u64>,
    input: bool,
    literal: bool,
    launch: Launch,
) -> CoreResult<Plan> {
    let Some(first) = args.first() else {
        return fail(2, "command or file is required");
    };
    if !literal && is_ascii_digits(first) {
        return legacy(command, &args[1..], timeout, input, launch, first);
    }
    Ok(Plan::Timed {
        command: command.to_string(),
        args: args.to_vec(),
        timeout,
        input,
        launch,
    })
}

fn wait_args(args: &[String], timeout: Option<u64>) -> CoreResult<Plan> {
    match args.len() {
        1 => Ok(Plan::Timed {
            command: "wait".to_string(),
            args: vec![args[0].clone()],
            timeout,
            input: false,
            launch: Launch::default(),
        }),
        2 => legacy("wait", &args[..1], timeout, false, Launch::default(), &args[1]),
        _ => fail(2, "usage: wait [--timeout-ms N] <id> [legacy-ms]"),
    }
}

fn watch_args(args: &[String], timeout: Option<u64>) -> CoreResult<Plan> {
    match args.len() {
        2 => Ok(Plan::Timed {
            command: "watch".to_string(),
            args: vec![args[0].clone(), args[1].clone()],
            timeout,
            input: false,
            launch: Launch::default(),
        }),
        3 => legacy(
            "watch",
            &[args[0].clone(), args[2].clone()],
            timeout,
            false,
            Launch::default(),
            &args[1],
        ),
        _ => fail(2, "usage: watch [--timeout-ms N] <id> <literal>"),
    }
}

fn follow_args(args: &[String], timeout: Option<u64>) -> CoreResult<Plan> {
    if args.len() == 1 || args.len() == 2 {
        Ok(Plan::Timed {
            command: "follow".to_string(),
            args: args.to_vec(),
            timeout,
            input: false,
            launch: Launch::default(),
        })
    } else {
        fail(2, "usage: follow [--timeout-ms N] <id> [after-sequence]")
    }
}

fn events_args(args: &[String], timeout: Option<u64>) -> CoreResult<Plan> {
    if args.len() == 1 || args.len() == 2 {
        if timeout.is_none() {
            let mut out = Vec::with_capacity(args.len() + 1);
            out.push("events".to_string());
            out.extend(args.iter().cloned());
            return Ok(Plan::Pass { args: out });
        }
        let cursor = args.get(1).cloned().unwrap_or_else(|| "0".to_string());
        Ok(Plan::Timed {
            command: "events".to_string(),
            args: vec![args[0].clone(), cursor],
            timeout,
            input: false,
            launch: Launch::default(),
        })
    } else {
        fail(2, "usage: events [--timeout-ms N] <id> [after-sequence]")
    }
}

pub const TIMED: &[&str] = &[
    "exec", "start", "jev", "decide", "wait", "watch", "follow", "events", "serve",
];

pub fn accepts_timeout(command: &str) -> bool {
    TIMED.contains(&command)
}

pub fn parse(raw_args: &[String]) -> CoreResult<Plan> {
    let args = if raw_args.first().map(String::as_str) == Some("--") {
        &raw_args[1..]
    } else {
        raw_args
    };
    let Some((command, rest)) = args.split_first() else {
        return Ok(Plan::Pass { args: Vec::new() });
    };
    if command == "run" {
        return fail(
            2,
            "run has been removed in the native Rust binary; use clients/typescript/jev-fabric.ts with `jev-fabric -- serve`",
        );
    }
    if command == "decide" || command == "resolve-decision" {
        let d = crate::decision::cli_core::parse(rest, command == "resolve-decision")?;
        return Ok(Plan::Timed {
            command: command.to_string(),
            args: vec![d.path, d.tokens, d.overrides],
            timeout: d.timeout,
            input: false,
            launch: Launch::default(),
        });
    }
    if !accepts_timeout(command) {
        return Ok(Plan::Pass {
            args: args.to_vec(),
        });
    }
    let is_exec = command == "exec";
    let is_start = command == "start";
    let is_serve = command == "serve";
    let o = parse_options(
        rest,
        is_exec,
        is_start,
        is_exec || is_start,
        is_serve,
        max_timeout(command),
    )?;
    match command.as_str() {
        "wait" => wait_args(&o.args, o.timeout),
        "watch" => watch_args(&o.args, o.timeout),
        "follow" => follow_args(&o.args, o.timeout),
        "events" => events_args(&o.args, o.timeout),
        "serve" => Ok(Plan::Timed {
            command: "serve".to_string(),
            args: o.args,
            timeout: o.timeout,
            input: false,
            launch: Launch {
                decision_concurrency: o.decision_concurrency,
                ..Launch::default()
            },
        }),
        _ => parse_launch(
            command,
            &o.args,
            o.timeout,
            o.input,
            o.literal,
            Launch {
                label: o.label.unwrap_or_default(),
                cwd: o.cwd.unwrap_or_default(),
                pipe: o.pipe,
                decision_concurrency: None,
            },
        ),
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DefaultLimit {
    Jev,
    Wait,
    Watch,
    Work,
}

pub fn launch_mode(l: &Launch) -> &'static str {
    if l.pipe { "pipe" } else { "batch" }
}

/// Canonical argument list handed to the dispatcher once the timer is chosen.
pub fn canonical(
    command: &str,
    args: &[String],
    ms: u64,
    input: bool,
    l: &Launch,
) -> Vec<String> {
    let t = format!("{}", ms);
    match command {
        "exec" => {
            let mut out = vec!["exec".to_string(), t];
            if input {
                out.push("--stdin".to_string());
            }
            out.extend(args.iter().cloned());
            out
        }
        "start" => {
            let mut out = vec![
                "__start".to_string(),
                t,
                l.label.clone(),
                l.cwd.clone(),
                launch_mode(l).to_string(),
            ];
            out.extend(args.iter().cloned());
            out
        }
        "wait" => {
            if let Some(first) = args.first() {
                vec!["wait".to_string(), first.clone(), t]
            } else {
                vec!["wait".to_string()]
            }
        }
        "watch" => {
            if let Some(first) = args.first() {
                let mut out = vec!["watch".to_string(), first.clone(), t];
                out.extend(args[1..].iter().cloned());
                out
            } else {
                vec!["watch".to_string()]
            }
        }
        "events" => {
            if args.len() >= 2 {
                vec!["events".to_string(), args[0].clone(), args[1].clone(), t]
            } else {
                vec!["events".to_string()]
            }
        }
        "serve" => {
            let mut out = vec!["serve".to_string(), t];
            if let Some(n) = l.decision_concurrency {
                out.push("--decision-concurrency".to_string());
                out.push(format!("{}", n));
            }
            out.extend(args.iter().cloned());
            out
        }
        _ => {
            let mut out = vec![command.to_string(), t];
            out.extend(args.iter().cloned());
            out
        }
    }
}

pub fn default_timeout(command: &str) -> DefaultLimit {
    match command {
        "jev" | "decide" => DefaultLimit::Jev,
        "wait" | "follow" => DefaultLimit::Wait,
        "watch" => DefaultLimit::Watch,
        _ => DefaultLimit::Work,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn s(items: &[&str]) -> Vec<String> {
        items.iter().map(|x| x.to_string()).collect()
    }

    #[test]
    fn decision_concurrency_validation() {
        assert_eq!(decision_concurrency_checked("1").unwrap(), 1);
        assert_eq!(decision_concurrency_checked("32").unwrap(), 32);
        for bad in ["0", "33", "-1", "+2", "1.5", " 2", "", "abc", "9999999999"] {
            assert_eq!(
                decision_concurrency_checked(bad).unwrap_err().code,
                2,
                "expected reject for {bad:?}"
            );
        }
    }

    #[test]
    fn serve_parses_decision_concurrency_in_any_option_order() {
        let p1 = parse(&s(&["serve", "--decision-concurrency", "8", "10", "500"])).unwrap();
        let Plan::Timed {
            command,
            args,
            timeout,
            launch,
            ..
        } = p1
        else {
            panic!("expected timed serve");
        };
        assert_eq!(command, "serve");
        assert_eq!(timeout, None);
        assert_eq!(launch.decision_concurrency, Some(8));
        assert_eq!(args, s(&["10", "500"]));
        assert_eq!(
            canonical("serve", &args, 60_000, false, &launch),
            s(&["serve", "60000", "--decision-concurrency", "8", "10", "500"])
        );

        let p2 = parse(&s(&[
            "serve",
            "--timeout-ms",
            "5000",
            "--decision-concurrency",
            "4",
        ]))
        .unwrap();
        let Plan::Timed { timeout, launch, .. } = p2 else {
            panic!("expected timed serve");
        };
        assert_eq!(timeout, Some(5000));
        assert_eq!(launch.decision_concurrency, Some(4));

        // Duplicate, missing value, out of range, and non-serve commands fail with code 2.
        for bad in [
            &["serve", "--decision-concurrency"][..],
            &["serve", "--decision-concurrency", "0"][..],
            &["serve", "--decision-concurrency", "33"][..],
            &["serve", "--decision-concurrency", "2", "--decision-concurrency", "4"][..],
            &["exec", "--decision-concurrency", "4", "/bin/echo"][..],
        ] {
            assert_eq!(parse(&s(bad)).unwrap_err().code, 2, "expected error for {bad:?}");
        }
    }
}
