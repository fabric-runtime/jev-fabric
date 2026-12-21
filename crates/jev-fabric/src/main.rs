fn main() {
    jev_fabric::proc::install_signal_scope();
    let given: Vec<String> = std::env::args().skip(1).collect();
    let args = if given.first().map(String::as_str) == Some("--RTS") {
        &given[1..]
    } else {
        &given[..]
    };
    let verb = if args.first().map(String::as_str) == Some("--") {
        &args[1..]
    } else {
        args
    };
    let code = match verb.first().map(String::as_str) {
        Some("__job-worker") => jev_fabric::jobs::worker_main(verb),
        Some("__session-reaper") => jev_fabric::session::reaper_main(&verb[1..]),
        _ => jev_fabric::cli::main_with(args),
    };
    std::process::exit(code);
}
