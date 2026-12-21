fn main() {
    jev_fabric::proc::install_signal_scope();
    let given: Vec<String> = std::env::args().skip(1).collect();
    let args = if given.first().map(String::as_str) == Some("--RTS") {
        &given[1..]
    } else {
        &given[..]
    };
    let code = jev_fabric::cli::main_with(args);
    std::process::exit(code);
}
