//! `watch` driver (`src/monitor/monitor.ts`).

use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};

use jev_core::monitor as policy;
use jev_core::result::{fail, CoreResult};

use crate::store;

const READ_LIMIT: usize = 1_048_576;
const TICK_MS: u64 = 25;

pub fn watch(
    id: &str,
    ms: &str,
    literal: &str,
    out: &mut dyn FnMut(&str),
    cancel: Option<&Arc<AtomicBool>>,
) -> CoreResult<()> {
    store::store_attempt(false)?;
    let Some(duration) = policy::validate(ms, literal) else {
        return fail(2, policy::USAGE);
    };

    let started = Instant::now();
    let mut model = policy::Model::default();
    let mut remaining = policy::fuel(duration);

    let (reason, terminal) = loop {
        if remaining == 0 {
            break ("fuel", false);
        }
        if cancel.is_some_and(|c| c.load(Ordering::SeqCst)) {
            break ("cancelled", false);
        }
        remaining -= 1;

        let events = store::read_job_file(id, "events.jsonl", READ_LIMIT)?;
        let lines: Vec<&str> = events.split('\n').collect();
        let step = policy::consume(&lines, model, literal, policy::BATCH_MAX);
        for line in &step.outs {
            out(line);
        }
        model = step.model;

        let receipt = store::read_job_file(id, "receipt.json", READ_LIMIT)?;
        let elapsed = started.elapsed().as_millis() as u64;
        match policy::decide(&policy::summarize(&model), &receipt, elapsed, duration as u64) {
            policy::Decision::Stop { reason, terminal } => break (reason.as_str(), terminal),
            policy::Decision::Poll => {
                std::thread::sleep(Duration::from_millis(TICK_MS));
            }
        }
    };

    let drained = policy::drain(model, literal, terminal);
    for line in &drained.outs {
        out(line);
    }
    let summary = policy::summarize(&drained.model);
    let elapsed = started.elapsed().as_millis() as u64;
    out(&policy::end_json(
        reason,
        terminal,
        summary.lines,
        summary.batches,
        drained.model.losses,
        elapsed,
    ));
    Ok(())
}

pub fn command(
    args: &[String],
    out: &mut dyn FnMut(&str),
    cancel: Option<&Arc<AtomicBool>>,
) -> CoreResult<()> {
    if args.len() == 4 && args[0] == "watch" {
        watch(&args[1], &args[2], &args[3], out, cancel)
    } else {
        fail(2, "usage: watch <id> <duration-ms> <literal>")
    }
}
