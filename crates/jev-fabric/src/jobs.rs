//! Durable detached jobs (`src/jobs/jobs.ts`).

use std::fs::File;
use std::io::{self, Read, Write};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};

use jev_core::codec;
use jev_core::jobs::{self as core, Pending, Probe, Ring};
use jev_core::print::quote;
use jev_core::report::{self, Raw, CANCELLED};
use jev_core::result::{died, fail, CoreResult, ErrInfo};
use jev_core::spool as spool_core;
use jev_core::streams::Decoder;
use jev_core::text::cp_length;
use jev_core::time as time_core;

use crate::proc::{self, Supervise, JOB_TIMEOUT_MAX_MS};
use crate::spool;
use crate::store;
use crate::time;

pub const SPOOL_LIMIT: usize = 1_048_576;
pub const WINDOW: u64 = 2048;
pub const MARKER_LIMIT: usize = 16;
pub const MAX_JOBS: usize = 1024;
const TICK_MS: u64 = 25;

/// Thread-safe doorbell used by supervisor/observer/feeder threads.
pub struct Bell {
    state: Mutex<bool>,
    cv: Condvar,
}

impl Bell {
    pub fn new() -> Self {
        Self {
            state: Mutex::new(false),
            cv: Condvar::new(),
        }
    }

    pub fn ring(&self) {
        let mut g = self.state.lock().unwrap_or_else(|e| e.into_inner());
        *g = true;
        self.cv.notify_all();
    }

    pub fn clear(&self) {
        let mut g = self.state.lock().unwrap_or_else(|e| e.into_inner());
        *g = false;
    }

    pub fn rest(&self, ms: Option<u64>) {
        let mut g = self.state.lock().unwrap_or_else(|e| e.into_inner());
        if *g {
            return;
        }
        match ms {
            None => {
                while !*g {
                    g = self.cv.wait(g).unwrap_or_else(|e| e.into_inner());
                }
            }
            Some(dur) => {
                let deadline = Instant::now() + Duration::from_millis(dur);
                while !*g {
                    let rem = deadline.saturating_duration_since(Instant::now());
                    if rem.is_zero() {
                        break;
                    }
                    let (ng, res) = self
                        .cv
                        .wait_timeout(g, rem)
                        .unwrap_or_else(|e| e.into_inner());
                    g = ng;
                    if res.timed_out() {
                        break;
                    }
                }
            }
        }
    }
}

pub struct Cursor {
    file: File,
    offset: u64,
    decoder: Decoder,
    rolling: bool,
    ring_bytes: u64,
}

impl Cursor {
    pub fn new(file: File, rolling: bool) -> Self {
        Self::at_with_ring(file, 0, rolling, spool_core::RING)
    }

    pub fn new_with_ring(file: File, rolling: bool, ring_bytes: u64) -> Self {
        Self::at_with_ring(file, 0, rolling, ring_bytes)
    }

    pub fn at(file: File, offset: u64, rolling: bool) -> Self {
        Self::at_with_ring(file, offset, rolling, spool_core::RING)
    }

    pub fn at_with_ring(file: File, offset: u64, rolling: bool, ring_bytes: u64) -> Self {
        Self {
            file,
            offset,
            decoder: Decoder::empty(),
            rolling,
            ring_bytes: ring_bytes.clamp(spool_core::RING, spool_core::RING_MAX),
        }
    }
}

fn output_event(
    ring: Ring,
    stream: &str,
    offset: u64,
    count: u64,
    omitted: u64,
    text: &str,
    changed: bool,
) -> Ring {
    if !changed {
        return ring;
    }
    core::event(
        ring,
        "process.output",
        &format!(
            "{{\"stream\":{},\"offset\":{},\"bytes\":{},\"omittedBytes\":{},\"text\":{}}}",
            quote(stream),
            offset,
            count,
            omitted,
            quote(text)
        ),
    )
}

fn limit_reached(ring: Ring, stream: &str, reached: bool) -> Ring {
    if !reached {
        return ring;
    }
    core::event(
        ring,
        "process.spool_limit",
        &format!(
            "{{\"stream\":{},\"limitBytes\":1048576,\"mayBeTruncated\":true}}",
            quote(stream)
        ),
    )
}

pub fn observe_cursor(c: &mut Cursor, mut ring: Ring, stream: &str) -> CoreResult<(Ring, u64)> {
    let (start, omitted, bytes) = if c.rolling {
        let h = spool::head_of(&c.file)?;
        let start = spool_core::minus(h.count, WINDOW).max(c.offset);
        let bytes = spool::ring_bytes_in(&c.file, start, spool_core::minus(h.count, start), c.ring_bytes)?;
        let after = spool::head_of(&c.file)?;
        let lost = spool_core::overwritten_in(start, bytes.len() as u64, after.count, c.ring_bytes);
        let lost_u = lost as usize;
        let slice = bytes[lost_u.min(bytes.len())..].to_vec();
        (start + lost, spool_core::minus(start, c.offset) + lost, slice)
    } else {
        let size = c
            .file
            .metadata()
            .map_err(|e| ErrInfo::new(e.raw_os_error().unwrap_or(5), "native file operation failed"))?
            .len();
        let start = spool_core::minus(size.min(spool_core::RING), WINDOW).max(c.offset);
        let bytes = spool::read_at(&c.file, start, WINDOW as usize)?;
        (start, spool_core::minus(start, c.offset), bytes)
    };

    if omitted != 0 {
        c.decoder = Decoder::empty();
    }
    c.decoder.feed(&bytes);
    let text = c.decoder.take();
    let count = bytes.len() as u64;
    c.offset = start + count;

    let any = count != 0;
    ring = output_event(ring, stream, start, count, omitted, &text, any);
    let reached = any && !c.rolling && start + count >= spool_core::RING;
    ring = limit_reached(ring, stream, reached);
    Ok((ring, count))
}

pub fn close_cursor(c: Cursor, ring: Ring, stream: &str) -> Ring {
    let offset = c.offset;
    let text = c.decoder.finish();
    let changed = !text.is_empty();
    output_event(ring, stream, offset, 0, 0, &text, changed)
}

pub struct WorkerShared {
    pub id: String,
    pub result: Mutex<Option<String>>,
    pub failure: Mutex<Option<ErrInfo>>,
    pub observer: Bell,
    pub feeder: Bell,
    pub written: AtomicU64,
    pub seen: AtomicU64,
    pub stop_requested: AtomicBool,
}

impl WorkerShared {
    pub fn new(id: String) -> Arc<Self> {
        Arc::new(Self {
            id,
            result: Mutex::new(None),
            failure: Mutex::new(None),
            observer: Bell::new(),
            feeder: Bell::new(),
            written: AtomicU64::new(0),
            seen: AtomicU64::new(0),
            stop_requested: AtomicBool::new(false),
        })
    }

    pub fn note_output(&self) {
        self.written.fetch_add(1, Ordering::SeqCst);
        self.observer.ring();
    }

    pub fn record_result(&self, meta: &str, res: CoreResult<Raw<Vec<u8>>>) -> CoreResult<()> {
        let text = match res {
            Ok(raw) => {
                let dec = report::decode(Raw {
                    code: raw.code,
                    flags: raw.flags,
                    stdout: String::from_utf8_lossy(&raw.stdout).into_owned(),
                    stderr: String::from_utf8_lossy(&raw.stderr).into_owned(),
                });
                core::with_id(&self.id, meta, &report::show(&dec))
            }
            Err(_) => {
                let stopped = store::read_job_file(&self.id, "stop", MARKER_LIMIT)?;
                if stopped.is_empty() {
                    core::failed(&self.id, meta, "command launch failed")
                } else {
                    let dec = report::decode(Raw {
                        code: 143,
                        flags: CANCELLED,
                        stdout: String::new(),
                        stderr: String::new(),
                    });
                    core::with_id(&self.id, meta, &report::show(&dec))
                }
            }
        };
        store::put(&self.id, "result.json", &text)?;
        *self.result.lock().unwrap_or_else(|e| e.into_inner()) = Some(text);
        self.observer.ring();
        self.feeder.ring();
        Ok(())
    }
}

fn rest_aligned(bell: &Bell, ms: Option<u64>) {
    let begin = Instant::now();
    bell.rest(ms);
    let waited = begin.elapsed().as_millis() as u64;
    let ticks = ((waited + core::TICK_MS - 1) / core::TICK_MS).max(1);
    let target = ticks * core::TICK_MS;
    if target > waited && ms.map_or(true, |m| waited < m) {
        std::thread::sleep(Duration::from_millis(target - waited));
    }
}

pub fn observe_loop(
    w: &Arc<WorkerShared>,
    timeout: u64,
    mut out: Cursor,
    mut err: Cursor,
    mut ring: Ring,
    announced: bool,
    parent: Option<&str>,
    on_cancel: &dyn Fn(),
) -> CoreResult<()> {
    let mut pending: Pending = core::FIRST_PENDING;
    let mut fuel = core::control_fuel(timeout);

    loop {
        if fuel == 0 {
            if pending.unsaved {
                let _ = store::put(&w.id, "events.jsonl", &core::lines(&ring));
            }
            on_cancel();
            let r1 = close_cursor(out, ring, "stdout");
            let _ = close_cursor(err, r1, "stderr");
            return fail(1, "job controller fuel exhausted");
        }
        fuel -= 1;

        w.observer.clear();
        if let Some(e) = w.failure.lock().unwrap_or_else(|e| e.into_inner()).clone() {
            return Err(e);
        }

        if !announced {
            let stopped = store::read_job_file(&w.id, "stop", MARKER_LIMIT)?;
            if !stopped.is_empty() {
                on_cancel();
            }
            if let Some(p) = parent {
                if store::parent_pid() != p {
                    on_cancel();
                }
            }
        } else if w.stop_requested.load(Ordering::SeqCst) {
            on_cancel();
        }

        let receipt = w.result.lock().unwrap_or_else(|e| e.into_inner()).clone();
        let mut out_count = 0u64;
        let mut err_count = 0u64;
        let cur_written = w.written.load(Ordering::SeqCst);
        if receipt.is_some() || w.seen.load(Ordering::SeqCst) != cur_written {
            w.seen.store(cur_written, Ordering::SeqCst);
            let (r1, c1) = observe_cursor(&mut out, ring, "stdout")?;
            let (r2, c2) = observe_cursor(&mut err, r1, "stderr")?;
            ring = r2;
            out_count = c1;
            err_count = c2;
        }

        let done = receipt.is_some();
        let changed = out_count != 0 || err_count != 0;
        let finished = done && !changed;
        let due = core::save_due(pending, changed, finished);
        if due {
            store::put(&w.id, "events.jsonl", &core::lines(&ring))?;
        }
        pending = core::after_tick(pending, changed, due);

        if finished {
            let final_receipt = receipt.unwrap();
            ring = close_cursor(out, ring, "stdout");
            ring = close_cursor(err, ring, "stderr");
            ring = core::event(ring, "job.finished", "{\"receiptAvailable\":true}");
            store::put(&w.id, "events.jsonl", &core::lines(&ring))?;
            store::put(&w.id, "receipt.json", &final_receipt)?;
            return Ok(());
        }

        if !done {
            rest_aligned(&w.observer, core::rest_for(pending, announced));
        }
    }
}

fn run_feeder(w: Arc<WorkerShared>, until: Instant, mut writer: File) {
    let mut delay_ms: u64 = 1;
    loop {
        w.feeder.clear();
        if Instant::now() >= until {
            return;
        }
        let finished = w.result.lock().unwrap_or_else(|e| e.into_inner()).is_some();
        if finished {
            drop(writer);
            let _ = store::enqueue(&w.id, "", true, core::QUEUE_MAX);
            return;
        }
        let mut moved = false;
        if let Ok(raw) = store::dequeue(&w.id, core::QUEUE_MAX) {
            let q = core::taken_bytes(&raw);
            moved = !q.bytes.is_empty() || q.closed;
            if !q.bytes.is_empty() && writer.write_all(&q.bytes).is_err() {
                drop(writer);
                let _ = store::enqueue(&w.id, "", true, core::QUEUE_MAX);
                return;
            }
            if q.closed {
                drop(writer);
                return;
            }
        }
        delay_ms = if moved { 1 } else { (delay_ms * 2).min(100) };
        w.feeder.rest(Some(delay_ms));
    }
}

fn worker_run(id: &str, mode: &str, cwd: &str, argv: &[String], timeout: u64) -> CoreResult<()> {
    store::claim(id)?;
    let ready = store::read_job_file(id, "ready", MARKER_LIMIT)?;
    let receipt = store::read_job_file(id, "receipt.json", SPOOL_LIMIT)?;
    let meta = store::read_job_file(id, "meta.json", core::META_LIMIT)?;
    if !(ready.is_empty() && receipt.is_empty()) {
        return fail(1, "job already started or terminal");
    }

    let rolling = match mode {
        "batch" => false,
        "pipe" | "session" | "session-null" => true,
        _ => return fail(2, "unknown job worker mode"),
    };
    let (out_name, err_name) = if rolling {
        ("stdout.ring", "stderr.ring")
    } else {
        ("stdout.bin", "stderr.bin")
    };

    let out_w = store::open_spool(id, out_name, true)?;
    let err_w = store::open_spool(id, err_name, true)?;
    let out_r = store::open_spool(id, out_name, false)?;
    let err_r = store::open_spool(id, err_name, false)?;

    let (stdin_r, pipe_w) = match mode {
        "batch" => (None, None),
        "pipe" => {
            let (r, w) = proc::create_pipe()?;
            (Some(r), Some(w))
        }
        "session-null" => {
            let (r, w) = proc::create_pipe()?;
            drop(w);
            (Some(r), None)
        }
        "session" => (None, None),
        _ => unreachable!(),
    };
    let inherit_stdin = mode == "session";
    let parent = if mode == "session" || mode == "session-null" {
        Some(store::parent_pid())
    } else {
        None
    };

    let ring = core::started_ring(id, &meta);
    store::put(id, "events.jsonl", &core::lines(&ring))?;
    store::put(id, "ready", "ready")?;

    let w = WorkerShared::new(id.to_string());

    let feeder_handle = pipe_w.map(|writer| {
        let wf = Arc::clone(&w);
        let until = Instant::now() + Duration::from_millis(core::control_fuel(timeout) as u64 * core::TICK_MS);
        std::thread::spawn(move || run_feeder(wf, until, writer))
    });

    let ws = Arc::clone(&w);
    let argv_owned = argv.to_vec();
    let cwd_owned = cwd.to_string();
    let meta_owned = meta.clone();
    let work_handle = std::thread::spawn(move || {
        let w_cb = Arc::clone(&ws);
        let mut opts = Supervise::simple(&argv_owned, timeout);
        opts.timeout_max = JOB_TIMEOUT_MAX_MS;
        opts.inherit_stdin = inherit_stdin;
        opts.stdin_file = stdin_r;
        opts.logs = Some((out_w, err_w));
        opts.rolling = rolling;
        opts.cwd = &cwd_owned;
        opts.on_output = Some(Arc::new(move || w_cb.note_output()));
        let res = proc::supervise_bytes(opts);
        if let Err(e) = ws.record_result(&meta_owned, res) {
            *ws.failure.lock().unwrap_or_else(|e| e.into_inner()) = Some(e);
            ws.observer.ring();
            ws.feeder.ring();
        }
    });

    let obs_res = observe_loop(
        &w,
        timeout,
        Cursor::new(out_r, rolling),
        Cursor::new(err_r, rolling),
        ring,
        false,
        parent.as_deref(),
        &proc::cancel_scope,
    );

    let _ = work_handle.join();
    if let Some(fh) = feeder_handle {
        let _ = fh.join();
    }
    obs_res
}

// ---- Status, recovery, wait, stop -------------------------------------------

fn recover(id: &str, receipt: String) -> CoreResult<String> {
    if !receipt.is_empty() {
        return Ok(receipt);
    }
    let meta = store::read_job_file(id, "meta.json", core::META_LIMIT)?;
    let failed = core::failed(id, &meta, "worker exited without a terminal receipt");
    store::put(id, "receipt.json", &failed)?;
    Ok(failed)
}

pub fn status_read(id: &str) -> CoreResult<String> {
    let current = store::read_job_file(id, "receipt.json", SPOOL_LIMIT)?;
    if !current.is_empty() {
        return Ok(current);
    }
    if store::probe_lease(id)? {
        return Ok(String::new());
    }
    recover(id, store::read_job_file(id, "receipt.json", SPOOL_LIMIT)?)
}

fn settled_read(id: &str) -> CoreResult<String> {
    let current = store::read_job_file(id, "receipt.json", SPOOL_LIMIT)?;
    if !current.is_empty() {
        return Ok(current);
    }
    let ready = store::read_job_file(id, "ready", MARKER_LIMIT)?;
    if ready.is_empty() {
        return Ok(String::new());
    }
    if store::probe_lease(id)? {
        return Ok(String::new());
    }
    recover(id, store::read_job_file(id, "receipt.json", SPOOL_LIMIT)?)
}

fn show_running(id: &str, out: &mut dyn FnMut(&str)) -> CoreResult<()> {
    let meta = store::read_job_file(id, "meta.json", core::META_LIMIT)?;
    out(&core::running(id, &meta));
    Ok(())
}

fn poll_until(
    fuel_ticks: u64,
    mut text: String,
    mut look: impl FnMut() -> CoreResult<String>,
) -> CoreResult<String> {
    let ceiling = Instant::now() + Duration::from_millis(fuel_ticks * core::TICK_MS);
    let mut n = 0usize;
    while text.is_empty() {
        let now = Instant::now();
        if now >= ceiling {
            return Ok(String::new());
        }
        let delay = Duration::from_millis(core::poll_delay(n)).min(ceiling - now);
        std::thread::sleep(delay);
        text = look()?;
        n += 1;
    }
    Ok(text)
}

fn wait_for(fuel_ticks: u64, id: &str, out: &mut dyn FnMut(&str)) -> CoreResult<()> {
    let initial = status_read(id)?;
    let text = poll_until(fuel_ticks, initial, || status_read(id))?;
    if !text.is_empty() {
        out(&text);
        Ok(())
    } else {
        show_running(id, out)
    }
}

fn within(raw: &str, max: u64) -> CoreResult<u64> {
    let Some(ms) = time_core::read_u32(raw) else {
        return fail(2, format!("timeout must be 1..{} milliseconds", max));
    };
    let ms = ms as u64;
    if ms < 1 || ms > max {
        return fail(2, format!("timeout must be 1..{} milliseconds", max));
    }
    Ok(ms)
}

fn start_checked(
    ms: &str,
    label: &str,
    cwd: &str,
    mode: &str,
    argv: &[String],
    out: &mut dyn FnMut(&str),
) -> CoreResult<()> {
    let limit = within(ms, JOB_TIMEOUT_MAX_MS)?;
    let chosen = core::optional_label(label)?;
    if !cwd.is_empty() && store::directory(cwd).is_err() {
        return fail(2, "cwd must be an existing directory");
    }
    let self_bin = store::self_path()?;
    let id = store::make(MAX_JOBS)?;
    let meta = core::meta(&chosen, &store::clock_ms(), "durable", mode == "pipe");
    store::put(&id, "meta.json", &meta)?;

    let mut worker_argv = vec![
        self_bin,
        "--RTS".to_string(),
        "__job-worker".to_string(),
        id.clone(),
        limit.to_string(),
        mode.to_string(),
        cwd.to_string(),
    ];
    worker_argv.extend(argv.iter().cloned());

    if store::spawn_detached(&worker_argv).is_err() {
        let _ = store::put(
            &id,
            "receipt.json",
            &core::failed(&id, &meta, "worker launch failed"),
        );
        return fail(1, "native worker launch failed");
    }

    let ready = poll_until(200, String::new(), || {
        store::read_job_file(&id, "ready", MARKER_LIMIT)
    })?;
    if !ready.is_empty() {
        out(&format!("{{\"id\":{}}}", quote(&id)));
        Ok(())
    } else {
        let _ = store::put(&id, "stop", "stop");
        fail(1, "native job did not become ready")
    }
}

// ---- events, follow, list, write, read --------------------------------------

fn events(id: &str, after: u32, out: &mut dyn FnMut(&str)) -> CoreResult<()> {
    let text = store::read_job_file(id, "events.jsonl", SPOOL_LIMIT)?;
    for line in text.split('\n') {
        if let Some(n) = core::sequence(line) {
            if n > after {
                out(line);
            }
        }
    }
    Ok(())
}

fn parse_cursor(raw: &str) -> CoreResult<u32> {
    time_core::read_u32(raw).ok_or_else(|| ErrInfo::new(2, "after-sequence must be a U32"))
}

fn events_ready(id: &str, after: u32) -> CoreResult<bool> {
    let receipt = settled_read(id)?;
    let text = store::read_job_file(id, "events.jsonl", SPOOL_LIMIT)?;
    let lines: Vec<&str> = text.split('\n').collect();
    Ok(!receipt.is_empty() || core::pending(&lines, after))
}

fn events_wait(id: &str, after: u32, ms: u64, out: &mut dyn FnMut(&str)) -> CoreResult<()> {
    let mut found = events_ready(id, after)?;
    let mut fuel = (ms + 24) / 25;
    while !found && fuel > 0 {
        std::thread::sleep(Duration::from_millis(TICK_MS));
        found = events_ready(id, after)?;
        fuel -= 1;
    }
    events(id, after, out)
}

fn follow(id: &str, after: u32, ms: u64, out: &mut dyn FnMut(&str)) -> CoreResult<()> {
    let started = Instant::now();
    let mut cursor = after;
    let mut fuel = core::follow_fuel(ms);
    loop {
        let receipt = settled_read(id)?;
        let text = store::read_job_file(id, "events.jsonl", SPOOL_LIMIT)?;
        let lines: Vec<&str> = text.split('\n').collect();
        let followed = core::follow(&lines, cursor);
        for line in &followed.outs {
            out(line);
        }
        cursor = followed.cursor;
        let expired = started.elapsed().as_millis() as u64 >= ms;
        match core::follow_decision(!receipt.is_empty(), expired) {
            core::FollowDecision::Finished => {
                out(&core::end_json("finished", cursor, &receipt));
                return Ok(());
            }
            core::FollowDecision::Expired => {
                let meta = store::read_job_file(id, "meta.json", core::META_LIMIT)?;
                out(&core::end_json("timeout", cursor, &core::running(id, &meta)));
                return Ok(());
            }
            core::FollowDecision::Continue => {
                if fuel == 0 {
                    let meta = store::read_job_file(id, "meta.json", core::META_LIMIT)?;
                    out(&core::end_json("timeout", cursor, &core::running(id, &meta)));
                    return Ok(());
                }
                fuel -= 1;
                std::thread::sleep(Duration::from_millis(TICK_MS));
            }
        }
    }
}

pub fn inspect_one(id: &str, sessions: bool) -> Option<core::Entry> {
    let meta = store::read_job_file(id, "meta.json", core::META_LIMIT);
    let receipt = store::read_job_file(id, "receipt.json", SPOOL_LIMIT);
    let ready = store::read_job_file(id, "ready", MARKER_LIMIT);
    match core::classify(id, &meta, &receipt, &ready, sessions) {
        Probe::Skip => None,
        Probe::Known(e) => Some(e),
        Probe::Lease(m) => {
            let alive = store::probe_lease(id).ok()?;
            if alive {
                Some(core::unsettled(id, &m, "running", ""))
            } else {
                let again = store::read_job_file(id, "receipt.json", SPOOL_LIMIT);
                core::dead(id, &m, &again)
            }
        }
    }
}

pub fn inspect_all(ids: &[String], sessions: bool) -> Vec<core::Entry> {
    ids.iter()
        .filter_map(|id| inspect_one(id, sessions))
        .collect()
}

pub fn list(out: &mut dyn FnMut(&str)) -> CoreResult<()> {
    let (ids, truncated) = store::list_ids(MAX_JOBS)?;
    let entries = inspect_all(&ids, false);
    out(&core::list_json(&entries, truncated));
    Ok(())
}

fn write_checked(id: &str, text: &str, out: &mut dyn FnMut(&str)) -> CoreResult<()> {
    if cp_length(text) > spool_core::WRITE_MAX {
        return fail(2, "write takes at most 1048576 characters");
    }
    let rec = spool::queue_write(id, text, false)?;
    out(&rec);
    Ok(())
}

fn write_stdin(id: &str, out: &mut dyn FnMut(&str)) -> CoreResult<()> {
    let mut buf = Vec::new();
    let mut reader = io::stdin().take((spool_core::WRITE_MAX as u64 * 4) + 1);
    let _ = reader.read_to_end(&mut buf);
    let text = codec::decode_utf8_with_limit(&buf, spool_core::WRITE_MAX * 4)?;
    write_checked(id, &text, out)
}

pub fn command(args: &[String], out: &mut dyn FnMut(&str)) -> CoreResult<()> {
    let n = args.len();
    let verb = args.first().map(String::as_str).unwrap_or("");
    match (verb, n) {
        ("start", n) if n >= 3 => start_checked(&args[1], "", "", "batch", &args[2..], out),
        ("__start", n) if n >= 6 => {
            start_checked(&args[1], &args[2], &args[3], &args[4], &args[5..], out)
        }
        ("__job-worker", n) if n >= 6 => {
            let limit = within(&args[2], JOB_TIMEOUT_MAX_MS)?;
            worker_run(&args[1], &args[3], &args[4], &args[5..], limit)
        }
        ("status", 2) => {
            store::store_attempt(true)?;
            let text = status_read(&args[1])?;
            if text.is_empty() {
                show_running(&args[1], out)
            } else {
                out(&text);
                Ok(())
            }
        }
        ("wait", 3) => {
            let limit = within(&args[2], time::MAX_TIMEOUT)?;
            store::store_attempt(true)?;
            wait_for((limit + 24) / 25, &args[1], out)
        }
        ("stop", 2) => {
            store::store_attempt(true)?;
            let text = status_read(&args[1])?;
            if !text.is_empty() {
                out(&text);
                return Ok(());
            }
            store::put(&args[1], "stop", "stop")?;
            wait_for(80, &args[1], out)
        }
        ("events", 2) => {
            store::store_attempt(false)?;
            events(&args[1], 0, out)
        }
        ("events", 3) => {
            store::store_attempt(false)?;
            events(&args[1], parse_cursor(&args[2])?, out)
        }
        ("events", 4) => {
            let limit = within(&args[3], 300_000)?;
            let after = parse_cursor(&args[2])?;
            store::store_attempt(false)?;
            events_wait(&args[1], after, limit, out)
        }
        ("follow", 3) | ("follow", 4) => {
            let limit = within(&args[1], time::MAX_TIMEOUT)?;
            let after = if n == 4 { parse_cursor(&args[3])? } else { 0 };
            store::store_attempt(false)?;
            follow(&args[2], after, limit, out)
        }
        ("list", 1) => {
            store::store_attempt(false)?;
            list(out)
        }
        ("write", 3) if args[2] == "--stdin" => write_stdin(&args[1], out),
        ("write", n) if n >= 3 && args[2] == "--" => {
            write_checked(&args[1], &args[3..].join(" "), out)
        }
        ("close-input", 2) => {
            let rec = spool::queue_write(&args[1], "", true)?;
            out(&rec);
            Ok(())
        }
        ("read", _) => {
            let plan = core::read_plan(&args[1..])?;
            let rec = spool::read(
                &plan.id,
                &plan.stream,
                plan.offset,
                plan.max,
                plan.wait,
                plan.base64,
            )?;
            out(&rec);
            Ok(())
        }
        _ => fail(2, core::JOB_USAGE),
    }
}

pub fn worker_main(args: &[String]) -> i32 {
    proc::install_signal_scope();
    let mut out = |line: &str| {
        let _ = io::stdout().write_all(line.as_bytes());
        let _ = io::stdout().write_all(b"\n");
    };
    match command(args, &mut out) {
        Ok(()) => 0,
        Err(e) => {
            let d = died(&e);
            let _ = io::stderr().write_all(d.stderr.as_bytes());
            d.exit
        }
    }
}
