use std::io::{self, BufRead, Write};

fn main() {
    let stdin = io::stdin();
    let stdout = io::stdout();
    let mut out = io::BufWriter::new(stdout.lock());
    for line in stdin.lock().lines() {
        let Ok(line) = line else { break };
        if line.is_empty() {
            continue;
        }
        let reply = jev_oracle::dispatch(&line);
        if writeln!(out, "{}", reply).is_err() {
            break;
        }
        if out.flush().is_err() {
            break;
        }
    }
}
