//! Native Rust `gdp-wired` formal proof runner and `docs/laws.md` generator.

mod codec;
mod decision;
mod jev;
mod jobs;
mod kit;
mod monitor;
mod serve;
mod spool;
mod store;
mod time;

use std::fs;
use std::path::PathBuf;
use std::time::Instant;

fn all_entries() -> Vec<kit::Entry> {
    let mut out = Vec::new();
    out.extend(spool::entries());
    out.extend(store::entries());
    out.extend(time::entries());
    out.extend(monitor::entries());
    out.extend(jobs::entries());
    out.extend(serve::entries());
    out.extend(jev::entries());
    out.extend(decision::entries());
    out.extend(codec::entries());
    out
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.iter().any(|a| a == "--doc" || a == "--doc-check") {
        let entries = all_entries();
        let text = kit::render_markdown(&entries);
        let root = PathBuf::from(env!("CARGO_MANIFEST_DIR"))
            .parent()
            .and_then(|p| p.parent())
            .expect("workspace root")
            .to_path_buf();
        let target = root.join("docs").join("laws.md");
        if args.iter().any(|a| a == "--doc-check") {
            let current = fs::read_to_string(&target).unwrap_or_default();
            if current.replace("\r\n", "\n") != text {
                eprintln!("docs/laws.md is stale: run `cargo run --release -p jev-laws -- --doc`");
                std::process::exit(1);
            }
            println!("docs/laws.md is current");
        } else {
            fs::write(&target, &text).expect("write docs/laws.md");
            println!("wrote docs/laws.md");
        }
        return;
    }

    let t0 = Instant::now();
    let entries = all_entries();
    let mut last_area = "";
    let mut failed = 0usize;
    let mut total = 0usize;

    for entry in &entries {
        if entry.area != last_area {
            println!("\n{}", entry.area);
            last_area = entry.area;
        }
        for row in kit::run_entry(entry) {
            total += 1;
            if !row.ok {
                failed += 1;
            }
            let mark = if row.ok { "ok  " } else { "FAIL" };
            println!("  {mark} {}", row.law);
            println!("         {}: {}", row.how, row.verdict);
        }
    }

    println!("\n{total} rows in {} ms", t0.elapsed().as_millis());
    if failed > 0 {
        println!("{failed} FAILED");
        std::process::exit(1);
    }
    println!("ALL LAWS PROVEN");
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn all_laws_proven() {
        let entries = all_entries();
        let mut failures = Vec::new();
        for entry in &entries {
            for row in kit::run_entry(entry) {
                if !row.ok {
                    failures.push(format!("[{}] {}: {}", entry.area, row.law, row.verdict));
                }
            }
        }
        assert!(
            failures.is_empty(),
            "law failures:\n{}",
            failures.join("\n")
        );
    }
}
