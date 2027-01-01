//! Cross-platform process-tree supervisor (`src/proc/process.ts`).

#[cfg(unix)]
mod unix;
#[cfg(windows)]
mod win;

#[cfg(unix)]
pub use unix::{cancel_scope, create_pipe, install_signal_scope, launchable, stdin_available, supervise_bytes};
#[cfg(windows)]
pub use win::{cancel_scope, create_pipe, install_signal_scope, launchable, stdin_available, supervise_bytes};

use std::fs::File;
use std::sync::atomic::AtomicBool;
use std::sync::Arc;

use jev_core::report::{decode, Raw, Report};
use jev_core::result::CoreResult;

pub const TAIL: usize = 32_768;
pub const SPOOL_LIMIT: usize = 1_048_576;
pub const RING: u64 = 1_048_576;
pub const RING_HEAD: u64 = 16;
pub const TIMEOUT_MAX_MS: u64 = 3_600_000;
pub const JOB_TIMEOUT_MAX_MS: u64 = 86_400_000;
pub const FAILED: &str = "native subprocess request failed";

pub struct Supervise<'a> {
    pub argv: &'a [String],
    pub input: &'a [u8],
    pub timeout_ms: u64,
    pub timeout_max: u64,
    pub inherit_stdin: bool,
    pub stdin_file: Option<File>,
    pub limit: usize,
    pub logs: Option<(File, File)>,
    pub rolling: bool,
    pub ring_bytes: u64,
    pub cwd: &'a str,
    pub cancel_flag: Option<Arc<AtomicBool>>,
    pub cancelled_as: Option<i32>,
    pub session: bool,
    pub on_output: Option<Arc<dyn Fn() + Send + Sync>>,
    pub on_spawn: Option<Box<dyn FnOnce(u32) + Send>>,
    pub env: Option<Vec<(String, String)>>,
    pub bytes_input: bool,
}

impl<'a> Supervise<'a> {
    pub fn simple(argv: &'a [String], timeout_ms: u64) -> Self {
        Self {
            argv,
            input: &[],
            timeout_ms,
            timeout_max: TIMEOUT_MAX_MS,
            inherit_stdin: false,
            stdin_file: None,
            limit: TAIL,
            logs: None,
            rolling: false,
            ring_bytes: RING,
            cwd: "",
            cancel_flag: None,
            cancelled_as: None,
            session: false,
            on_output: None,
            on_spawn: None,
            env: None,
            bytes_input: false,
        }
    }
}

pub fn run_in(
    argv: &[String],
    input: &str,
    timeout_ms: u64,
    inherit_stdin: bool,
    cwd: &str,
) -> CoreResult<Report> {
    let mut s = Supervise::simple(argv, timeout_ms);
    s.input = input.as_bytes();
    s.inherit_stdin = inherit_stdin;
    s.cwd = cwd;
    let raw = supervise_bytes(s)?;
    Ok(decode(Raw {
        code: raw.code,
        flags: raw.flags,
        stdout: String::from_utf8_lossy(&raw.stdout).into_owned(),
        stderr: String::from_utf8_lossy(&raw.stderr).into_owned(),
    }))
}

pub fn capture(
    argv: &[String],
    input: &[u8],
    timeout_ms: u64,
    limit: usize,
    env: Option<Vec<(String, String)>>,
    cancel_flag: Option<Arc<AtomicBool>>,
) -> CoreResult<Raw<Vec<u8>>> {
    let mut s = Supervise::simple(argv, timeout_ms);
    s.input = input;
    s.limit = limit;
    s.env = env;
    s.cancel_flag = cancel_flag;
    s.bytes_input = true;
    supervise_bytes(s)
}

pub(crate) struct Tail {
    limit: usize,
    buf: Vec<u8>,
    total: usize,
    pub(crate) cut: bool,
}

impl Tail {
    pub(crate) fn new(limit: usize) -> Self {
        Self {
            limit,
            buf: Vec::new(),
            total: 0,
            cut: false,
        }
    }

    pub(crate) fn push(&mut self, data: &[u8]) {
        if data.is_empty() {
            return;
        }
        if self.buf.is_empty() {
            self.buf.resize(self.limit, 0);
        }
        if self.total.saturating_add(data.len()) > self.limit {
            self.cut = true;
        }
        let mut i = 0;
        while i < data.len() {
            let at = self.total % self.limit;
            let n = (data.len() - i).min(self.limit - at);
            self.buf[at..at + n].copy_from_slice(&data[i..i + n]);
            i += n;
            self.total += n;
        }
    }

    pub(crate) fn into_bytes(self) -> Vec<u8> {
        if self.total == 0 {
            return Vec::new();
        }
        if self.total <= self.limit {
            return self.buf[..self.total].to_vec();
        }
        let at = self.total % self.limit;
        let mut out = Vec::with_capacity(self.limit);
        out.extend_from_slice(&self.buf[at..]);
        out.extend_from_slice(&self.buf[..at]);
        out
    }
}

pub(crate) fn write_file_at(file: &File, data: &[u8], offset: u64) -> std::io::Result<()> {
    #[cfg(unix)]
    {
        use std::os::unix::fs::FileExt;
        file.write_all_at(data, offset)
    }
    #[cfg(windows)]
    {
        use std::os::windows::fs::FileExt;
        let mut pos = 0;
        while pos < data.len() {
            let n = file.seek_write(&data[pos..], offset + pos as u64)?;
            if n == 0 {
                return Err(std::io::Error::new(
                    std::io::ErrorKind::WriteZero,
                    "short write",
                ));
            }
            pos += n;
        }
        Ok(())
    }
}

pub(crate) struct SpoolWriter {
    file: Option<File>,
    rolling: bool,
    ring_bytes: u64,
    pub(crate) logged: u64,
    pub(crate) error: Option<i32>,
}

impl SpoolWriter {
    pub(crate) fn new_with_ring(file: Option<File>, rolling: bool, ring_bytes: u64) -> Self {
        Self {
            file,
            rolling,
            ring_bytes: ring_bytes.clamp(RING, jev_core::spool::RING_MAX),
            logged: 0,
            error: None,
        }
    }

    pub(crate) fn write_head(&mut self, flags: u64) {
        let Some(ref f) = self.file else { return };
        let mut h = [0u8; 16];
        h[0..8].copy_from_slice(&self.logged.to_le_bytes());
        h[8..16].copy_from_slice(&flags.to_le_bytes());
        if let Err(e) = write_file_at(f, &h, 0) {
            self.error = Some(e.raw_os_error().unwrap_or(5));
        }
    }

    pub(crate) fn write(&mut self, data: &[u8]) {
        if self.file.is_none() || self.error.is_some() || data.is_empty() {
            return;
        }
        if self.rolling {
            let ring = self.ring_bytes;
            let mut i = 0;
            while i < data.len() {
                let at = self.logged % ring;
                let n = (data.len() - i).min((ring - at) as usize);
                let f = self.file.as_ref().unwrap();
                if let Err(e) = write_file_at(f, &data[i..i + n], RING_HEAD + at) {
                    self.error = Some(e.raw_os_error().unwrap_or(5));
                    return;
                }
                self.logged += n as u64;
                i += n;
            }
            self.write_head(0);
            return;
        }
        if self.logged >= SPOOL_LIMIT as u64 {
            return;
        }
        let room = (SPOOL_LIMIT as u64 - self.logged) as usize;
        let slice = &data[..data.len().min(room)];
        let f = self.file.as_ref().unwrap();
        if let Err(e) = write_file_at(f, slice, self.logged) {
            self.error = Some(e.raw_os_error().unwrap_or(5));
            return;
        }
        self.logged += slice.len() as u64;
    }

    pub(crate) fn finish(&mut self) {
        if self.rolling && self.file.is_some() {
            self.write_head(1);
        }
        self.file = None;
    }
}
