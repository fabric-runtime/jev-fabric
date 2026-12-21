//! Cross-platform private storage root and job files (`src/store/host.ts`).

#[cfg(unix)]
mod unix;
#[cfg(windows)]
mod win;

#[cfg(unix)]
pub use unix::*;
#[cfg(windows)]
pub use win::*;
