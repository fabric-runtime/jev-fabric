//! Private storage root and job files (`src/store/host.ts`).

use std::fs;
use std::path::Path;
use std::time::Duration;

use jev_core::result::{fail, CoreResult};
use jev_core::store as policy;

use crate::sys::{self, SysError};

const ID_LEN: usize = 32;
const LEAF_MAX: usize = 64;
const TEXT_MAX: usize = 1_048_576;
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
            let rc = unsafe {
                libc::read(fd, chunk.as_mut_ptr() as *mut libc::c_void, to_read)
            };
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

pub fn store_answer() -> CoreResult<String> {
    let env = std::env::var("JEV_FABRIC_HOME").ok();
    store_answer_at(env.as_deref())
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

pub fn adopt_marker(text: &str) -> CoreResult<String> {
    let env = std::env::var("JEV_FABRIC_HOME").ok();
    adopt_marker_at(env.as_deref(), text)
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
        let root = open_root()?;
        let dir = sys::openat(root.fd, id, DIR_FLAGS, 0)?;
        let res = (|| -> Result<String, SysError> {
            ensure_private(dir, true)?;
            Ok(match read_file(dir, name, limit)? {
                Some(b) => String::from_utf8_lossy(&b).into_owned(),
                None => String::new(),
            })
        })();
        sys::close_quietly(dir);
        res
    })
}

pub fn probe_lease(id: &str) -> CoreResult<bool> {
    attempt(|| {
        if !is_id(id) {
            return Err(SysError(libc::EINVAL));
        }
        let root = open_root()?;
        let dir = sys::openat(root.fd, id, DIR_FLAGS, 0)?;
        let res = (|| -> Result<bool, SysError> {
            ensure_private(dir, true)?;
            let fd = match sys::openat_or_errno(
                dir,
                ".lease",
                libc::O_RDWR | libc::O_NOFOLLOW | libc::O_CLOEXEC | libc::O_NONBLOCK,
                0,
            ) {
                Ok(fd) => fd,
                Err(e) if e == libc::ENOENT => return Ok(false),
                Err(e) => return Err(SysError(e)),
            };
            let locked = ensure_private(fd, false).and_then(|_| sys::flock(fd, libc::LOCK_EX | libc::LOCK_NB));
            sys::close_quietly(fd);
            // If we acquired the lock, no worker holds it (live = false).
            Ok(!locked?)
        })();
        sys::close_quietly(dir);
        res
    })
}
