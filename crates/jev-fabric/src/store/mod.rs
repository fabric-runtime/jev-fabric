//! Cross-platform private storage root and job files (`src/store/host.ts`).

#[cfg(unix)]
mod unix;
#[cfg(windows)]
mod win;

#[cfg(unix)]
pub use unix::*;
#[cfg(windows)]
pub use win::*;

use std::time::{SystemTime, UNIX_EPOCH};

pub fn clock_ms() -> String {
    let ms = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis())
        .unwrap_or(0);
    ms.to_string()
}

pub fn self_path() -> jev_core::result::CoreResult<String> {
    let exe = std::env::current_exe()
        .and_then(|p| std::fs::canonicalize(p))
        .map_err(|_| jev_core::result::ErrInfo::new(5, FAILED))?;
    Ok(exe.to_string_lossy().into_owned())
}
