//! `read` and `write` on a job's streams (`src/spool/spool.ts`).

use std::fs::File;
use std::time::{Duration, Instant};

use jev_core::jobs as jobs_core;
use jev_core::result::{fail, CoreResult, ErrInfo};
use jev_core::spool as core;

use crate::store;

pub fn read_at(file: &File, offset: u64, length: usize) -> CoreResult<Vec<u8>> {
    if length == 0 {
        return Ok(Vec::new());
    }
    let mut out = vec![0u8; length];
    let mut used = 0usize;
    while used < length {
        let got = {
            #[cfg(unix)]
            {
                use std::os::unix::fs::FileExt;
                file.read_at(&mut out[used..], offset + used as u64)
            }
            #[cfg(windows)]
            {
                use std::os::windows::fs::FileExt;
                file.seek_read(&mut out[used..], offset + used as u64)
            }
        }
        .map_err(|e| {
            ErrInfo::new(
                e.raw_os_error().unwrap_or(5),
                "native file operation failed",
            )
        })?;
        if got == 0 {
            break;
        }
        used += got;
    }
    out.truncate(used);
    Ok(out)
}

pub fn head_of(file: &File) -> CoreResult<core::Head> {
    let bytes = read_at(file, 0, core::HEAD_SIZE as usize)?;
    Ok(core::head(&bytes))
}

pub fn ring_bytes(file: &File, start: u64, length: u64) -> CoreResult<Vec<u8>> {
    ring_bytes_in(file, start, length, core::RING)
}

pub fn ring_bytes_in(file: &File, start: u64, length: u64, ring: u64) -> CoreResult<Vec<u8>> {
    if length == 0 {
        return Ok(Vec::new());
    }
    let mut out = Vec::with_capacity(length as usize);
    for slice in core::slices_in(start, length, ring) {
        let chunk = read_at(file, slice.at, slice.length as usize)?;
        out.extend_from_slice(&chunk);
    }
    Ok(out)
}

pub struct Seen {
    pub start: u64,
    pub omitted: u64,
    pub bytes: Vec<u8>,
    pub ended: bool,
}

fn rolling_look(file: &File, offset: u64, max: u64, ring: u64) -> CoreResult<Seen> {
    let first = head_of(file)?;
    let span = core::span(core::oldest_in(first.count, ring), first.count, offset, max);
    let bytes = ring_bytes_in(file, span.start, span.length, ring)?;
    let after = head_of(file)?;
    let length = bytes.len() as u64;
    let lost = core::overwritten_in(span.start, length, after.count, ring);
    let lost_usize = lost as usize;
    Ok(Seen {
        start: span.start + lost,
        omitted: span.omitted + lost,
        bytes: bytes[lost_usize.min(bytes.len())..].to_vec(),
        ended: core::ended(after.closed, span.start + length, after.count),
    })
}

fn plain_look(file: &File, offset: u64, max: u64, finished: bool) -> CoreResult<Seen> {
    let file_len = file
        .metadata()
        .map_err(|e| ErrInfo::new(e.raw_os_error().unwrap_or(5), "native file operation failed"))?
        .len();
    let count = file_len.min(core::RING);
    let span = core::span(0, count, offset, max);
    let bytes = if span.length == 0 {
        Vec::new()
    } else {
        read_at(file, span.start, span.length as usize)?
    };
    let end_pos = span.start + bytes.len() as u64;
    Ok(Seen {
        start: span.start,
        omitted: 0,
        bytes,
        ended: core::ended(finished, end_pos, count),
    })
}

pub struct Status {
    pub state: String,
    pub terminal: bool,
}

pub fn status(id: &str) -> CoreResult<Status> {
    let receipt = store::read_job_file(id, "receipt.json", jobs_core::SPOOL_LIMIT)?;
    if !receipt.is_empty() {
        return Ok(Status {
            state: jobs_core::receipt_state(&receipt),
            terminal: true,
        });
    }
    let ready = store::read_job_file(id, "ready", 16)?;
    if ready.is_empty() {
        return Ok(Status {
            state: "starting".to_string(),
            terminal: false,
        });
    }
    let alive = store::probe_lease(id)?;
    Ok(if alive {
        Status {
            state: "running".to_string(),
            terminal: false,
        }
    } else {
        Status {
            state: "failed".to_string(),
            terminal: true,
        }
    })
}

fn open_stream(id: &str, stream: &str) -> CoreResult<(File, bool)> {
    if let Ok(ring) = store::open_spool(id, &format!("{}.ring", stream), false) {
        return Ok((ring, true));
    }
    if let Ok(plain) = store::open_spool(id, &format!("{}.bin", stream), false) {
        return Ok((plain, false));
    }
    fail(22, "job has no output to read yet")
}

pub fn read(
    id: &str,
    stream: &str,
    offset: u64,
    max: u64,
    wait_ms: u64,
    encoded: bool,
) -> CoreResult<String> {
    store::store_attempt(false)?;
    let meta = store::read_job_file(id, "meta.json", jobs_core::META_LIMIT)?;
    let public_id = jobs_core::public_id(id, &meta);
    let ring_limit = jobs_core::meta_spool_limit(&meta);
    let (file, rolling) = open_stream(id, stream)?;

    let started = Instant::now();
    let mut fuel = wait_ms.saturating_add(2);
    let answer_look = loop {
        let finished = if rolling {
            false
        } else {
            status(id).map(|s| s.terminal).unwrap_or(false)
        };
        let look = if rolling {
            rolling_look(&file, offset, max, ring_limit)?
        } else {
            plain_look(&file, offset, max, finished)?
        };
        let kept = core::kept(&look.bytes, look.ended).to_vec();
        let elapsed = started.elapsed().as_millis() as u64;
        if core::answer_now(elapsed >= wait_ms || fuel == 0, !kept.is_empty(), look.ended) {
            break Seen {
                bytes: kept,
                ..look
            };
        }
        fuel -= 1;
        std::thread::sleep(Duration::from_millis(core::interval(elapsed)));
    };

    let stated = status(id)?;
    let eof = answer_look.ended || (stated.terminal && answer_look.bytes.is_empty());
    Ok(core::record(
        &core::ReadRecord {
            id: &public_id,
            stream,
            start: answer_look.start,
            omitted: answer_look.omitted,
            bytes: &answer_look.bytes,
            eof,
            state: &stated.state,
        },
        encoded,
    ))
}

pub fn queue_write(dir: &str, text: &str, close: bool) -> CoreResult<String> {
    store::store_attempt(true)?;
    let meta = store::read_job_file(dir, "meta.json", jobs_core::META_LIMIT)?;
    if !jobs_core::meta_interactive(&meta) {
        return fail(22, "job was not started with --input pipe");
    }
    let stated = status(dir)?;
    let id = jobs_core::public_id(dir, &meta);
    if stated.terminal {
        return if close {
            Ok(jobs_core::write_json(&id, 0, true))
        } else {
            fail(1, "job has finished")
        };
    }
    match store::enqueue(dir, text, close, jobs_core::QUEUE_MAX) {
        Ok(_) => Ok(if close {
            jobs_core::write_json(&id, 0, true)
        } else {
            jobs_core::write_json(&id, text.len(), false)
        }),
        Err(e) => {
            #[cfg(unix)]
            let (epipe, enospc) = (libc::EPIPE, libc::ENOSPC);
            #[cfg(windows)]
            let (epipe, enospc) = (32, 28);
            if e.code == epipe {
                if close {
                    Ok(jobs_core::write_json(&id, 0, true))
                } else {
                    fail(1, "job input is closed")
                }
            } else if e.code == enospc {
                fail(
                    1,
                    "job input queue is full: 1 MiB is waiting for the child to read it",
                )
            } else {
                Err(e)
            }
        }
    }
}
