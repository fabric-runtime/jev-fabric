//! Cross-platform process-tree supervisor (`src/proc/process.ts`).

#[cfg(unix)]
mod unix;
#[cfg(windows)]
mod win;

#[cfg(unix)]
pub use unix::{install_signal_scope, run_in};
#[cfg(windows)]
pub use win::{install_signal_scope, run_in};

pub const TAIL: usize = 32_768;
pub const TIMEOUT_MAX_MS: u64 = 3_600_000;
pub const FAILED: &str = "native subprocess request failed";

#[cfg(windows)]
pub(crate) struct Tail {
    limit: usize,
    buf: Vec<u8>,
    total: usize,
    pub(crate) cut: bool,
}

#[cfg(windows)]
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
