use std::fs;
use std::io::{self, Write};

use jev_core::cli::{self, DefaultLimit, Launch, Plan};
use jev_core::codec;
use jev_core::jobs::{self, Probe};
use jev_core::report;
use jev_core::result::{died, CoreResult, ErrInfo};
#[cfg(unix)]
use jev_core::text::trim_end;
use jev_core::wire;

#[cfg(feature = "http")]
use crate::http::HttpClient;
use crate::proc;
use crate::store;
use crate::time;

fn die(e: &ErrInfo) -> i32 {
    let d = died(e);
    let _ = io::stderr().write_all(d.stderr.as_bytes());
    d.exit
}

fn print_out(s: &str) {
    let _ = io::stdout().write_all(s.as_bytes());
}

#[cfg(unix)]
fn print_err(s: &str) {
    let _ = io::stderr().write_all(s.as_bytes());
}

fn finish(code: i32) -> i32 {
    if code == 0 {
        0
    } else {
        die(&ErrInfo::new(code, "subprocess did not complete successfully"))
    }
}

fn platform() -> String {
    cli::platform_of(std::env::consts::OS, std::env::consts::ARCH)
}

fn runtime() -> &'static str {
    "Rust 1.100.1"
}

fn configured(command: &str) -> CoreResult<u64> {
    match cli::default_timeout(command) {
        DefaultLimit::Jev => time::jev(),
        DefaultLimit::Wait => time::wait(),
        DefaultLimit::Watch => time::watch(),
        DefaultLimit::Work => time::work(),
    }
}

fn execute(argv: &[String], ms: u64, inherit_stdin: bool, cwd: &str) -> i32 {
    if !cwd.is_empty() && store::directory(cwd).is_err() {
        return die(&ErrInfo::new(2, "cwd must be an existing directory"));
    }
    match proc::run_in(argv, "", ms, inherit_stdin, cwd) {
        Err(e) => die(&e),
        Ok(rep) => {
            print_out(&format!("{}\n", report::show(&rep)));
            finish(rep.code)
        }
    }
}

fn update() -> i32 {
    #[cfg(windows)]
    {
        return die(&ErrInfo::new(
            2,
            "update via install.sh is Unix-only; download the Windows release archive or upgrade via npm",
        ));
    }
    #[cfg(unix)]
    {
        print_err(&format!("{}\n", cli::UPDATE_COMMAND));
        let argv = vec![
            "/bin/sh".to_string(),
            "-c".to_string(),
            cli::UPDATE_COMMAND.to_string(),
        ];
        match proc::run_in(&argv, "", cli::UPDATE_TIMEOUT, false, "") {
            Err(e) => die(&e),
            Ok(rep) => {
                print_out(&rep.stdout);
                if !rep.stderr.is_empty() {
                    print_err(&format!("{}\n", trim_end(&rep.stderr)));
                }
                finish(rep.code)
            }
        }
    }
}

fn validate_file(path: &str) -> i32 {
    let bytes = match fs::read(path) {
        Ok(b) => b,
        Err(_) => return die(&ErrInfo::new(1, "failed to read request file")),
    };
    let doc = match codec::read_bytes(&bytes) {
        Ok(d) => d,
        Err(e) => return die(&e),
    };
    if let Err(e) = wire::validate_request(&doc) {
        return die(&e);
    }
    match codec::encode(&doc) {
        Ok(text) => {
            print_out(&format!("{}\n", text));
            0
        }
        Err(e) => die(&e),
    }
}

fn list_jobs() -> i32 {
    let (ids, truncated) = match store::list_ids(1024) {
        Ok(r) => r,
        Err(e) => return die(&e),
    };
    let mut entries = Vec::new();
    for id in ids {
        let meta = store::read_job_file(&id, "meta.json", jobs::META_LIMIT);
        let receipt = store::read_job_file(&id, "receipt.json", jobs::SPOOL_LIMIT);
        let ready = store::read_job_file(&id, "ready", 64);
        match jobs::classify(&id, &meta, &receipt, &ready, false) {
            Probe::Skip => {}
            Probe::Known(entry) => entries.push(entry),
            Probe::Lease(m) => {
                let live = store::probe_lease(&id).unwrap_or(false);
                if live {
                    entries.push(jobs::unsettled(&id, &m, "running", ""));
                } else {
                    let again = store::read_job_file(&id, "receipt.json", jobs::SPOOL_LIMIT);
                    if let Some(e) = jobs::dead(&id, &m, &again) {
                        entries.push(e);
                    }
                }
            }
        }
    }
    print_out(&format!("{}\n", jobs::list_json(&entries, truncated)));
    0
}

fn dispatch_pass(args: &[String]) -> i32 {
    let n = args.len();
    let verb = args.first().map(String::as_str).unwrap_or("");
    if n == 0 || (verb == "--help" && n == 1) {
        print_out(&format!("{}\n", cli::USAGE));
        return 0;
    }
    if verb == "--version" && n == 1 {
        print_out(&format!("{}\n", cli::version_line(runtime(), &platform())));
        return 0;
    }
    if verb == "capabilities" && n == 1 {
        print_out(&format!("{}\n", cli::capabilities(cli::VERSION, &platform())));
        return 0;
    }
    if verb == "update" && n == 1 {
        return update();
    }
    if verb == "validate" && n == 2 {
        return validate_file(&args[1]);
    }
    if verb == "list" && n == 1 {
        return list_jobs();
    }
    #[cfg(feature = "http")]
    if verb == "__probe-http-init" && n == 1 {
        // Exercises the rustls/ureq client initialization in smoke/CI tests without network IO.
        let ca = std::env::var("CURL_CA_BUNDLE").ok();
        return match HttpClient::new(ca.as_deref()) {
            Ok(client) => {
                // Keep `post_bounded` reachable from release builds so LTO links the full stack.
                if std::env::var("JEV_FABRIC_HTTP_PROBE_URL").is_ok() {
                    let _ = client.post_bounded("https://127.0.0.1:0/", &[], "{}", 1, 1);
                }
                0
            }
            Err(e) => die(&e),
        };
    }
    die(&ErrInfo::new(2, jobs::JOB_USAGE))
}

fn execute_plan(command: &str, args: &[String], ms: u64, input: bool, launch: &Launch) -> i32 {
    if command == "exec" {
        return execute(args, ms, input, &launch.cwd);
    }
    die(&ErrInfo::new(
        2,
        format!("verb `{}` is not yet ported in the Rust vertical slice", command),
    ))
}

pub fn main_with(args: &[String]) -> i32 {
    let plan = match cli::parse(args) {
        Ok(p) => p,
        Err(e) => return die(&e),
    };
    match plan {
        Plan::Pass { args } => dispatch_pass(&args),
        Plan::Timed {
            command,
            args,
            timeout,
            input,
            launch,
        } => {
            let ms = match timeout {
                Some(v) => v,
                None => match configured(&command) {
                    Ok(v) => v,
                    Err(e) => return die(&e),
                },
            };
            execute_plan(&command, &args, ms, input, &launch)
        }
    }
}
