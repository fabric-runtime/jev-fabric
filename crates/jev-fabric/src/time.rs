use jev_core::result::CoreResult;
use jev_core::time as policy;

pub const MAX_TIMEOUT: u64 = 3_600_000;

fn env_var(name: &str) -> String {
    std::env::var(name).unwrap_or_default()
}

pub fn setting(name: &str, fallback: u64, max: u64) -> CoreResult<u64> {
    policy::config(&env_var(name), fallback, max)
}

pub fn work() -> CoreResult<u64> {
    setting("JEV_FABRIC_TIMEOUT_MS", policy::WORK_DEFAULT, MAX_TIMEOUT)
}

pub fn jev() -> CoreResult<u64> {
    setting("JEV_FABRIC_JEV_TIMEOUT_MS", policy::JEV_DEFAULT, MAX_TIMEOUT)
}

pub fn wait() -> CoreResult<u64> {
    setting("JEV_FABRIC_WAIT_MS", policy::WAIT_DEFAULT, MAX_TIMEOUT)
}

pub fn watch() -> CoreResult<u64> {
    setting("JEV_FABRIC_WATCH_MS", policy::WATCH_DEFAULT, 300_000)
}
