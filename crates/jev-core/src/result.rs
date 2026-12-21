use alloc::format;
use alloc::string::String;

/// Recoverable policy/driver error carrying the exact CLI exit status.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ErrInfo {
    pub code: i32,
    pub message: String,
}

impl ErrInfo {
    pub fn new(code: i32, message: impl Into<String>) -> Self {
        Self {
            code,
            message: message.into(),
        }
    }
}

pub type CoreResult<T> = core::result::Result<T, ErrInfo>;

pub fn fail<T>(code: i32, message: impl Into<String>) -> CoreResult<T> {
    Err(ErrInfo::new(code, message))
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Died {
    pub stderr: String,
    pub exit: i32,
}

/// Maps an error to stderr text and exit status (matching 0.8.1 / 0.10.4 `died`).
pub fn died(e: &ErrInfo) -> Died {
    if (0..=255).contains(&e.code) {
        Died {
            stderr: format!("{}\n", e.message),
            exit: e.code,
        }
    } else {
        Died {
            stderr: format!("{}\nbend: exit code must be in 0..255\n", e.message),
            exit: 1,
        }
    }
}
