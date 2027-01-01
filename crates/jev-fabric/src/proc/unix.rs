//! POSIX process-group supervisor (`src/proc/process.ts`), driven by `poll(2)`
//! and a self-pipe for `SIGINT`, `SIGTERM`, and `SIGCHLD`.

use std::ffi::CString;
use std::fs::File;
use std::os::unix::io::{FromRawFd, IntoRawFd};
use std::sync::atomic::{AtomicI32, AtomicUsize, Ordering};
use std::time::{Duration, Instant};

use jev_core::report::{Raw, CANCELLED, STDERR_CUT, STDOUT_CUT, TIMED_OUT};
use jev_core::result::{fail, CoreResult};

use crate::sys::{self, SysError};

use super::{SpoolWriter, Supervise, Tail, FAILED};

const ARGS_MAX: usize = 64;
const JOBS_MAX: usize = 32;
const ARG_BYTES_MAX: usize = 4096;
const TEXT_INPUT_MAX: usize = 131_072;
const BYTES_INPUT_MAX: usize = 67_108_864;
const LIMIT_MAX: usize = 16_777_220;
const CWD_MAX: usize = 4096;
const TIMEOUT_EXIT: i32 = 124;
const TERM_GRACE_MS: u64 = 500;
const DRAIN_GRACE_MS: u64 = 100;
const BACKSTOP_MS: u64 = 50;

static INTERRUPT: AtomicI32 = AtomicI32::new(0);
static RUNNING: AtomicUsize = AtomicUsize::new(0);
static WAKE_R: AtomicI32 = AtomicI32::new(-1);
static WAKE_W: AtomicI32 = AtomicI32::new(-1);

extern "C" fn on_signal(sig: libc::c_int) {
    if sig == libc::SIGINT || sig == libc::SIGTERM {
        INTERRUPT.store(sig, Ordering::SeqCst);
    }
    let w = WAKE_W.load(Ordering::Relaxed);
    if w >= 0 {
        let b: u8 = 1;
        unsafe {
            libc::write(w, &b as *const u8 as *const libc::c_void, 1);
        }
    }
}

pub fn install_signal_scope() {
    if WAKE_R.load(Ordering::Acquire) >= 0 {
        return;
    }
    if let Ok((r, w)) = sys::pipe_cloexec() {
        let _ = sys::set_nonblock(r);
        let _ = sys::set_nonblock(w);
        WAKE_W.store(w, Ordering::Release);
        WAKE_R.store(r, Ordering::Release);
    }
    unsafe {
        libc::signal(libc::SIGPIPE, libc::SIG_IGN);
        let mut sa: libc::sigaction = std::mem::zeroed();
        sa.sa_sigaction = on_signal as *const () as usize;
        libc::sigemptyset(&mut sa.sa_mask);
        sa.sa_flags = 0;
        libc::sigaction(libc::SIGINT, &sa, std::ptr::null_mut());
        libc::sigaction(libc::SIGTERM, &sa, std::ptr::null_mut());
        libc::sigaction(libc::SIGCHLD, &sa, std::ptr::null_mut());
    }
}

pub fn cancel_scope() {
    install_signal_scope();
    INTERRUPT.store(libc::SIGTERM, Ordering::SeqCst);
    let w = WAKE_W.load(Ordering::Relaxed);
    if w >= 0 {
        let b: u8 = 1;
        unsafe {
            libc::write(w, &b as *const u8 as *const libc::c_void, 1);
        }
    }
}

pub fn launchable() -> bool {
    INTERRUPT.load(Ordering::SeqCst) == 0
}

pub fn stdin_available() -> bool {
    unsafe { libc::fcntl(0, libc::F_GETFL) >= 0 }
}

pub fn create_pipe() -> CoreResult<(File, File)> {
    let (r, w) = sys::pipe_cloexec()
        .map_err(|e| jev_core::result::ErrInfo::new(e.0, "native pipe failed"))?;
    Ok(unsafe { (File::from_raw_fd(r), File::from_raw_fd(w)) })
}

fn drain_wake() {
    let r = WAKE_R.load(Ordering::Relaxed);
    if r < 0 {
        return;
    }
    let mut buf = [0u8; 64];
    loop {
        let rc = unsafe { libc::read(r, buf.as_mut_ptr() as *mut libc::c_void, buf.len()) };
        if rc <= 0 {
            break;
        }
    }
}

fn spawn_in_group(
    argv: &[String],
    env: Option<&[(String, String)]>,
    inherit_stdin: bool,
    in_r: libc::c_int,
    out_w: libc::c_int,
    err_w: libc::c_int,
    cwd: &str,
    session: bool,
) -> Result<libc::pid_t, SysError> {
    let c_args: Vec<CString> = argv
        .iter()
        .map(|a| sys::cstring(a))
        .collect::<Result<_, _>>()?;
    let mut arg_ptrs: Vec<*const libc::c_char> = c_args.iter().map(|s| s.as_ptr()).collect();
    arg_ptrs.push(std::ptr::null());
    let c_cwd = if cwd.is_empty() {
        None
    } else {
        Some(sys::cstring(cwd)?)
    };

    // Prepare explicit envp if caller supplied a custom environment.
    let c_envs: Option<Vec<CString>> = match env {
        Some(pairs) => Some(
            pairs
                .iter()
                .map(|(k, v)| sys::cstring(&format!("{}={}", k, v)))
                .collect::<Result<Vec<_>, _>>()?,
        ),
        None => None,
    };
    let env_ptrs: Option<Vec<*const libc::c_char>> = c_envs.as_ref().map(|vec| {
        let mut p: Vec<*const libc::c_char> = vec.iter().map(|s| s.as_ptr()).collect();
        p.push(std::ptr::null());
        p
    });

    // When custom env is set, resolve PATH from it if argv[0] has no '/'.
    let resolved_prog: Option<CString> = if let Some(pairs) = env {
        if !argv[0].contains('/') {
            let path_val = pairs
                .iter()
                .find(|(k, _)| k == "PATH")
                .map(|(_, v)| v.as_str())
                .unwrap_or("");
            let mut found = None;
            for dir in path_val.split(':') {
                if dir.is_empty() {
                    continue;
                }
                let candidate = format!("{}/{}", dir, argv[0]);
                if let Ok(cs) = sys::cstring(&candidate) {
                    if unsafe { libc::access(cs.as_ptr(), libc::X_OK) } == 0 {
                        found = Some(cs);
                        break;
                    }
                }
            }
            if found.is_none() {
                return Err(SysError(libc::ENOENT));
            }
            found
        } else {
            Some(c_args[0].clone())
        }
    } else {
        None
    };

    let (err_pipe_r, err_pipe_w) = sys::pipe_cloexec()?;

    let pid = unsafe { libc::fork() };
    if pid < 0 {
        let e = SysError::last();
        sys::close_quietly(err_pipe_r);
        sys::close_quietly(err_pipe_w);
        return Err(e);
    }

    if pid == 0 {
        unsafe {
            libc::close(err_pipe_r);
            if session {
                if libc::setsid() < 0 {
                    libc::setpgid(0, 0);
                }
            } else {
                libc::setpgid(0, 0);
            }

            let mut empty: libc::sigset_t = std::mem::zeroed();
            libc::sigemptyset(&mut empty);
            libc::sigprocmask(libc::SIG_SETMASK, &empty, std::ptr::null_mut());
            libc::signal(libc::SIGINT, libc::SIG_DFL);
            libc::signal(libc::SIGTERM, libc::SIG_DFL);
            libc::signal(libc::SIGPIPE, libc::SIG_DFL);
            libc::signal(libc::SIGCHLD, libc::SIG_DFL);

            if !inherit_stdin && in_r >= 0 && in_r != 0 {
                libc::dup2(in_r, 0);
            }
            if out_w != 1 {
                libc::dup2(out_w, 1);
            }
            if err_w != 2 {
                libc::dup2(err_w, 2);
            }
            if !inherit_stdin && in_r > 2 {
                libc::close(in_r);
            }
            if out_w > 2 {
                libc::close(out_w);
            }
            if err_w > 2 {
                libc::close(err_w);
            }

            if let Some(ref dir) = c_cwd {
                if libc::chdir(dir.as_ptr()) != 0 {
                    let e = SysError::last().0.to_ne_bytes();
                    libc::write(err_pipe_w, e.as_ptr() as *const libc::c_void, 4);
                    libc::_exit(127);
                }
            }

            if let (Some(ref prog), Some(ref ep)) = (resolved_prog, env_ptrs) {
                libc::execve(prog.as_ptr(), arg_ptrs.as_ptr(), ep.as_ptr());
            } else {
                libc::execvp(arg_ptrs[0], arg_ptrs.as_ptr());
            }
            let e = SysError::last().0.to_ne_bytes();
            libc::write(err_pipe_w, e.as_ptr() as *const libc::c_void, 4);
            libc::_exit(127);
        }
    }

    if !session {
        unsafe {
            libc::setpgid(pid, pid);
        }
    }
    sys::close_quietly(err_pipe_w);

    let mut err_buf = [0u8; 4];
    let mut got = 0usize;
    while got < 4 {
        let rc = unsafe {
            libc::read(
                err_pipe_r,
                err_buf[got..].as_mut_ptr() as *mut libc::c_void,
                4 - got,
            )
        };
        if rc < 0 {
            if SysError::last().0 == libc::EINTR {
                continue;
            }
            break;
        }
        if rc == 0 {
            break;
        }
        got += rc as usize;
    }
    sys::close_quietly(err_pipe_r);

    if got == 4 {
        let child_errno = i32::from_ne_bytes(err_buf);
        let _ = sys::waitpid(pid, true);
        return Err(SysError(child_errno));
    }

    Ok(pid)
}

fn validate_request(s: &Supervise<'_>) -> bool {
    let input_max = if s.bytes_input {
        BYTES_INPUT_MAX
    } else {
        TEXT_INPUT_MAX
    };
    if s.cwd.len() > CWD_MAX
        || s.cwd.as_bytes().contains(&0)
        || (!s.cwd.is_empty() && !s.cwd.starts_with('/'))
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
    if s.stdin_file.is_some() && s.inherit_stdin {
        return false;
    }
    (1..=s.timeout_max).contains(&s.timeout_ms)
}

struct RunningGuard;
impl Drop for RunningGuard {
    fn drop(&mut self) {
        RUNNING.fetch_sub(1, Ordering::SeqCst);
    }
}

pub fn supervise_bytes(mut s: Supervise<'_>) -> CoreResult<Raw<Vec<u8>>> {
    install_signal_scope();
    let (log_out, log_err) = match s.logs.take() {
        Some((o, e)) => (Some(o), Some(e)),
        None => (None, None),
    };
    let mut out_spool = SpoolWriter::new_with_ring(log_out, s.rolling, s.ring_bytes);
    let mut err_spool = SpoolWriter::new_with_ring(log_err, s.rolling, s.ring_bytes);

    if !validate_request(&s) {
        out_spool.finish();
        err_spool.finish();
        return fail(libc::EINVAL, FAILED);
    }
    if RUNNING.fetch_add(1, Ordering::SeqCst) >= JOBS_MAX {
        RUNNING.fetch_sub(1, Ordering::SeqCst);
        out_spool.finish();
        err_spool.finish();
        return fail(libc::EAGAIN, FAILED);
    }
    let _guard = RunningGuard;

    if INTERRUPT.load(Ordering::SeqCst) != 0 {
        out_spool.finish();
        err_spool.finish();
        return fail(libc::EINTR, FAILED);
    }

    if s.rolling {
        out_spool.write_head(0);
        err_spool.write_head(0);
        if let Some(e) = out_spool.error.or(err_spool.error) {
            out_spool.finish();
            err_spool.finish();
            return fail(e, FAILED);
        }
    }

    let (mut in_r, mut in_w) = if let Some(stdin_file) = s.stdin_file.take() {
        (stdin_file.into_raw_fd(), -1)
    } else if s.inherit_stdin {
        (-1, -1)
    } else {
        match sys::pipe_cloexec() {
            Ok(p) => p,
            Err(e) => {
                out_spool.finish();
                err_spool.finish();
                return fail(e.0, FAILED);
            }
        }
    };
    let (mut out_r, out_w) = match sys::pipe_cloexec() {
        Ok(p) => p,
        Err(e) => {
            sys::close_quietly(in_r);
            sys::close_quietly(in_w);
            out_spool.finish();
            err_spool.finish();
            return fail(e.0, FAILED);
        }
    };
    let (mut err_r, err_w) = match sys::pipe_cloexec() {
        Ok(p) => p,
        Err(e) => {
            sys::close_quietly(in_r);
            sys::close_quietly(in_w);
            sys::close_quietly(out_r);
            sys::close_quietly(out_w);
            out_spool.finish();
            err_spool.finish();
            return fail(e.0, FAILED);
        }
    };

    let pid = match spawn_in_group(
        s.argv,
        s.env.as_deref(),
        s.inherit_stdin,
        in_r,
        out_w,
        err_w,
        s.cwd,
        s.session,
    ) {
        Ok(p) => p,
        Err(e) => {
            sys::close_quietly(in_r);
            sys::close_quietly(in_w);
            sys::close_quietly(out_r);
            sys::close_quietly(out_w);
            sys::close_quietly(err_r);
            sys::close_quietly(err_w);
            out_spool.finish();
            err_spool.finish();
            return fail(e.0, FAILED);
        }
    };

    if let Some(on_spawn) = s.on_spawn.take() {
        on_spawn(pid as u32);
    }

    sys::close_quietly(in_r);
    in_r = -1;
    let _ = in_r;
    sys::close_quietly(out_w);
    sys::close_quietly(err_w);

    if in_w >= 0 {
        if s.input.is_empty() {
            sys::close_quietly(in_w);
            in_w = -1;
        } else if let Err(e) = sys::set_nonblock(in_w) {
            sys::kill_group(pid, libc::SIGKILL);
            let _ = sys::waitpid(pid, true);
            sys::close_quietly(in_w);
            sys::close_quietly(out_r);
            sys::close_quietly(err_r);
            out_spool.finish();
            err_spool.finish();
            return fail(e.0, FAILED);
        }
    }
    let _ = sys::set_nonblock(out_r);
    let _ = sys::set_nonblock(err_r);

    let mut out_tail = Tail::new(s.limit);
    let mut err_tail = Tail::new(s.limit);
    let mut flags: u32 = 0;
    let mut code: i32 = 0;
    let mut status: libc::c_int = 0;
    let mut reaped = false;
    let mut sent = 0usize;

    let deadline = Instant::now() + Duration::from_millis(s.timeout_ms);
    let mut term_at: Option<Instant> = None;
    let mut exited_at: Option<Instant> = None;

    let wake_r = WAKE_R.load(Ordering::Relaxed);
    let mut read_buf = [0u8; 16384];

    while !reaped || out_r >= 0 || err_r >= 0 {
        drain_wake();
        let now = Instant::now();

        let sig = INTERRUPT.load(Ordering::SeqCst);
        let aborted = s
            .cancel_flag
            .as_ref()
            .is_some_and(|f| f.load(Ordering::SeqCst));
        if !reaped && (sig != 0 || aborted) && (flags & CANCELLED) == 0 {
            flags |= CANCELLED;
            let report_sig = s
                .cancelled_as
                .unwrap_or(if sig != 0 { sig } else { libc::SIGTERM });
            code = 128 + report_sig;
            sys::kill_group(pid, libc::SIGTERM);
            term_at = Some(now);
        } else if let Some(t0) = term_at {
            if !reaped && now.duration_since(t0) >= Duration::from_millis(TERM_GRACE_MS) {
                sys::kill_group(pid, libc::SIGKILL);
                term_at = None;
            }
        }

        if !reaped && now >= deadline && (flags & (TIMED_OUT | CANCELLED)) == 0 {
            flags |= TIMED_OUT;
            code = TIMEOUT_EXIT;
            sys::kill_group(pid, libc::SIGKILL);
        }

        if !reaped {
            match sys::waitpid(pid, false) {
                Ok((wpid, st)) if wpid == pid => {
                    reaped = true;
                    status = st;
                    exited_at = Some(Instant::now());
                    sys::kill_group(pid, libc::SIGKILL);
                    if in_w >= 0 {
                        sys::close_quietly(in_w);
                        in_w = -1;
                    }
                }
                Ok(_) => {}
                Err(e) => {
                    sys::kill_group(pid, libc::SIGKILL);
                    sys::close_quietly(in_w);
                    sys::close_quietly(out_r);
                    sys::close_quietly(err_r);
                    out_spool.finish();
                    err_spool.finish();
                    return fail(e.0, FAILED);
                }
            }
        }

        if let Some(ex) = exited_at {
            if Instant::now().duration_since(ex) > Duration::from_millis(DRAIN_GRACE_MS) {
                if out_r >= 0 {
                    flags |= STDOUT_CUT;
                }
                if err_r >= 0 {
                    flags |= STDERR_CUT;
                }
                break;
            }
        }

        if let Some(e) = out_spool.error.or(err_spool.error) {
            sys::kill_group(pid, libc::SIGKILL);
            let _ = sys::waitpid(pid, true);
            sys::close_quietly(in_w);
            sys::close_quietly(out_r);
            sys::close_quietly(err_r);
            out_spool.finish();
            err_spool.finish();
            return fail(e, FAILED);
        }

        if reaped && out_r < 0 && err_r < 0 {
            break;
        }

        let mut poll_ms: i32 = BACKSTOP_MS as i32;
        let now2 = Instant::now();
        if !reaped {
            if (flags & (TIMED_OUT | CANCELLED)) == 0 {
                let rem = deadline.saturating_duration_since(now2).as_millis() as i32;
                poll_ms = poll_ms.min(rem);
            }
            if let Some(t0) = term_at {
                let rem = (t0 + Duration::from_millis(TERM_GRACE_MS))
                    .saturating_duration_since(now2)
                    .as_millis() as i32;
                poll_ms = poll_ms.min(rem);
            }
        } else if let Some(ex) = exited_at {
            let rem = (ex + Duration::from_millis(DRAIN_GRACE_MS + 1))
                .saturating_duration_since(now2)
                .as_millis() as i32;
            poll_ms = poll_ms.min(rem);
        }
        if poll_ms < 0 {
            poll_ms = 0;
        }

        let mut pfds = [
            libc::pollfd {
                fd: wake_r,
                events: libc::POLLIN,
                revents: 0,
            },
            libc::pollfd {
                fd: out_r,
                events: libc::POLLIN,
                revents: 0,
            },
            libc::pollfd {
                fd: err_r,
                events: libc::POLLIN,
                revents: 0,
            },
            libc::pollfd {
                fd: in_w,
                events: libc::POLLOUT,
                revents: 0,
            },
        ];
        let nfds = if in_w >= 0 { 4 } else { 3 };
        let rc = unsafe { libc::poll(pfds.as_mut_ptr(), nfds, poll_ms) };
        if rc < 0 && SysError::last().0 == libc::EINTR {
            continue;
        }

        if out_r >= 0 && (pfds[1].revents & (libc::POLLIN | libc::POLLHUP | libc::POLLERR)) != 0 {
            loop {
                let n = unsafe {
                    libc::read(
                        out_r,
                        read_buf.as_mut_ptr() as *mut libc::c_void,
                        read_buf.len(),
                    )
                };
                if n > 0 {
                    let chunk = &read_buf[..n as usize];
                    out_spool.write(chunk);
                    out_tail.push(chunk);
                    if out_tail.cut {
                        flags |= STDOUT_CUT;
                    }
                    if let Some(ref cb) = s.on_output {
                        cb();
                    }
                } else if n == 0 {
                    sys::close_quietly(out_r);
                    out_r = -1;
                    break;
                } else {
                    let e = SysError::last().0;
                    if e == libc::EAGAIN || e == libc::EWOULDBLOCK {
                        break;
                    }
                    if e == libc::EINTR {
                        continue;
                    }
                    sys::close_quietly(out_r);
                    out_r = -1;
                    break;
                }
            }
        }

        if err_r >= 0 && (pfds[2].revents & (libc::POLLIN | libc::POLLHUP | libc::POLLERR)) != 0 {
            loop {
                let n = unsafe {
                    libc::read(
                        err_r,
                        read_buf.as_mut_ptr() as *mut libc::c_void,
                        read_buf.len(),
                    )
                };
                if n > 0 {
                    let chunk = &read_buf[..n as usize];
                    err_spool.write(chunk);
                    err_tail.push(chunk);
                    if err_tail.cut {
                        flags |= STDERR_CUT;
                    }
                    if let Some(ref cb) = s.on_output {
                        cb();
                    }
                } else if n == 0 {
                    sys::close_quietly(err_r);
                    err_r = -1;
                    break;
                } else {
                    let e = SysError::last().0;
                    if e == libc::EAGAIN || e == libc::EWOULDBLOCK {
                        break;
                    }
                    if e == libc::EINTR {
                        continue;
                    }
                    sys::close_quietly(err_r);
                    err_r = -1;
                    break;
                }
            }
        }

        if in_w >= 0 && (pfds[3].revents & (libc::POLLOUT | libc::POLLERR | libc::POLLHUP)) != 0 {
            let n = unsafe {
                libc::write(
                    in_w,
                    s.input[sent..].as_ptr() as *const libc::c_void,
                    s.input.len() - sent,
                )
            };
            if n > 0 {
                sent += n as usize;
                if sent >= s.input.len() {
                    sys::close_quietly(in_w);
                    in_w = -1;
                }
            } else if n < 0 {
                let e = SysError::last().0;
                if e != libc::EAGAIN && e != libc::EWOULDBLOCK && e != libc::EINTR {
                    sys::close_quietly(in_w);
                    in_w = -1;
                }
            }
        }
    }

    sys::close_quietly(in_w);
    sys::close_quietly(out_r);
    sys::close_quietly(err_r);
    out_spool.finish();
    err_spool.finish();

    if (flags & (TIMED_OUT | CANCELLED)) == 0 {
        code = sys::exit_code(status);
    }

    Ok(Raw {
        code,
        flags,
        stdout: out_tail.into_bytes(),
        stderr: err_tail.into_bytes(),
    })
}
