//! In-process supervision of `serve` session children (`src/jobs/session.ts`).

use std::fs::File;
use std::io::Write;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::Duration;

use jev_core::codec;
use jev_core::jobs::{self as jobs_core, Ring};
use jev_core::report::{self, Raw, CANCELLED, STDERR_CUT, STDOUT_CUT};
use jev_core::result::CoreResult;
use jev_core::spool as spool_core;

use crate::jobs::{self, Cursor, WorkerShared, MARKER_LIMIT, SPOOL_LIMIT};
use crate::proc::{self, Supervise, JOB_TIMEOUT_MAX_MS, TAIL};
use crate::spool;
use crate::store;

const WORKER_LOGS: [&str; 2] = ["worker-out.log", "worker-err.log"];

fn header_bytes(count: u64, ended: bool) -> [u8; 16] {
    let mut h = [0u8; 16];
    h[0..8].copy_from_slice(&count.to_le_bytes());
    h[8..16].copy_from_slice(&(if ended { 1u64 } else { 0u64 }).to_le_bytes());
    h
}

fn mark_spool(dir: &str, name: &str, count: u64, ended: bool) {
    if let Ok(mut f) = store::reopen_spool_write(dir, name) {
        use std::io::{Seek, SeekFrom};
        if f.seek(SeekFrom::Start(0)).is_ok() {
            let _ = f.write_all(&header_bytes(count, ended));
        }
    }
}

pub struct Hooks {
    pub spawned: Box<dyn FnOnce(u32) + Send>,
    pub reaped: Box<dyn FnOnce(u32) + Send>,
    pub ended: Box<dyn FnOnce(bool) + Send>,
}

pub struct SessionChild {
    pub dir: String,
    pub input: Option<File>,
    cancel_flag: Arc<AtomicBool>,
    worker: Arc<WorkerShared>,
}

impl SessionChild {
    pub fn stop(&self) {
        self.cancel_flag.store(true, Ordering::SeqCst);
        self.worker.stop_requested.store(true, Ordering::SeqCst);
        self.worker.observer.ring();
    }
}

pub fn start(
    dir: &str,
    meta: &str,
    argv: &[String],
    lifetime: u64,
    cwd: &str,
    pipe: bool,
    hooks: Hooks,
) -> CoreResult<Option<SessionChild>> {
    for name in WORKER_LOGS {
        let mut f = store::open_spool(dir, name, true)?;
        let _ = f.write_all(&header_bytes(0, false));
    }

    let (stdin_r, stdin_w) = proc::create_pipe()?;

    let not_started = || {
        for name in WORKER_LOGS {
            mark_spool(dir, name, 0, true);
        }
        Ok(None)
    };

    let argv_refs: Vec<&str> = argv.iter().map(String::as_str).collect();
    if !proc::launchable()
        || !jobs_core::reaches_worker(&argv_refs)
        || lifetime < 1
        || lifetime > JOB_TIMEOUT_MAX_MS
    {
        drop(stdin_r);
        drop(stdin_w);
        return not_started();
    }

    let Ok(lease) = store::hold(dir) else {
        drop(stdin_r);
        drop(stdin_w);
        return not_started();
    };

    let (Ok(out_w), Ok(err_w), Ok(out_r), Ok(err_r)) = (
        store::open_spool(dir, "stdout.ring", true),
        store::open_spool(dir, "stderr.ring", true),
        store::open_spool(dir, "stdout.ring", false),
        store::open_spool(dir, "stderr.ring", false),
    ) else {
        drop(lease);
        drop(stdin_r);
        drop(stdin_w);
        return not_started();
    };

    let ring = jobs_core::started_ring(dir, meta);
    if store::put(dir, "events.jsonl", &jobs_core::lines(&ring)).is_err()
        || store::put(dir, "ready", "ready").is_err()
    {
        drop(lease);
        drop(stdin_r);
        drop(stdin_w);
        return not_started();
    }

    let input = if pipe { Some(stdin_w) } else { drop(stdin_w); None };

    let ring_bytes = jobs_core::meta_spool_limit(meta);
    let cancel_flag = Arc::new(AtomicBool::new(false));
    let worker = WorkerShared::new(dir.to_string());

    // External stop-marker sweeper (polls every 100ms while this child is alive).
    let sweep_done = Arc::new(AtomicBool::new(false));
    {
        let dir_s = dir.to_string();
        let sweep_done_c = Arc::clone(&sweep_done);
        let cancel_c = Arc::clone(&cancel_flag);
        let worker_c = Arc::clone(&worker);
        std::thread::spawn(move || {
            while !sweep_done_c.load(Ordering::SeqCst) {
                std::thread::sleep(Duration::from_millis(jobs_core::REST_MAX_MS));
                if sweep_done_c.load(Ordering::SeqCst) || cancel_c.load(Ordering::SeqCst) {
                    break;
                }
                if store::present_in_job(&dir_s, "stop") {
                    if let Ok(marker) = store::read_job_file(&dir_s, "stop", MARKER_LIMIT) {
                        if !marker.is_empty() {
                            cancel_c.store(true, Ordering::SeqCst);
                            worker_c.stop_requested.store(true, Ordering::SeqCst);
                            worker_c.observer.ring();
                            break;
                        }
                    }
                }
            }
        });
    }

    // Supervisor thread: runs child in its own session/process-group, records result.
    let sup_handle = {
        let argv_c = argv.to_vec();
        let cwd_c = cwd.to_string();
        let meta_c = meta.to_string();
        let worker_c = Arc::clone(&worker);
        let cancel_c = Arc::clone(&cancel_flag);
        let spawned_cb = hooks.spawned;
        let reaped_cb = hooks.reaped;
        std::thread::spawn(move || {
            let pid_holder = Arc::new(std::sync::atomic::AtomicU32::new(0));
            let pid_for_spawn = Arc::clone(&pid_holder);
            let on_out: Arc<dyn Fn() + Send + Sync> = {
                let w = Arc::clone(&worker_c);
                Arc::new(move || w.note_output())
            };
            let mut sup = Supervise::simple(&argv_c, lifetime);
            sup.timeout_max = JOB_TIMEOUT_MAX_MS;
            sup.stdin_file = Some(stdin_r);
            sup.logs = Some((out_w, err_w));
            sup.rolling = true;
            sup.ring_bytes = ring_bytes;
            sup.cwd = &cwd_c;
            sup.cancel_flag = Some(cancel_c);
            sup.cancelled_as = Some(15); // SIGTERM
            sup.session = true;
            sup.on_output = Some(on_out);
            sup.on_spawn = Some(Box::new(move |p| {
                pid_for_spawn.store(p, Ordering::SeqCst);
                spawned_cb(p);
            }));

            let res = proc::supervise_bytes(sup);
            let spawned_pid = pid_holder.load(Ordering::SeqCst);
            if spawned_pid > 0 {
                reaped_cb(spawned_pid);
            }
            if let Err(e) = worker_c.record_result(&meta_c, res) {
                *worker_c.failure.lock().unwrap_or_else(|e| e.into_inner()) = Some(e);
                worker_c.observer.ring();
            }
        })
    };

    // Observer thread: mirrors stdout.ring/stderr.ring -> events.jsonl, publishes receipt.json,
    // releases lease, marks worker logs ended, and notifies caller.
    {
        let dir_c = dir.to_string();
        let worker_c = Arc::clone(&worker);
        let cancel_c = Arc::clone(&cancel_flag);
        let sweep_done_c = Arc::clone(&sweep_done);
        let ended_cb = hooks.ended;
        std::thread::spawn(move || {
            let out_cur = Cursor::new_with_ring(out_r, true, ring_bytes);
            let err_cur = Cursor::new_with_ring(err_r, true, ring_bytes);
            let on_cancel = || {
                cancel_c.store(true, Ordering::SeqCst);
            };
            let obs = jobs::observe_loop(
                &worker_c,
                lifetime,
                out_cur,
                err_cur,
                ring,
                true,
                None,
                &on_cancel,
            );
            let published = match obs {
                Ok(()) => {
                    let _ = sup_handle.join();
                    true
                }
                Err(_) => {
                    cancel_c.store(true, Ordering::SeqCst);
                    let _ = sup_handle.join();
                    false
                }
            };
            sweep_done_c.store(true, Ordering::SeqCst);
            drop(lease);
            for name in WORKER_LOGS {
                mark_spool(&dir_c, name, 0, true);
            }
            ended_cb(published);
        });
    }

    Ok(Some(SessionChild {
        dir: dir.to_string(),
        input,
        cancel_flag,
        worker,
    }))
}

// ---- Crash reaper (`<self> --RTS __session-reaper <dir>...`) ----------------

fn saved_ring(text: &str) -> Ring {
    let lines: Vec<String> = text
        .split('\n')
        .filter(|l| !l.is_empty())
        .map(String::from)
        .collect();
    let last = lines.last().and_then(|l| jobs_core::sequence(l));
    let next = match last {
        Some(n) => n.wrapping_add(1),
        None => 1,
    };
    let mut newest: Vec<String> = lines.into_iter().rev().collect();
    newest.truncate(jobs_core::RING_SIZE);
    Ring { next, newest }
}

fn seen_offset(ring: &Ring, stream: &str, count: u64) -> u64 {
    for line in &ring.newest {
        let ev = jobs_core::document(line);
        let kind = codec::field(&ev, "type");
        let data = codec::field(&ev, "data");
        let (Some(codec::Json::Str(k)), Some(d)) = (kind, data) else {
            continue;
        };
        if k != "process.output" {
            continue;
        }
        let Some(codec::Json::Str(s)) = codec::field(d, "stream") else {
            continue;
        };
        if s != stream {
            continue;
        }
        if let (Some(codec::Json::Num(off)), Some(codec::Json::Num(cnt))) =
            (codec::field(d, "offset"), codec::field(d, "bytes"))
        {
            if let (Ok(o), Ok(c)) = (off.parse::<u64>(), cnt.parse::<u64>()) {
                return o.saturating_add(c);
            }
        }
    }
    if (ring.next as usize).saturating_sub(1) == ring.newest.len() {
        0
    } else {
        count
    }
}

fn tail_ring(f: &File, ring: u64) -> CoreResult<(Vec<u8>, bool, u64)> {
    let count = spool::head_of(f)?.count;
    let start = spool_core::oldest_in(count, ring).max(spool_core::minus(count, TAIL as u64));
    let bytes = spool::ring_bytes_in(f, start, count.saturating_sub(start), ring)?;
    Ok((bytes, count > TAIL as u64, count))
}

fn reap_one(dir: &str) -> CoreResult<()> {
    let Ok(lease) = store::hold(dir) else {
        return Ok(());
    };
    let _lease = lease;
    if !store::read_job_file(dir, "receipt.json", SPOOL_LIMIT)?.is_empty() {
        return Ok(());
    }
    if store::read_job_file(dir, "ready", MARKER_LIMIT)?.is_empty() {
        return Ok(());
    }
    let meta = store::read_job_file(dir, "meta.json", jobs_core::META_LIMIT)?;
    let events_text = store::read_job_file(dir, "events.jsonl", SPOOL_LIMIT)?;
    let mut ring = saved_ring(&events_text);

    let ring_bytes = jobs_core::meta_spool_limit(&meta);
    let out_f = store::open_spool(dir, "stdout.ring", false)?;
    let err_f = store::open_spool(dir, "stderr.ring", false)?;
    let (o_bytes, o_cut, o_count) = tail_ring(&out_f, ring_bytes)?;
    let (e_bytes, e_cut, e_count) = tail_ring(&err_f, ring_bytes)?;

    let mut out_cur = Cursor::at_with_ring(out_f, seen_offset(&ring, "stdout", o_count), true, ring_bytes);
    let mut err_cur = Cursor::at_with_ring(err_f, seen_offset(&ring, "stderr", e_count), true, ring_bytes);
    let (r1, _) = jobs::observe_cursor(&mut out_cur, ring, "stdout")?;
    let (r2, _) = jobs::observe_cursor(&mut err_cur, r1, "stderr")?;
    ring = r2;

    let flags = CANCELLED
        | if o_cut { STDOUT_CUT } else { 0 }
        | if e_cut { STDERR_CUT } else { 0 };
    let dec = report::decode(Raw {
        code: 143,
        flags,
        stdout: String::from_utf8_lossy(&o_bytes).into_owned(),
        stderr: String::from_utf8_lossy(&e_bytes).into_owned(),
    });
    let receipt = jobs_core::with_id(dir, &meta, &report::show(&dec));
    store::put(dir, "result.json", &receipt)?;
    mark_spool(dir, "stdout.ring", o_count, true);
    mark_spool(dir, "stderr.ring", e_count, true);

    ring = jobs::close_cursor(out_cur, ring, "stdout");
    ring = jobs::close_cursor(err_cur, ring, "stderr");
    ring = jobs_core::event(ring, "job.finished", "{\"receiptAvailable\":true}");
    store::put(dir, "events.jsonl", &jobs_core::lines(&ring))?;
    store::put(dir, "receipt.json", &receipt)?;
    Ok(())
}

pub fn reaper_main(dirs: &[String]) -> i32 {
    for dir in dirs {
        let _ = reap_one(dir);
    }
    0
}
