//! Unix private storage root and job files (`src/store/host.ts`).

use std::ffi::CString;
use std::fs::{self, File};
use std::os::unix::io::FromRawFd;
use std::path::Path;
use std::sync::atomic::{AtomicI32, Ordering};
use std::time::Duration;

use jev_core::result::{fail, CoreResult};
use jev_core::store as policy;

use crate::sys::{self, SysError};

const ID_LEN: usize = 32;
const LEAF_MAX: usize = 64;
const ARGS_MAX: usize = 69;
const ARG_BYTES_MAX: usize = 4096;
const TEXT_MAX: usize = 1_048_576;
const JOBS_MAX: usize = 4096;
const STORE_MAX: usize = 4096;
const DIRECTORY_MAX: usize = 4096;
pub const STORE_NAME: &str = ".jev-fabric-store.json";
pub const FAILED: &str = "native private job operation failed";

#[cfg(target_os = "macos")]
const PATH_MAX: usize = 1024;
#[cfg(not(target_os = "macos"))]
const PATH_MAX: usize = 4096;

const DIR_FLAGS: libc::c_int =
    libc::O_RDONLY | libc::O_DIRECTORY | libc::O_NOFOLLOW | libc::O_CLOEXEC;

static CLAIMED_LEASE: AtomicI32 = AtomicI32::new(-1);

pub struct LeaseHandle {
    fd: libc::c_int,
}

impl Drop for LeaseHandle {
    fn drop(&mut self) {
        sys::close_quietly(self.fd);
    }
}

fn attempt<T>(f: impl FnOnce() -> Result<T, SysError>) -> CoreResult<T> {
    f().map_err(|e| jev_core::result::ErrInfo::new(e.0, FAILED))
}

fn ensure_private(fd: libc::c_int, directory: bool) -> Result<libc::stat, SysError> {
    let s = sys::fstat(fd)?;
    let euid = unsafe { libc::geteuid() };
    let file_type = s.st_mode & libc::S_IFMT;
    let right_type = if directory {
        file_type == libc::S_IFDIR
    } else {
        file_type == libc::S_IFREG && s.st_nlink == 1
    };
    if s.st_uid != euid || (s.st_mode & 0o77) != 0 || !right_type {
        return Err(SysError(libc::EPERM));
    }
    Ok(s)
}

pub fn is_id(s: &str) -> bool {
    s.len() == ID_LEN && s.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'))
}

fn is_leaf(s: &str) -> bool {
    !s.is_empty()
        && s.len() <= LEAF_MAX
        && !s.starts_with('.')
        && s.bytes()
            .all(|b| matches!(b, b'a'..=b'z' | b'0'..=b'9' | b'.' | b'-'))
}

fn random_hex() -> String {
    let mut bytes = [0u8; 16];
    if let Ok(mut f) = fs::File::open("/dev/urandom") {
        use std::io::Read;
        let _ = f.read_exact(&mut bytes);
    } else {
        let now = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_nanos())
            .unwrap_or(0);
        bytes.copy_from_slice(&now.to_le_bytes());
    }
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut out = String::with_capacity(32);
    for b in bytes {
        out.push(HEX[(b >> 4) as usize] as char);
        out.push(HEX[(b & 0xF) as usize] as char);
    }
    out
}

fn write_all(fd: libc::c_int, data: &[u8]) -> Result<(), SysError> {
    let mut used = 0usize;
    while used < data.len() {
        let rc = unsafe {
            libc::write(
                fd,
                data[used..].as_ptr() as *const libc::c_void,
                data.len() - used,
            )
        };
        if rc < 0 {
            let e = SysError::last().0;
            if e == libc::EINTR {
                continue;
            }
            return Err(SysError(e));
        }
        if rc == 0 {
            return Err(SysError(libc::EIO));
        }
        used += rc as usize;
    }
    Ok(())
}

fn pwrite_all(fd: libc::c_int, data: &[u8], offset: u64) -> Result<(), SysError> {
    let mut used = 0usize;
    while used < data.len() {
        let rc = unsafe {
            libc::pwrite(
                fd,
                data[used..].as_ptr() as *const libc::c_void,
                data.len() - used,
                (offset + used as u64) as libc::off_t,
            )
        };
        if rc < 0 {
            let e = SysError::last().0;
            if e == libc::EINTR {
                continue;
            }
            return Err(SysError(e));
        }
        if rc == 0 {
            return Err(SysError(libc::EIO));
        }
        used += rc as usize;
    }
    Ok(())
}

struct Root {
    fd: libc::c_int,
    path: String,
    created: bool,
}

impl Drop for Root {
    fn drop(&mut self) {
        sys::close_quietly(self.fd);
    }
}

struct JobDir {
    fd: libc::c_int,
    path: String,
}

impl Drop for JobDir {
    fn drop(&mut self) {
        sys::close_quietly(self.fd);
    }
}

fn write_gitignore(root_fd: libc::c_int) {
    if let Ok(fd) = sys::openat(
        root_fd,
        ".gitignore",
        libc::O_WRONLY | libc::O_CREAT | libc::O_EXCL | libc::O_NOFOLLOW | libc::O_CLOEXEC,
        0o600,
    ) {
        let _ = write_all(fd, b"*\n");
        sys::close_quietly(fd);
    }
}

fn open_root() -> Result<Root, SysError> {
    let env = std::env::var("JEV_FABRIC_HOME").ok();
    open_root_at(env.as_deref())
}

fn open_root_at(home: Option<&str>) -> Result<Root, SysError> {
    let path = home.unwrap_or(".jev-fabric-native").to_string();
    if path.is_empty() || path.len() >= PATH_MAX || path.as_bytes().contains(&0) {
        return Err(SysError(libc::EINVAL));
    }
    let parts: Vec<&str> = path.split('/').filter(|p| !p.is_empty()).collect();
    if !parts.iter().any(|&p| p == "." || p == "..") {
        if let Ok(fast) = sys::open_no_symlinks(libc::AT_FDCWD, &path, DIR_FLAGS) {
            match ensure_private(fast, true) {
                Ok(_) => {
                    return Ok(Root {
                        fd: fast,
                        path,
                        created: false,
                    });
                }
                Err(e) => {
                    sys::close_quietly(fast);
                    return Err(e);
                }
            }
        }
    }

    let mut created = false;
    let start = if path.starts_with('/') { "/" } else { "." };
    let mut fd = sys::openat(libc::AT_FDCWD, start, DIR_FLAGS, 0)?;
    for part in parts {
        if part == "." || part == ".." {
            sys::close_quietly(fd);
            return Err(SysError(libc::EINVAL));
        }
        created = false;
        let next = match sys::openat_or_errno(fd, part, DIR_FLAGS, 0) {
            Ok(next_fd) => next_fd,
            Err(e) if e == libc::ENOENT => {
                match sys::mkdirat(fd, part, 0o700) {
                    Ok(()) => created = true,
                    Err(SysError(me)) if me == libc::EEXIST => {}
                    Err(me) => {
                        sys::close_quietly(fd);
                        return Err(me);
                    }
                }
                match sys::openat(fd, part, DIR_FLAGS, 0) {
                    Ok(next_fd) => next_fd,
                    Err(oe) => {
                        sys::close_quietly(fd);
                        return Err(oe);
                    }
                }
            }
            Err(e) => {
                sys::close_quietly(fd);
                return Err(SysError(e));
            }
        };
        sys::close_quietly(fd);
        fd = next;
    }
    if let Err(e) = ensure_private(fd, true) {
        sys::close_quietly(fd);
        return Err(e);
    }
    if home.is_none() && created {
        write_gitignore(fd);
    }
    Ok(Root { fd, path, created })
}

fn open_job(id: &str) -> Result<JobDir, SysError> {
    if !is_id(id) {
        return Err(SysError(libc::EINVAL));
    }
    let root = open_root()?;
    let fd = sys::openat(root.fd, id, DIR_FLAGS, 0)?;
    if let Err(e) = ensure_private(fd, true) {
        sys::close_quietly(fd);
        return Err(e);
    }
    Ok(JobDir {
        fd,
        path: format!("{}/{}", root.path, id),
    })
}

fn read_file(dir: libc::c_int, name: &str, limit: usize) -> Result<Option<Vec<u8>>, SysError> {
    let fd = match sys::openat_or_errno(
        dir,
        name,
        libc::O_RDONLY | libc::O_NOFOLLOW | libc::O_CLOEXEC | libc::O_NONBLOCK,
        0,
    ) {
        Ok(fd) => fd,
        Err(e) if e == libc::ENOENT => return Ok(None),
        Err(e) => return Err(SysError(e)),
    };
    let res = (|| -> Result<Vec<u8>, SysError> {
        let st = ensure_private(fd, false)?;
        let size = st.st_size.max(0) as usize;
        if size > limit {
            return Err(SysError(libc::EFBIG));
        }
        let mut buf = Vec::with_capacity(size.min(limit) + 1);
        let mut chunk = [0u8; 8192];
        loop {
            let to_read = chunk.len().min((limit + 1).saturating_sub(buf.len()));
            if to_read == 0 {
                break;
            }
            let rc = unsafe { libc::read(fd, chunk.as_mut_ptr() as *mut libc::c_void, to_read) };
            if rc < 0 {
                let e = SysError::last().0;
                if e == libc::EINTR {
                    continue;
                }
                return Err(SysError(e));
            }
            if rc == 0 {
                break;
            }
            buf.extend_from_slice(&chunk[..rc as usize]);
            if buf.len() > limit {
                return Err(SysError(libc::EFBIG));
            }
        }
        Ok(buf)
    })();
    sys::close_quietly(fd);
    res.map(Some)
}

fn atomic_write(dir: &JobDir, name: &str, data: &[u8]) -> Result<(), SysError> {
    let target_path = format!("{}/{}", dir.path, name);
    if let Ok(meta) = fs::symlink_metadata(&target_path) {
        use std::os::unix::fs::MetadataExt;
        let euid = unsafe { libc::geteuid() };
        if !meta.file_type().is_file()
            || meta.uid() != euid
            || (meta.mode() & 0o77) != 0
            || meta.nlink() != 1
        {
            return Err(SysError(libc::EPERM));
        }
    }
    let temp = format!(".{}.tmp", random_hex());
    let fd = sys::openat(
        dir.fd,
        &temp,
        libc::O_WRONLY | libc::O_CREAT | libc::O_EXCL | libc::O_NOFOLLOW | libc::O_CLOEXEC,
        0o600,
    )?;
    let res = (|| -> Result<(), SysError> {
        write_all(fd, data)?;
        sys::fsync(fd)?;
        sys::renameat(dir.fd, &temp, dir.fd, name)?;
        sys::fsync(dir.fd)?;
        Ok(())
    })();
    sys::close_quietly(fd);
    let _ = sys::unlinkat(dir.fd, &temp, 0);
    res
}

fn open_queue(dir: libc::c_int) -> Result<libc::c_int, SysError> {
    let fd = sys::openat(
        dir,
        "input.queue",
        libc::O_RDWR | libc::O_CREAT | libc::O_NOFOLLOW | libc::O_CLOEXEC,
        0o600,
    )?;
    if let Err(e) = ensure_private(fd, false).and_then(|_| sys::flock(fd, libc::LOCK_EX).map(|_| ()))
    {
        sys::close_quietly(fd);
        return Err(e);
    }
    Ok(fd)
}

fn queue_closed(dir: libc::c_int) -> bool {
    match sys::openat_or_errno(
        dir,
        "input.closed",
        libc::O_RDONLY | libc::O_NOFOLLOW | libc::O_CLOEXEC | libc::O_NONBLOCK,
        0,
    ) {
        Ok(fd) => {
            sys::close_quietly(fd);
            true
        }
        Err(e) => e != libc::ENOENT,
    }
}

pub fn parent_pid() -> String {
    unsafe { libc::getppid() }.to_string()
}

pub fn store_answer_at(home: Option<&str>) -> CoreResult<String> {
    attempt(|| {
        let root = open_root_at(home)?;
        let mut text = None;
        for tries in 0..20 {
            match read_file(root.fd, STORE_NAME, STORE_MAX) {
                Ok(t) => {
                    text = t;
                    break;
                }
                Err(SysError(e)) if e == libc::EPERM && tries < 19 => {
                    std::thread::sleep(Duration::from_millis(1));
                }
                Err(e) => return Err(e),
            }
        }
        let mut out = String::new();
        out.push(if root.created { '+' } else { '=' });
        if let Some(bytes) = text {
            out.push_str(&String::from_utf8_lossy(&bytes));
        }
        Ok(out)
    })
}

pub fn adopt_marker_at(home: Option<&str>, text: &str) -> CoreResult<String> {
    attempt(|| {
        let root = open_root_at(home)?;
        let temp = format!(".{}.tmp", random_hex());
        let fd = sys::openat(
            root.fd,
            &temp,
            libc::O_WRONLY | libc::O_CREAT | libc::O_EXCL | libc::O_NOFOLLOW | libc::O_CLOEXEC,
            0o600,
        )?;
        let res = (|| -> Result<String, SysError> {
            write_all(fd, text.as_bytes())?;
            sys::fsync(fd)?;
            match sys::linkat(root.fd, &temp, root.fd, STORE_NAME) {
                Ok(()) => {
                    sys::fsync(root.fd)?;
                    Ok("written".to_string())
                }
                Err(SysError(e)) if e == libc::EEXIST => Ok("exists".to_string()),
                Err(e) => Err(e),
            }
        })();
        sys::close_quietly(fd);
        let _ = sys::unlinkat(root.fd, &temp, 0);
        res
    })
}

pub fn store_attempt_at(home: Option<&str>, mutating: bool) -> CoreResult<()> {
    let answer = store_answer_at(home)?;
    match policy::decide(&answer, mutating) {
        policy::Decision::Accept => Ok(()),
        policy::Decision::Refuse(msg) => fail(policy::REFUSED_CODE, msg),
        policy::Decision::Adopt => {
            adopt_marker_at(home, policy::MARKER)?;
            Ok(())
        }
    }
}

pub fn store_attempt(mutating: bool) -> CoreResult<()> {
    let env = std::env::var("JEV_FABRIC_HOME").ok();
    store_attempt_at(env.as_deref(), mutating)
}

pub fn make(max_jobs: usize) -> CoreResult<String> {
    store_attempt(true)?;
    attempt(|| {
        if max_jobs == 0 || max_jobs > JOBS_MAX {
            return Err(SysError(libc::EINVAL));
        }
        let root = open_root()?;
        sys::flock(root.fd, libc::LOCK_EX)?;
        let mut count = 0usize;
        let rd = fs::read_dir(&root.path)
            .map_err(|e| SysError(e.raw_os_error().unwrap_or(libc::EIO)))?;
        for entry in rd {
            if count >= max_jobs {
                break;
            }
            if let Ok(e) = entry {
                if let Some(name) = e.file_name().to_str() {
                    if !name.starts_with('.') {
                        count += 1;
                    }
                }
            }
        }
        if count >= max_jobs {
            return Err(SysError(libc::ENOSPC));
        }
        let id = random_hex();
        sys::mkdirat(root.fd, &id, 0o700)?;
        sys::fsync(root.fd)?;
        Ok(id)
    })
}

pub fn put(id: &str, name: &str, text: &str) -> CoreResult<()> {
    attempt(|| {
        if !is_id(id) || !is_leaf(name) || text.len() > TEXT_MAX {
            return Err(SysError(libc::EINVAL));
        }
        let dir = open_job(id)?;
        atomic_write(&dir, name, text.as_bytes())
    })
}

pub fn claim(id: &str) -> CoreResult<()> {
    attempt(|| {
        if !is_id(id) {
            return Err(SysError(libc::EINVAL));
        }
        let dir = open_job(id)?;
        let fd = sys::openat(
            dir.fd,
            ".lease",
            libc::O_RDWR | libc::O_CREAT | libc::O_NOFOLLOW | libc::O_CLOEXEC | libc::O_NONBLOCK,
            0o600,
        )?;
        let res = (|| -> Result<(), SysError> {
            ensure_private(fd, false)?;
            if CLAIMED_LEASE.load(Ordering::SeqCst) >= 0 {
                return Err(SysError(libc::EBUSY));
            }
            if !sys::flock(fd, libc::LOCK_EX | libc::LOCK_NB)? {
                return Err(SysError(libc::EWOULDBLOCK));
            }
            if unsafe { libc::setsid() } < 0 {
                let e = SysError::last().0;
                let same_group = unsafe { libc::getpgrp() == libc::getpid() };
                if !(e == libc::EPERM && same_group) {
                    return Err(SysError(e));
                }
            }
            CLAIMED_LEASE.store(fd, Ordering::SeqCst);
            Ok(())
        })();
        if res.is_err() {
            sys::close_quietly(fd);
        }
        res
    })
}

pub fn hold(id: &str) -> CoreResult<LeaseHandle> {
    attempt(|| {
        if !is_id(id) {
            return Err(SysError(libc::EINVAL));
        }
        let dir = open_job(id)?;
        let fd = sys::openat(
            dir.fd,
            ".lease",
            libc::O_RDWR | libc::O_CREAT | libc::O_NOFOLLOW | libc::O_CLOEXEC | libc::O_NONBLOCK,
            0o600,
        )?;
        match ensure_private(fd, false).and_then(|_| sys::flock(fd, libc::LOCK_EX | libc::LOCK_NB))
        {
            Ok(true) => Ok(LeaseHandle { fd }),
            Ok(false) => {
                sys::close_quietly(fd);
                Err(SysError(libc::EWOULDBLOCK))
            }
            Err(e) => {
                sys::close_quietly(fd);
                Err(e)
            }
        }
    })
}

pub fn open_spool(id: &str, name: &str, writing: bool) -> CoreResult<File> {
    attempt(|| {
        if !is_id(id) || !is_leaf(name) {
            return Err(SysError(libc::EINVAL));
        }
        let dir = open_job(id)?;
        let mode = if writing {
            libc::O_WRONLY | libc::O_CREAT | libc::O_EXCL
        } else {
            libc::O_RDONLY
        };
        let fd = sys::openat(
            dir.fd,
            name,
            libc::O_NOFOLLOW | libc::O_CLOEXEC | libc::O_NONBLOCK | mode,
            0o600,
        )?;
        if let Err(e) = ensure_private(fd, false) {
            sys::close_quietly(fd);
            return Err(e);
        }
        Ok(unsafe { File::from_raw_fd(fd) })
    })
}

pub fn reopen_spool_write(id: &str, name: &str) -> CoreResult<File> {
    attempt(|| {
        if !is_id(id) || !is_leaf(name) {
            return Err(SysError(libc::EINVAL));
        }
        let dir = open_job(id)?;
        let fd = sys::openat(
            dir.fd,
            name,
            libc::O_WRONLY | libc::O_NOFOLLOW | libc::O_CLOEXEC | libc::O_NONBLOCK,
            0o600,
        )?;
        if let Err(e) = ensure_private(fd, false) {
            sys::close_quietly(fd);
            return Err(e);
        }
        Ok(unsafe { File::from_raw_fd(fd) })
    })
}

pub fn present_in_job(id: &str, name: &str) -> bool {
    let Ok(dir) = open_job(id) else { return false };
    match sys::openat_or_errno(
        dir.fd,
        name,
        libc::O_RDONLY | libc::O_NOFOLLOW | libc::O_CLOEXEC | libc::O_NONBLOCK,
        0,
    ) {
        Ok(fd) => {
            sys::close_quietly(fd);
            true
        }
        Err(e) => e != libc::ENOENT,
    }
}

pub fn spawn_detached(argv: &[String]) -> CoreResult<()> {
    attempt(|| {
        if argv.is_empty()
            || argv.len() > ARGS_MAX
            || !argv[0].starts_with('/')
            || argv
                .iter()
                .any(|a| a.len() > ARG_BYTES_MAX || a.as_bytes().contains(&0))
        {
            return Err(SysError(libc::EINVAL));
        }
        let c_args: Vec<CString> = argv
            .iter()
            .map(|a| sys::cstring(a))
            .collect::<Result<_, _>>()?;
        let mut ptrs: Vec<*const libc::c_char> = c_args.iter().map(|s| s.as_ptr()).collect();
        ptrs.push(std::ptr::null());

        let (err_r, err_w) = sys::pipe_cloexec()?;
        let pid = unsafe { libc::fork() };
        if pid < 0 {
            let e = SysError::last();
            sys::close_quietly(err_r);
            sys::close_quietly(err_w);
            return Err(e);
        }
        if pid == 0 {
            unsafe {
                libc::close(err_r);
                // Double-fork so the detached worker is immediately reparented and never leaves a zombie.
                let devnull = libc::open(c"/dev/null".as_ptr(), libc::O_RDWR);
                if devnull >= 0 {
                    libc::dup2(devnull, 0);
                    libc::dup2(devnull, 1);
                    libc::dup2(devnull, 2);
                    if devnull > 2 {
                        libc::close(devnull);
                    }
                }
                let mut empty: libc::sigset_t = std::mem::zeroed();
                libc::sigemptyset(&mut empty);
                libc::sigprocmask(libc::SIG_SETMASK, &empty, std::ptr::null_mut());
                libc::signal(libc::SIGINT, libc::SIG_DFL);
                libc::signal(libc::SIGTERM, libc::SIG_DFL);
                libc::signal(libc::SIGPIPE, libc::SIG_DFL);
                libc::signal(libc::SIGCHLD, libc::SIG_DFL);

                let grand = libc::fork();
                if grand < 0 {
                    let e = SysError::last().0.to_ne_bytes();
                    libc::write(err_w, e.as_ptr() as *const libc::c_void, 4);
                    libc::_exit(127);
                }
                if grand > 0 {
                    libc::_exit(0);
                }
                libc::execv(ptrs[0], ptrs.as_ptr());
                let e = SysError::last().0.to_ne_bytes();
                libc::write(err_w, e.as_ptr() as *const libc::c_void, 4);
                libc::_exit(127);
            }
        }
        sys::close_quietly(err_w);
        let _ = sys::waitpid(pid, true);
        let mut buf = [0u8; 4];
        let mut got = 0usize;
        while got < 4 {
            let rc = unsafe {
                libc::read(
                    err_r,
                    buf[got..].as_mut_ptr() as *mut libc::c_void,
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
        sys::close_quietly(err_r);
        if got == 4 {
            return Err(SysError(i32::from_ne_bytes(buf)));
        }
        Ok(())
    })
}

pub fn enqueue(id: &str, text: &str, close_after: bool, limit: usize) -> CoreResult<usize> {
    attempt(|| {
        if !is_id(id) || limit > TEXT_MAX {
            return Err(SysError(libc::EINVAL));
        }
        let dir = open_job(id)?;
        let fd = open_queue(dir.fd)?;
        let res = (|| -> Result<usize, SysError> {
            if queue_closed(dir.fd) {
                return Err(SysError(libc::EPIPE));
            }
            let size = sys::fstat(fd)?.st_size.max(0) as usize;
            let data = text.as_bytes();
            if size + data.len() > limit {
                return Err(SysError(libc::ENOSPC));
            }
            if !data.is_empty() {
                pwrite_all(fd, data, size as u64)?;
            }
            if close_after {
                match sys::openat_or_errno(
                    dir.fd,
                    "input.closed",
                    libc::O_WRONLY | libc::O_CREAT | libc::O_EXCL | libc::O_NOFOLLOW | libc::O_CLOEXEC,
                    0o600,
                ) {
                    Ok(cfd) => sys::close_quietly(cfd),
                    Err(e) if e == libc::EEXIST => {}
                    Err(e) => return Err(SysError(e)),
                }
            }
            Ok(size + data.len())
        })();
        sys::close_quietly(fd);
        res
    })
}

pub fn dequeue(id: &str, limit: usize) -> CoreResult<Vec<u8>> {
    attempt(|| {
        if !is_id(id) || limit > TEXT_MAX {
            return Err(SysError(libc::EINVAL));
        }
        let dir = open_job(id)?;
        let fd = open_queue(dir.fd)?;
        let res = (|| -> Result<Vec<u8>, SysError> {
            let size = sys::fstat(fd)?.st_size.max(0) as usize;
            if size > limit {
                return Err(SysError(libc::EFBIG));
            }
            let mut out = vec![0u8; size + 1];
            out[0] = if queue_closed(dir.fd) { b'C' } else { b'O' };
            let mut used = 0usize;
            while used < size {
                let rc = unsafe {
                    libc::pread(
                        fd,
                        out[1 + used..].as_mut_ptr() as *mut libc::c_void,
                        size - used,
                        used as libc::off_t,
                    )
                };
                if rc < 0 {
                    let e = SysError::last().0;
                    if e == libc::EINTR {
                        continue;
                    }
                    return Err(SysError(e));
                }
                if rc == 0 {
                    return Err(SysError(libc::EIO));
                }
                used += rc as usize;
            }
            if size > 0 {
                if unsafe { libc::ftruncate(fd, 0) } < 0 {
                    return Err(SysError::last());
                }
            }
            Ok(out)
        })();
        sys::close_quietly(fd);
        res
    })
}

pub fn remove_job(id: &str) -> CoreResult<()> {
    attempt(|| {
        if !is_id(id) {
            return Err(SysError(libc::EINVAL));
        }
        let root = open_root()?;
        let dir_fd = sys::openat(root.fd, id, DIR_FLAGS, 0)?;
        let res = (|| -> Result<(), SysError> {
            ensure_private(dir_fd, true)?;
            if let Ok(lfd) = sys::openat(
                dir_fd,
                ".lease",
                libc::O_RDWR | libc::O_NOFOLLOW | libc::O_CLOEXEC | libc::O_NONBLOCK,
                0,
            ) {
                let got = sys::flock(lfd, libc::LOCK_EX | libc::LOCK_NB);
                sys::close_quietly(lfd);
                if !matches!(got, Ok(true)) {
                    return Err(SysError(libc::EBUSY));
                }
            }
            let path = format!("{}/{}", root.path, id);
            if let Ok(rd) = fs::read_dir(&path) {
                for entry in rd.flatten() {
                    if let Some(name) = entry.file_name().to_str() {
                        if let Ok(m) = fs::symlink_metadata(entry.path()) {
                            if !m.file_type().is_dir() {
                                let _ = sys::unlinkat(dir_fd, name, 0);
                            }
                        }
                    }
                }
            }
            sys::unlinkat(root.fd, id, libc::AT_REMOVEDIR)?;
            Ok(())
        })();
        sys::close_quietly(dir_fd);
        res
    })
}

pub fn directory(path: &str) -> CoreResult<()> {
    attempt(|| {
        if path.is_empty()
            || !path.starts_with('/')
            || path.len() > DIRECTORY_MAX
            || path.as_bytes().contains(&0)
        {
            return Err(SysError(libc::EINVAL));
        }
        let meta = fs::metadata(Path::new(path))
            .map_err(|e| SysError(e.raw_os_error().unwrap_or(libc::EIO)))?;
        if !meta.is_dir() {
            return Err(SysError(libc::ENOTDIR));
        }
        Ok(())
    })
}

pub fn list_ids(max: usize) -> CoreResult<(Vec<String>, bool)> {
    store_attempt(false)?;
    attempt(|| {
        let root = open_root()?;
        let mut ids = Vec::new();
        let mut truncated = false;
        let rd = fs::read_dir(&root.path)
            .map_err(|e| SysError(e.raw_os_error().unwrap_or(libc::EIO)))?;
        for entry in rd {
            let Ok(entry) = entry else { continue };
            let name = entry.file_name();
            let Some(name) = name.to_str() else { continue };
            if !is_id(name) {
                continue;
            }
            let Ok(fd) = sys::openat(root.fd, name, DIR_FLAGS, 0) else {
                continue;
            };
            let private = ensure_private(fd, true).is_ok();
            sys::close_quietly(fd);
            if !private {
                continue;
            }
            if ids.len() >= max {
                truncated = true;
                break;
            }
            ids.push(name.to_string());
        }
        Ok((ids, truncated))
    })
}

pub fn read_job_file(id: &str, name: &str, limit: usize) -> CoreResult<String> {
    attempt(|| {
        if !is_id(id) || !is_leaf(name) || limit > TEXT_MAX {
            return Err(SysError(libc::EINVAL));
        }
        let dir = open_job(id)?;
        Ok(match read_file(dir.fd, name, limit)? {
            Some(b) => String::from_utf8_lossy(&b).into_owned(),
            None => String::new(),
        })
    })
}

pub fn probe_lease(id: &str) -> CoreResult<bool> {
    attempt(|| {
        if !is_id(id) {
            return Err(SysError(libc::EINVAL));
        }
        let dir = open_job(id)?;
        let fd = sys::openat(
            dir.fd,
            ".lease",
            libc::O_RDWR | libc::O_CREAT | libc::O_NOFOLLOW | libc::O_CLOEXEC | libc::O_NONBLOCK,
            0o600,
        )?;
        let locked =
            ensure_private(fd, false).and_then(|_| sys::flock(fd, libc::LOCK_EX | libc::LOCK_NB));
        sys::close_quietly(fd);
        Ok(!locked?)
    })
}
