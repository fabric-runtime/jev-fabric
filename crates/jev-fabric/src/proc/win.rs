//! Windows process-tree supervisor using Job Objects
//! (`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` + `TerminateJobObject`), `PATHEXT`
//! resolution, bounded tail & spool readers, and `SetConsoleCtrlHandler`.

use std::fs::File;
use std::io::{Read, Write};
use std::os::windows::io::{AsRawHandle, FromRawHandle};
use std::os::windows::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicBool, AtomicI32, Ordering};
use std::sync::{mpsc, Arc, Mutex};
use std::time::{Duration, Instant};

use jev_core::cli::is_absolute_cwd;
use jev_core::report::{Raw, CANCELLED, STDERR_CUT, STDOUT_CUT, TIMED_OUT};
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
use windows_sys::Win32::System::Pipes::CreatePipe;
use windows_sys::Win32::System::Threading::{
    WaitForSingleObject, CREATE_NEW_PROCESS_GROUP, CREATE_NO_WINDOW,
};

use super::{SpoolWriter, Supervise, Tail, FAILED};

const ARGS_MAX: usize = 64;
const ARG_BYTES_MAX: usize = 4096;
const TEXT_INPUT_MAX: usize = 131_072;
const BYTES_INPUT_MAX: usize = 67_108_864;
const LIMIT_MAX: usize = 16_777_220;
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

pub fn cancel_scope() {
    install_signal_scope();
    INTERRUPT.store(15, Ordering::SeqCst);
}

pub fn launchable() -> bool {
    INTERRUPT.load(Ordering::SeqCst) == 0
}

pub fn stdin_available() -> bool {
    true
}

pub fn create_pipe() -> CoreResult<(File, File)> {
    let mut r: HANDLE = std::ptr::null_mut();
    let mut w: HANDLE = std::ptr::null_mut();
    let ok = unsafe { CreatePipe(&mut r, &mut w, std::ptr::null(), 0) };
    if ok == 0 {
        return fail(5, "native pipe failed");
    }
    Ok(unsafe { (File::from_raw_handle(r as _), File::from_raw_handle(w as _)) })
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

fn validate_request(s: &Supervise<'_>) -> bool {
    let input_max = if s.bytes_input {
        BYTES_INPUT_MAX
    } else {
        TEXT_INPUT_MAX
    };
    if s.cwd.len() > CWD_MAX
        || s.cwd.as_bytes().contains(&0)
        || (!s.cwd.is_empty() && !is_absolute_cwd(s.cwd))
    {
        return false;
    }
    if s.argv.is_empty() || s.argv.len() > ARGS_MAX || s.argv[0].is_empty() {
        return false;
    }
    if s.argv
        .iter()
        .any(|a| a.as_bytes().contains(&0) || a.len() > ARG_BYTES_MAX)
    {
        return false;
    }
    if s.input.len() > input_max {
        return false;
    }
    if s.limit < 1 || s.limit > LIMIT_MAX {
        return false;
    }
    (1..=s.timeout_max).contains(&s.timeout_ms)
}

fn spawn_reader<R: Read + Send + 'static>(
    mut reader: R,
    tail: Arc<Mutex<Tail>>,
    spool: Arc<Mutex<SpoolWriter>>,
    on_output: Option<Arc<dyn Fn() + Send + Sync>>,
    done: mpsc::Sender<()>,
) {
    std::thread::spawn(move || {
        let mut buf = [0u8; 16384];
        loop {
            match reader.read(&mut buf) {
                Ok(0) => break,
                Ok(n) => {
                    let chunk = &buf[..n];
                    {
                        let mut sp = spool.lock().unwrap_or_else(|e| e.into_inner());
                        sp.write(chunk);
                    }
                    {
                        let mut guard = tail.lock().unwrap_or_else(|e| e.into_inner());
                        guard.push(chunk);
                    }
                    if let Some(ref cb) = on_output {
                        cb();
                    }
                }
                Err(_) => break,
            }
        }
        let _ = done.send(());
    });
}

pub fn supervise_bytes(mut s: Supervise<'_>) -> CoreResult<Raw<Vec<u8>>> {
    install_signal_scope();
    let (log_out, log_err) = match s.logs.take() {
        Some((o, e)) => (Some(o), Some(e)),
        None => (None, None),
    };
    let out_spool = Arc::new(Mutex::new(SpoolWriter::new_with_ring(
        log_out,
        s.rolling,
        s.ring_bytes,
    )));
    let err_spool = Arc::new(Mutex::new(SpoolWriter::new_with_ring(
        log_err,
        s.rolling,
        s.ring_bytes,
    )));

    let finish_spools = || {
        out_spool.lock().unwrap_or_else(|e| e.into_inner()).finish();
        err_spool.lock().unwrap_or_else(|e| e.into_inner()).finish();
    };

    if !validate_request(&s) {
        finish_spools();
        return fail(EINVAL, FAILED);
    }
    if INTERRUPT.load(Ordering::SeqCst) != 0 {
        finish_spools();
        return fail(EINTR, FAILED);
    }

    if s.rolling {
        out_spool
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .write_head(0);
        err_spool
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .write_head(0);
    }

    let work_dir = if s.cwd.is_empty() {
        std::env::current_dir().unwrap_or_else(|_| PathBuf::from("."))
    } else {
        PathBuf::from(s.cwd)
    };
    let Some(resolved) = resolve_program(&s.argv[0], &work_dir) else {
        finish_spools();
        return fail(ENOENT, FAILED);
    };

    let mut cmd = match resolved {
        ResolvedProgram::Direct(path) => {
            let mut c = Command::new(path);
            c.args(&s.argv[1..]);
            c
        }
        ResolvedProgram::CmdScript(path) => {
            let comspec = std::env::var_os("COMSPEC")
                .map(PathBuf::from)
                .unwrap_or_else(|| PathBuf::from("cmd.exe"));
            let mut line = quote_cmd_arg(&path.to_string_lossy());
            for arg in &s.argv[1..] {
                line.push(' ');
                line.push_str(&quote_cmd_arg(arg));
            }
            let mut c = Command::new(comspec);
            c.raw_arg("/d /s /c");
            c.raw_arg(format!("\"{line}\""));
            c
        }
    };

    if !s.cwd.is_empty() {
        cmd.current_dir(s.cwd);
    }
    if let Some(ref pairs) = s.env {
        cmd.env_clear();
        for (k, v) in pairs {
            cmd.env(k, v);
        }
    }
    cmd.stdin(if let Some(f) = s.stdin_file.take() {
        Stdio::from(f)
    } else if s.inherit_stdin {
        Stdio::inherit()
    } else if s.input.is_empty() {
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
            finish_spools();
            let code = match e.kind() {
                std::io::ErrorKind::NotFound => ENOENT,
                _ => e.raw_os_error().unwrap_or(1),
            };
            return fail(code, FAILED);
        }
    };
    let pid = child.id();
    let job = job.and_then(|j| {
        if j.assign(child.as_raw_handle() as HANDLE) {
            Some(j)
        } else {
            None
        }
    });
    if let Some(on_spawn) = s.on_spawn.take() {
        on_spawn(pid);
    }

    if let Some(mut stdin_pipe) = child.stdin.take() {
        let owned = s.input.to_vec();
        std::thread::spawn(move || {
            let _ = stdin_pipe.write_all(&owned);
        });
    }

    let out_tail = Arc::new(Mutex::new(Tail::new(s.limit)));
    let err_tail = Arc::new(Mutex::new(Tail::new(s.limit)));
    let (out_tx, out_rx) = mpsc::channel();
    let (err_tx, err_rx) = mpsc::channel();
    if let Some(stdout) = child.stdout.take() {
        spawn_reader(
            stdout,
            Arc::clone(&out_tail),
            Arc::clone(&out_spool),
            s.on_output.clone(),
            out_tx,
        );
    } else {
        let _ = out_tx.send(());
    }
    if let Some(stderr) = child.stderr.take() {
        spawn_reader(
            stderr,
            Arc::clone(&err_tail),
            Arc::clone(&err_spool),
            s.on_output.clone(),
            err_tx,
        );
    } else {
        let _ = err_tx.send(());
    }

    let deadline = Instant::now() + Duration::from_millis(s.timeout_ms);
    let mut flags: u32 = 0;
    let mut code: i32 = 0;
    let mut exited = false;

    while !exited {
        let sig = INTERRUPT.load(Ordering::SeqCst);
        let aborted = s
            .cancel_flag
            .as_ref()
            .is_some_and(|f| f.load(Ordering::SeqCst));
        if (sig != 0 || aborted) && (flags & CANCELLED) == 0 {
            flags |= CANCELLED;
            let report_sig = s.cancelled_as.unwrap_or(if sig != 0 { sig } else { 15 });
            code = 128 + report_sig;
            if let Some(ref j) = job {
                j.terminate();
            } else {
                let _ = child.kill();
            }
            let _ = child.wait();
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

    let drain_deadline = Instant::now() + Duration::from_millis(DRAIN_GRACE_MS);
    let out_done = out_rx
        .recv_timeout(drain_deadline.saturating_duration_since(Instant::now()))
        .is_ok();
    let err_done = err_rx
        .recv_timeout(drain_deadline.saturating_duration_since(Instant::now()))
        .is_ok();

    finish_spools();

    let (stdout_bytes, out_cut) = {
        let mut g = out_tail.lock().unwrap_or_else(|e| e.into_inner());
        let cut = g.cut || !out_done;
        let taken = std::mem::replace(&mut *g, Tail::new(s.limit));
        (taken.into_bytes(), cut)
    };
    let (stderr_bytes, err_cut) = {
        let mut g = err_tail.lock().unwrap_or_else(|e| e.into_inner());
        let cut = g.cut || !err_done;
        let taken = std::mem::replace(&mut *g, Tail::new(s.limit));
        (taken.into_bytes(), cut)
    };
    if out_cut {
        flags |= STDOUT_CUT;
    }
    if err_cut {
        flags |= STDERR_CUT;
    }

    Ok(Raw {
        code,
        flags,
        stdout: stdout_bytes,
        stderr: stderr_bytes,
    })
}
