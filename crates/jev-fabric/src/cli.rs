use std::io::{self, Write};

use jev_core::cli::{self, DefaultLimit, Launch, Plan};
use jev_core::report;
use jev_core::result::{died, CoreResult, ErrInfo};
#[cfg(unix)]
use jev_core::text::trim_end;

#[cfg(feature = "http")]
use crate::http::HttpClient;
use crate::jobs;
use crate::monitor;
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

pub fn platform() -> String {
    cli::platform_of(std::env::consts::OS, std::env::consts::ARCH)
}

fn runtime() -> &'static str {
    concat!("Rust ", env!("JEV_RUSTC_VERSION"))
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

fn run_lines(res: impl FnOnce(&mut dyn FnMut(&str)) -> CoreResult<()>) -> i32 {
    let mut out = |line: &str| {
        let _ = io::stdout().write_all(line.as_bytes());
        let _ = io::stdout().write_all(b"\n");
        let _ = io::stdout().flush();
    };
    match res(&mut out) {
        Ok(()) => 0,
        Err(e) => die(&e),
    }
}

fn dispatch(args: &[String]) -> i32 {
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
        return match crate::jev::validate_file(&args[1]) {
            Ok(out) => {
                print_out(&format!("{}\n", out));
                0
            }
            Err(e) => die(&e),
        };
    }
    if verb == "jev" && (n == 3 || n == 4) {
        return match crate::jev::jev_file(&args[1], &args[2], args.get(3).map(String::as_str)) {
            Ok(out) => {
                print_out(&format!("{}\n", out));
                0
            }
            Err(e) => die(&e),
        };
    }
    if verb == "decide" && n == 5 {
        return match crate::decision::cli::decide_flags_file(&args[1], &args[2], &args[3], &args[4]) {
            Ok(out) => {
                print_out(&format!("{}\n", out));
                0
            }
            Err(e) => die(&e),
        };
    }
    if verb == "decide" && (n == 3 || n == 4) {
        return match crate::decision::cli::decide_file(&args[1], &args[2], args.get(3).map(String::as_str)) {
            Ok(out) => {
                print_out(&format!("{}\n", out));
                0
            }
            Err(e) => die(&e),
        };
    }
    if verb == "resolve-decision" && n == 5 {
        return match crate::decision::cli::resolve_decision_file(&args[2], &args[4]) {
            Ok(out) => {
                print_out(&format!("{}\n", out));
                0
            }
            Err(e) => die(&e),
        };
    }
    if verb == "validate-decision" && n == 2 {
        return match crate::decision::cli::validate_decision_file(&args[1]) {
            Ok(out) => {
                print_out(&format!("{}\n", out));
                0
            }
            Err(e) => die(&e),
        };
    }
    if verb == "decision-providers" && n == 1 {
        return match crate::decision::cli::decision_providers() {
            Ok(out) => {
                print_out(&format!("{}\n", out));
                0
            }
            Err(e) => die(&e),
        };
    }
    if verb == "watch" {
        return run_lines(|out| monitor::command(args, out, None));
    }
    if verb == "serve" {
        return crate::serve::serve_main(&args[1..]);
    }
    #[cfg(feature = "http")]
    if verb == "__probe-http-init" && n == 1 {
        let ca = std::env::var("CURL_CA_BUNDLE").ok();
        return match HttpClient::new(ca.as_deref()) {
            Ok(client) => {
                if std::env::var("JEV_FABRIC_HTTP_PROBE_URL").is_ok() {
                    let _ = client.post_bounded("https://127.0.0.1:0/", &[], "{}", 1, 1);
                }
                0
            }
            Err(e) => die(&e),
        };
    }
    run_lines(|out| jobs::command(args, out))
}

fn execute_plan(command: &str, args: &[String], ms: u64, input: bool, launch: &Launch) -> i32 {
    if command == "exec" {
        return execute(args, ms, input, &launch.cwd);
    }
    let canon = cli::canonical(command, args, ms, input, launch);
    dispatch(&canon)
}

pub fn main_with(args: &[String]) -> i32 {
    let plan = match cli::parse(args) {
        Ok(p) => p,
        Err(e) => return die(&e),
    };
    match plan {
        Plan::Pass { args } => dispatch(&args),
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
