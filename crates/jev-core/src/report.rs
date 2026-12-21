use alloc::format;
use alloc::string::String;

use crate::print::{boolean, quote};

pub const TIMED_OUT: u32 = 1;
pub const STDOUT_CUT: u32 = 2;
pub const STDERR_CUT: u32 = 4;
pub const CANCELLED: u32 = 8;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Raw<T = String> {
    pub code: i32,
    pub flags: u32,
    pub stdout: T,
    pub stderr: T,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Report {
    pub code: i32,
    pub timed_out: bool,
    pub cancelled: bool,
    pub stdout_cut: bool,
    pub stderr_cut: bool,
    pub stdout: String,
    pub stderr: String,
}

pub fn decode(raw: Raw<String>) -> Report {
    Report {
        code: raw.code,
        timed_out: (raw.flags & TIMED_OUT) != 0,
        cancelled: (raw.flags & CANCELLED) != 0,
        stdout_cut: (raw.flags & STDOUT_CUT) != 0,
        stderr_cut: (raw.flags & STDERR_CUT) != 0,
        stdout: raw.stdout,
        stderr: raw.stderr,
    }
}

pub const fn state(code: i32, timed_out: bool, cancelled: bool) -> &'static str {
    if timed_out {
        "timed_out"
    } else if cancelled {
        "cancelled"
    } else if code == 0 {
        "exited"
    } else {
        "failed"
    }
}

pub fn show(r: &Report) -> String {
    format!(
        "{{\"schemaVersion\":1,\"state\":{},\"exitCode\":{},\"timedOut\":{},\"cancelled\":{},\"stdout\":{},\"stderr\":{},\"truncated\":{{\"stdout\":{},\"stderr\":{}}}}}",
        quote(state(r.code, r.timed_out, r.cancelled)),
        r.code,
        boolean(r.timed_out),
        boolean(r.cancelled),
        quote(&r.stdout),
        quote(&r.stderr),
        boolean(r.stdout_cut),
        boolean(r.stderr_cut),
    )
}
