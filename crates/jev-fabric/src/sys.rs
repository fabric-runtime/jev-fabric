//! Thin POSIX syscall boundary (`libc`), replacing `src/sys/libc.ts`.

use std::ffi::CString;
use std::io;
#[cfg(all(target_os = "linux", any(target_arch = "x86_64", target_arch = "aarch64")))]
use std::sync::atomic::{AtomicBool, Ordering};

#[derive(Debug, Clone, Copy)]
pub struct SysError(pub i32);

impl SysError {
    pub fn last() -> Self {
        Self(io::Error::last_os_error().raw_os_error().unwrap_or(libc::EIO))
    }
}

pub fn cstring(s: &str) -> Result<CString, SysError> {
    CString::new(s).map_err(|_| SysError(libc::EINVAL))
}

pub fn close_quietly(fd: libc::c_int) {
    if fd >= 0 {
        unsafe {
            libc::close(fd);
        }
    }
}

pub fn openat_or_errno(
    dir: libc::c_int,
    name: &str,
    flags: libc::c_int,
    mode: libc::c_uint,
) -> Result<libc::c_int, i32> {
    let cname = cstring(name).map_err(|e| e.0)?;
    loop {
        let rc = unsafe { libc::openat(dir, cname.as_ptr(), flags, mode) };
        if rc >= 0 {
            return Ok(rc);
        }
        let e = SysError::last().0;
        if e != libc::EINTR {
            return Err(e);
        }
    }
}

pub fn openat(
    dir: libc::c_int,
    name: &str,
    flags: libc::c_int,
    mode: libc::c_uint,
) -> Result<libc::c_int, SysError> {
    openat_or_errno(dir, name, flags, mode).map_err(SysError)
}

#[cfg(all(target_os = "linux", any(target_arch = "x86_64", target_arch = "aarch64")))]
static NO_OPENAT2: AtomicBool = AtomicBool::new(false);

/// Open a path rejecting symlinks in any component:
/// - macOS: `O_NOFOLLOW_ANY` (0x2000_0000)
/// - Linux (x86_64/aarch64): `openat2(2)` (`SYS_openat2 = 437`) with `RESOLVE_NO_SYMLINKS`
pub fn open_no_symlinks(
    dir: libc::c_int,
    path: &str,
    flags: libc::c_int,
) -> Result<libc::c_int, i32> {
    #[cfg(target_os = "macos")]
    {
        const O_NOFOLLOW_ANY: libc::c_int = 0x2000_0000;
        let mac_flags = (flags & !libc::O_NOFOLLOW) | O_NOFOLLOW_ANY;
        return openat_or_errno(dir, path, mac_flags, 0);
    }

    #[cfg(all(target_os = "linux", any(target_arch = "x86_64", target_arch = "aarch64")))]
    {
        if NO_OPENAT2.load(Ordering::Relaxed) {
            return Err(libc::ENOSYS);
        }
        #[repr(C)]
        struct OpenHow {
            flags: u64,
            mode: u64,
            resolve: u64,
        }
        const SYS_OPENAT2: libc::c_long = 437;
        const RESOLVE_NO_SYMLINKS: u64 = 0x04;
        let how = OpenHow {
            flags: flags as u64,
            mode: 0,
            resolve: RESOLVE_NO_SYMLINKS,
        };
        let cname = cstring(path).map_err(|e| e.0)?;
        loop {
            let rc = unsafe {
                libc::syscall(
                    SYS_OPENAT2,
                    dir,
                    cname.as_ptr(),
                    &how as *const OpenHow,
                    std::mem::size_of::<OpenHow>(),
                )
            };
            if rc >= 0 {
                return Ok(rc as libc::c_int);
            }
            let e = SysError::last().0;
            if e == libc::EINTR {
                continue;
            }
            if e == libc::ENOSYS || e == libc::EPERM {
                NO_OPENAT2.store(true, Ordering::Relaxed);
            }
            return Err(e);
        }
    }

    #[cfg(not(any(
        target_os = "macos",
        all(target_os = "linux", any(target_arch = "x86_64", target_arch = "aarch64"))
    )))]
    {
        let _ = (dir, path, flags);
        Err(libc::ENOSYS)
    }
}

pub fn mkdirat(dir: libc::c_int, name: &str, mode: libc::mode_t) -> Result<(), SysError> {
    let cname = cstring(name)?;
    let rc = unsafe { libc::mkdirat(dir, cname.as_ptr(), mode) };
    if rc < 0 {
        Err(SysError::last())
    } else {
        Ok(())
    }
}

pub fn unlinkat(dir: libc::c_int, name: &str, flags: libc::c_int) -> Result<(), SysError> {
    let cname = cstring(name)?;
    let rc = unsafe { libc::unlinkat(dir, cname.as_ptr(), flags) };
    if rc < 0 {
        Err(SysError::last())
    } else {
        Ok(())
    }
}

#[allow(dead_code)]
pub fn renameat(
    from: libc::c_int,
    a: &str,
    to: libc::c_int,
    b: &str,
) -> Result<(), SysError> {
    let ca = cstring(a)?;
    let cb = cstring(b)?;
    let rc = unsafe { libc::renameat(from, ca.as_ptr(), to, cb.as_ptr()) };
    if rc < 0 {
        Err(SysError::last())
    } else {
        Ok(())
    }
}

pub fn linkat(
    from: libc::c_int,
    a: &str,
    to: libc::c_int,
    b: &str,
) -> Result<(), SysError> {
    let ca = cstring(a)?;
    let cb = cstring(b)?;
    let rc = unsafe { libc::linkat(from, ca.as_ptr(), to, cb.as_ptr(), 0) };
    if rc < 0 {
        Err(SysError::last())
    } else {
        Ok(())
    }
}

pub fn flock(fd: libc::c_int, how: libc::c_int) -> Result<bool, SysError> {
    loop {
        if unsafe { libc::flock(fd, how) } == 0 {
            return Ok(true);
        }
        let e = SysError::last().0;
        if e == libc::EINTR {
            continue;
        }
        if (how & libc::LOCK_NB) != 0 && (e == libc::EWOULDBLOCK || e == libc::EAGAIN) {
            return Ok(false);
        }
        return Err(SysError(e));
    }
}

pub fn fstat(fd: libc::c_int) -> Result<libc::stat, SysError> {
    let mut st = std::mem::MaybeUninit::<libc::stat>::zeroed();
    if unsafe { libc::fstat(fd, st.as_mut_ptr()) } < 0 {
        Err(SysError::last())
    } else {
        Ok(unsafe { st.assume_init() })
    }
}

pub fn fsync(fd: libc::c_int) -> Result<(), SysError> {
    loop {
        if unsafe { libc::fsync(fd) } == 0 {
            return Ok(());
        }
        let e = SysError::last().0;
        if e != libc::EINTR {
            return Err(SysError(e));
        }
    }
}

pub fn set_cloexec(fd: libc::c_int) -> Result<(), SysError> {
    let cur = unsafe { libc::fcntl(fd, libc::F_GETFD) };
    if cur < 0 {
        return Err(SysError::last());
    }
    if unsafe { libc::fcntl(fd, libc::F_SETFD, cur | libc::FD_CLOEXEC) } < 0 {
        return Err(SysError::last());
    }
    Ok(())
}

pub fn set_nonblock(fd: libc::c_int) -> Result<(), SysError> {
    let cur = unsafe { libc::fcntl(fd, libc::F_GETFL) };
    if cur < 0 {
        return Err(SysError::last());
    }
    if unsafe { libc::fcntl(fd, libc::F_SETFL, cur | libc::O_NONBLOCK) } < 0 {
        return Err(SysError::last());
    }
    Ok(())
}

pub fn pipe_cloexec() -> Result<(libc::c_int, libc::c_int), SysError> {
    let mut fds = [0 as libc::c_int; 2];
    if unsafe { libc::pipe(fds.as_mut_ptr()) } < 0 {
        return Err(SysError::last());
    }
    if let Err(e) = set_cloexec(fds[0]).and_then(|_| set_cloexec(fds[1])) {
        close_quietly(fds[0]);
        close_quietly(fds[1]);
        return Err(e);
    }
    Ok((fds[0], fds[1]))
}

pub fn kill_group(pid: libc::pid_t, sig: libc::c_int) {
    if pid > 0 {
        unsafe {
            libc::kill(-pid, sig);
        }
    }
}

pub fn waitpid(pid: libc::pid_t, block: bool) -> Result<(libc::pid_t, libc::c_int), SysError> {
    let mut status: libc::c_int = 0;
    let flags = if block { 0 } else { libc::WNOHANG };
    loop {
        let rc = unsafe { libc::waitpid(pid, &mut status, flags) };
        if rc >= 0 {
            return Ok((rc, status));
        }
        let e = SysError::last().0;
        if e != libc::EINTR {
            return Err(SysError(e));
        }
    }
}

pub fn exit_code(status: libc::c_int) -> i32 {
    if libc::WIFEXITED(status) {
        libc::WEXITSTATUS(status)
    } else if libc::WIFSIGNALED(status) {
        128 + libc::WTERMSIG(status)
    } else {
        1
    }
}
