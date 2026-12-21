//! Windows process-tree supervisor using Job Objects
//! (`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` + `TerminateJobObject`), `PATHEXT`
//! resolution, bounded 32 KiB tail readers, and `SetConsoleCtrlHandler`.

use std::io::{Read, Write};
use std::os::windows::io::AsRawHandle;
use std::os::windows::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicBool, AtomicI32, Ordering};
use std::sync::{mpsc, Arc, Mutex};
use std::time::{Duration, Instant};

use jev_core::cli::is_absolute_cwd;
use jev_core::report::{decode, Raw, Report, CANCELLED, STDERR_CUT, STDOUT_CUT, TIMED_OUT};
use jev_core::result::{fail, CoreResult};

use windows_sys::Win32::Foundation::{CloseHandle, BOOL, HANDLE, WAIT_OBJECT_0};
use windows_sys::Win32::System::Console::{
    SetConsoleCtrlHandler, CTRL_BREAK_EVENT, CTRL_CLOSE_EVENT, CTRL_C_EVENT,
};
use windows_sys::Win32::System::JobObjects::{
    AssignProcessToJobObject, CreateJobObjectW, JobObjectExtendedLimitInformation,
    SetInformationJobObject, TerminateJobObject, JOBOBJECT_EXTENDED_LIMIT_INFORMATION,
    JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE,
};
use windows_sys::Win32::System::Threading::{
    WaitForSingleObject, CREATE_NEW_PROCESS_GROUP, CREATE_NO_WINDOW,
};

use super::{Tail, FAILED, TAIL, TIMEOUT_MAX_MS};

const ARGS_MAX: usize = 64;
const ARG_BYTES_MAX: usize = 4096;
const TEXT_INPUT_MAX: usize = 131_072;
const CWD_MAX: usize = 4096;
const TIMEOUT_EXIT: i32 = 124;
const DRAIN_GRACE_MS: u64 = 100;

const ENOENT: i32 = 2;
const EINTR: i32 = 4;
const EINVAL: i32 = 22;

static INTERRUPT: AtomicI32 = AtomicI32::new(0);
static HANDLER_INSTALLED: AtomicBool = AtomicBool::new(false);

unsafe extern "system" fn console_ctrl_handler(ctrl_type: u32) -> BOOL {
    match ctrl_type {
        CTRL_C_EVENT | CTRL_BREAK_EVENT | CTRL_CLOSE_EVENT => {
            INTERRUPT.store(2, Ordering::SeqCst);
            1
        }
        _ => 0,
    }
}

pub fn install_signal_scope() {
    if !HANDLER_INSTALLED.swap(true, Ordering::SeqCst) {
        unsafe {
            SetConsoleCtrlHandler(Some(console_ctrl_handler), 1);
        }
    }
}

struct JobHandle(HANDLE);

impl JobHandle {
    fn create() -> Option<Self> {
        let raw = unsafe { CreateJobObjectW(std::ptr::null(), std::ptr::null()) };
        if raw.is_null() {
            return None;
        }
        let mut info: JOBOBJECT_EXTENDED_LIMIT_INFORMATION = unsafe { std::mem::zeroed() };
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        let ok = unsafe {
            SetInformationJobObject(
                raw,
                JobObjectExtendedLimitInformation,
                (&info as *const JOBOBJECT_EXTENDED_LIMIT_INFORMATION).cast(),
                std::mem::size_of::<JOBOBJECT_EXTENDED_LIMIT_INFORMATION>() as u32,
            )
        };
        if ok == 0 {
            unsafe { CloseHandle(raw) };
            return None;
        }
        Some(Self(raw))
    }

    fn assign(&self, proc_handle: HANDLE) -> bool {
        unsafe { AssignProcessToJobObject(self.0, proc_handle) != 0 }
    }

    fn terminate(&self) {
        unsafe {
            TerminateJobObject(self.0, 1);
        }
    }
}

impl Drop for JobHandle {
    fn drop(&mut self) {
        if !self.0.is_null() {
            unsafe { CloseHandle(self.0) };
        }
    }
}

enum ResolvedProgram {
    Direct(PathBuf),
    CmdScript(PathBuf),
}

fn is_file(path: &Path) -> bool {
    std::fs::metadata(path).map(|m| m.is_file()).unwrap_or(false)
}

fn is_cmd_script(path: &Path) -> bool {
    path.extension()
        .and_then(|e| e.to_str())
        .map(|ext| ext.eq_ignore_ascii_case("cmd") || ext.eq_ignore_ascii_case("bat"))
        .unwrap_or(false)
}

fn pathext_list() -> Vec<String> {
    let raw = std::env::var("PATHEXT").unwrap_or_else(|_| ".COM;.EXE;.BAT;.CMD".to_string());
    let mut exts: Vec<String> = raw
        .split(';')
        .filter(|s| !s.is_empty())
        .map(|s| {
            if s.starts_with('.') {
                s.to_string()
            } else {
                format!(".{s}")
            }
        })
        .collect();
    if exts.is_empty() {
        exts.extend([
            ".COM".to_string(),
            ".EXE".to_string(),
            ".BAT".to_string(),
            ".CMD".to_string(),
        ]);
    }
    exts
}

fn resolve_candidate(base: &Path, exts: &[String]) -> Option<ResolvedProgram> {
    if base.extension().is_some() && is_file(base) {
        return Some(if is_cmd_script(base) {
            ResolvedProgram::CmdScript(base.to_path_buf())
        } else {
            ResolvedProgram::Direct(base.to_path_buf())
        });
    }
    for ext in exts {
        let mut os = base.as_os_str().to_os_string();
        os.push(ext);
        let candidate = PathBuf::from(os);
        if is_file(&candidate) {
            return Some(if is_cmd_script(&candidate) {
                ResolvedProgram::CmdScript(candidate)
            } else {
                ResolvedProgram::Direct(candidate)
            });
        }
    }
    if is_file(base) {
        return Some(ResolvedProgram::Direct(base.to_path_buf()));
    }
    None
}

fn resolve_program(program: &str, cwd: &Path) -> Option<ResolvedProgram> {
    if program.is_empty() {
        return None;
    }
    let exts = pathext_list();
    if program.contains('/') || program.contains('\\') {
        let p = Path::new(program);
        let full = if p.is_absolute() {
            p.to_path_buf()
        } else {
            cwd.join(p)
        };
        return resolve_candidate(&full, &exts);
    }
    let path_val = std::env::var_os("PATH")?;
    for dir in std::env::split_paths(&path_val) {
        if dir.as_os_str().is_empty() {
            continue;
        }
        if let Some(found) = resolve_candidate(&dir.join(program), &exts) {
            return Some(found);
        }
    }
    None
}

fn quote_cmd_arg(arg: &str) -> String {
    if !arg.is_empty()
        && !arg.bytes().any(|b| {
            matches!(
                b,
                b' ' | b'\t' | b'"' | b'&' | b'|' | b'<' | b'>' | b'^' | b'(' | b')' | b'%'
            )
        })
    {
        return arg.to_string();
    }
    let mut out = String::with_capacity(arg.len() + 2);
    out.push('"');
    for ch in arg.chars() {
        if ch == '"' {
            out.push_str("\"\"");
        } else {
            out.push(ch);
        }
    }
    out.push('"');
    out
}

fn validate_request(argv: &[String], input: &[u8], timeout_ms: u64, cwd: &str) -> bool {
    if cwd.len() > CWD_MAX || cwd.as_bytes().contains(&0) || (!cwd.is_empty() && !is_absolute_cwd(cwd)) {
        return false;
    }
    if argv.is_empty() || argv.len() > ARGS_MAX || argv[0].is_empty() {
        return false;
    }
    if argv
        .iter()
        .any(|a| a.as_bytes().contains(&0) || a.len() > ARG_BYTES_MAX)
    {
        return false;
    }
    if input.len() > TEXT_INPUT_MAX {
        return false;
    }
    (1..=TIMEOUT_MAX_MS).contains(&timeout_ms)
}

fn spawn_reader<R: Read + Send + 'static>(
    mut reader: R,
    tail: Arc<Mutex<Tail>>,
    done: mpsc::Sender<()>,
) {
    std::thread::spawn(move || {
        let mut buf = [0u8; 16384];
        loop {
            match reader.read(&mut buf) {
                Ok(0) => break,
                Ok(n) => {
                    let mut guard = tail.lock().unwrap_or_else(|e| e.into_inner());
                    guard.push(&buf[..n]);
                }
                Err(_) => break,
            }
        }
        let _ = done.send(());
    });
}

pub fn run_in(
    argv: &[String],
    input: &str,
    timeout_ms: u64,
    inherit_stdin: bool,
    cwd: &str,
) -> CoreResult<Report> {
    install_signal_scope();
    let input_bytes = input.as_bytes();
    if !validate_request(argv, input_bytes, timeout_ms, cwd) {
        return fail(EINVAL, FAILED);
    }
    if INTERRUPT.load(Ordering::SeqCst) != 0 {
        return fail(EINTR, FAILED);
    }

    let work_dir = if cwd.is_empty() {
        std::env::current_dir().unwrap_or_else(|_| PathBuf::from("."))
    } else {
        PathBuf::from(cwd)
    };
    let Some(resolved) = resolve_program(&argv[0], &work_dir) else {
        return fail(ENOENT, FAILED);
    };

    let mut cmd = match resolved {
        ResolvedProgram::Direct(path) => {
            let mut c = Command::new(path);
            c.args(&argv[1..]);
            c
        }
        ResolvedProgram::CmdScript(path) => {
            let comspec = std::env::var_os("COMSPEC")
                .map(PathBuf::from)
                .unwrap_or_else(|| PathBuf::from("cmd.exe"));
            let mut line = quote_cmd_arg(&path.to_string_lossy());
            for arg in &argv[1..] {
                line.push(' ');
                line.push_str(&quote_cmd_arg(arg));
            }
            let mut c = Command::new(comspec);
            c.raw_arg("/d /s /c");
            c.raw_arg(format!("\"{line}\""));
            c
        }
    };

    if !cwd.is_empty() {
        cmd.current_dir(cwd);
    }
    cmd.stdin(if inherit_stdin {
        Stdio::inherit()
    } else if input_bytes.is_empty() {
        Stdio::null()
    } else {
        Stdio::piped()
    });
    cmd.stdout(Stdio::piped());
    cmd.stderr(Stdio::piped());
    cmd.creation_flags(CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP);

    let job = JobHandle::create();
    let mut child = match cmd.spawn() {
        Ok(c) => c,
        Err(e) => {
            let code = match e.kind() {
                std::io::ErrorKind::NotFound => ENOENT,
                _ => e.raw_os_error().unwrap_or(1),
            };
            return fail(code, FAILED);
        }
    };
    let job = job.and_then(|j| {
        if j.assign(child.as_raw_handle() as HANDLE) {
            Some(j)
        } else {
            None
        }
    });

    if let Some(mut stdin_pipe) = child.stdin.take() {
        let owned = input_bytes.to_vec();
        std::thread::spawn(move || {
            let _ = stdin_pipe.write_all(&owned);
        });
    }

    let out_tail = Arc::new(Mutex::new(Tail::new(TAIL)));
    let err_tail = Arc::new(Mutex::new(Tail::new(TAIL)));
    let (out_tx, out_rx) = mpsc::channel();
    let (err_tx, err_rx) = mpsc::channel();
    if let Some(stdout) = child.stdout.take() {
        spawn_reader(stdout, Arc::clone(&out_tail), out_tx);
    } else {
        let _ = out_tx.send(());
    }
    if let Some(stderr) = child.stderr.take() {
        spawn_reader(stderr, Arc::clone(&err_tail), err_tx);
    } else {
        let _ = err_tx.send(());
    }

    let deadline = Instant::now() + Duration::from_millis(timeout_ms);
    let mut flags: u32 = 0;
    let mut code: i32 = 0;
    let mut exited = false;

    while !exited {
        let sig = INTERRUPT.load(Ordering::SeqCst);
        if sig != 0 && (flags & CANCELLED) == 0 {
            flags |= CANCELLED;
            code = 128 + sig;
            if let Some(ref j) = job {
                j.terminate();
            } else {
                let _ = child.kill();
            }
            let _ = child.wait();
            exited = true;
            break;
        }
        let now = Instant::now();
        if now >= deadline && (flags & (TIMED_OUT | CANCELLED)) == 0 {
            flags |= TIMED_OUT;
            code = TIMEOUT_EXIT;
            if let Some(ref j) = job {
                j.terminate();
            } else {
                let _ = child.kill();
            }
            let _ = child.wait();
            exited = true;
            break;
        }

        let rem_ms = deadline
            .saturating_duration_since(now)
            .as_millis()
            .min(25) as u32;
        let wait_rc = unsafe { WaitForSingleObject(child.as_raw_handle() as HANDLE, rem_ms) };
        if wait_rc == WAIT_OBJECT_0 {
            if let Ok(status) = child.wait() {
                code = status.code().unwrap_or(1);
            } else {
                code = 1;
            }
            if let Some(ref j) = job {
                j.terminate();
            }
            exited = true;
        }
    }

    // Drain stdout/stderr up to 100 ms post-exit (matching Unix DRAIN_GRACE_MS).
    let drain_deadline = Instant::now() + Duration::from_millis(DRAIN_GRACE_MS);
    let out_done = out_rx
        .recv_timeout(drain_deadline.saturating_duration_since(Instant::now()))
        .is_ok();
    let err_done = err_rx
        .recv_timeout(drain_deadline.saturating_duration_since(Instant::now()))
        .is_ok();

    let (stdout_bytes, out_cut) = {
        let mut g = out_tail.lock().unwrap_or_else(|e| e.into_inner());
        let cut = g.cut || !out_done;
        let taken = std::mem::replace(&mut *g, Tail::new(TAIL));
        (taken.into_bytes(), cut)
    };
    let (stderr_bytes, err_cut) = {
        let mut g = err_tail.lock().unwrap_or_else(|e| e.into_inner());
        let cut = g.cut || !err_done;
        let taken = std::mem::replace(&mut *g, Tail::new(TAIL));
        (taken.into_bytes(), cut)
    };
    if out_cut {
        flags |= STDOUT_CUT;
    }
    if err_cut {
        flags |= STDERR_CUT;
    }

    let stdout = String::from_utf8_lossy(&stdout_bytes).into_owned();
    let stderr = String::from_utf8_lossy(&stderr_bytes).into_owned();
    Ok(decode(Raw {
        code,
        flags,
        stdout,
        stderr,
    }))
}
