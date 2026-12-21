//! Windows private storage root and job files:
//! - Rejects symlinks/junctions via `FILE_FLAG_OPEN_REPARSE_POINT` and
//!   `FILE_ATTRIBUTE_REPARSE_POINT`
//! - Enforces single-link regular files via `GetFileInformationByHandle`
//! - Uses kernel-owned `LockFileEx` advisory leases on `.lease`

use std::fs::{self, File, OpenOptions};
use std::io::{ErrorKind, Read, Write};
use std::os::windows::ffi::OsStrExt;
use std::os::windows::io::FromRawHandle;
use std::path::{Component, Path, PathBuf};
use std::time::Duration;

use jev_core::cli::is_absolute_cwd;
use jev_core::result::{fail, CoreResult, ErrInfo};
use jev_core::store as policy;

use windows_sys::Win32::Foundation::{
    CloseHandle, GetLastError, ERROR_FILE_NOT_FOUND, ERROR_LOCK_VIOLATION,
    ERROR_PATH_NOT_FOUND, INVALID_HANDLE_VALUE,
};
use windows_sys::Win32::Storage::FileSystem::{
    CreateFileW, GetFileAttributesW, GetFileInformationByHandle, LockFileEx, UnlockFileEx,
    BY_HANDLE_FILE_INFORMATION, FILE_ATTRIBUTE_DIRECTORY, FILE_ATTRIBUTE_REPARSE_POINT,
    FILE_FLAG_OPEN_REPARSE_POINT, FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_SHARE_DELETE,
    FILE_SHARE_READ, FILE_SHARE_WRITE, INVALID_FILE_ATTRIBUTES, LOCKFILE_EXCLUSIVE_LOCK,
    LOCKFILE_FAIL_IMMEDIATELY, OPEN_EXISTING,
};
use windows_sys::Win32::System::IO::OVERLAPPED;

const ID_LEN: usize = 32;
const LEAF_MAX: usize = 64;
const TEXT_MAX: usize = 1_048_576;
const STORE_MAX: usize = 4096;
const DIRECTORY_MAX: usize = 4096;
const PATH_MAX: usize = 4096;
pub const STORE_NAME: &str = ".jev-fabric-store.json";
pub const FAILED: &str = "native private job operation failed";

const EPERM: i32 = 1;
const EIO: i32 = 5;
const ENOTDIR: i32 = 20;
const EINVAL: i32 = 22;
const EFBIG: i32 = 27;

fn attempt<T>(f: impl FnOnce() -> Result<T, i32>) -> CoreResult<T> {
    f().map_err(|code| ErrInfo::new(code, FAILED))
}

fn wide_null(path: &Path) -> Vec<u16> {
    path.as_os_str()
        .encode_wide()
        .chain(std::iter::once(0))
        .collect()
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

fn check_no_reparse_dir(path: &Path) -> Result<bool, i32> {
    let w = wide_null(path);
    let attrs = unsafe { GetFileAttributesW(w.as_ptr()) };
    if attrs == INVALID_FILE_ATTRIBUTES {
        let err = unsafe { GetLastError() };
        if err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND {
            return Ok(false);
        }
        return Err(EIO);
    }
    if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0 {
        return Err(ENOTDIR);
    }
    if (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0 {
        return Err(ENOTDIR);
    }
    Ok(true)
}

fn write_gitignore(root: &Path) {
    if let Ok(mut f) = OpenOptions::new()
        .write(true)
        .create_new(true)
        .open(root.join(".gitignore"))
    {
        let _ = f.write_all(b"*\n");
    }
}

fn open_root_at(home: Option<&str>) -> Result<(PathBuf, bool), i32> {
    let raw = home.unwrap_or(".jev-fabric-native");
    if raw.is_empty() || raw.len() >= PATH_MAX || raw.as_bytes().contains(&0) {
        return Err(EINVAL);
    }
    let path = Path::new(raw);
    let mut cur = PathBuf::new();
    let mut created = false;
    for comp in path.components() {
        match comp {
            Component::Prefix(p) => {
                cur.push(p.as_os_str());
            }
            Component::RootDir => {
                cur.push(comp.as_os_str());
            }
            Component::CurDir | Component::ParentDir => return Err(EINVAL),
            Component::Normal(part) => {
                cur.push(part);
                created = false;
                if !check_no_reparse_dir(&cur)? {
                    match fs::create_dir(&cur) {
                        Ok(()) => created = true,
                        Err(e) if e.kind() == ErrorKind::AlreadyExists => {}
                        Err(_) => return Err(EIO),
                    }
                    if !check_no_reparse_dir(&cur)? {
                        return Err(EIO);
                    }
                }
            }
        }
    }
    if cur.as_os_str().is_empty() {
        return Err(EINVAL);
    }
    if home.is_none() && created {
        write_gitignore(&cur);
    }
    Ok((cur, created))
}

fn read_file(path: &Path, limit: usize) -> Result<Option<Vec<u8>>, i32> {
    let w = wide_null(path);
    let handle = unsafe {
        CreateFileW(
            w.as_ptr(),
            FILE_GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            std::ptr::null(),
            OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT,
            std::ptr::null_mut(),
        )
    };
    if handle == INVALID_HANDLE_VALUE {
        let err = unsafe { GetLastError() };
        if err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND {
            return Ok(None);
        }
        return Err(EPERM);
    }

    let mut info: BY_HANDLE_FILE_INFORMATION = unsafe { std::mem::zeroed() };
    let ok = unsafe { GetFileInformationByHandle(handle, &mut info) };
    if ok == 0 {
        unsafe { CloseHandle(handle) };
        return Err(EIO);
    }
    if (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0
        || info.nNumberOfLinks != 1
    {
        unsafe { CloseHandle(handle) };
        return Err(EPERM);
    }
    let size = ((info.nFileSizeHigh as u64) << 32) | (info.nFileSizeLow as u64);
    if size > limit as u64 {
        unsafe { CloseHandle(handle) };
        return Err(EFBIG);
    }

    let mut file = unsafe { File::from_raw_handle(handle as _) };
    let mut buf = Vec::with_capacity((size as usize).min(limit) + 1);
    let mut reader = (&mut file).take((limit + 1) as u64);
    if reader.read_to_end(&mut buf).is_err() {
        return Err(EIO);
    }
    if buf.len() > limit {
        return Err(EFBIG);
    }
    Ok(Some(buf))
}

pub fn store_answer_at(home: Option<&str>) -> CoreResult<String> {
    attempt(|| {
        let (root, created) = open_root_at(home)?;
        let marker_path = root.join(STORE_NAME);
        let mut text = None;
        for tries in 0..20 {
            match read_file(&marker_path, STORE_MAX) {
                Ok(t) => {
                    text = t;
                    break;
                }
                Err(e) if e == EPERM && tries < 19 => {
                    std::thread::sleep(Duration::from_millis(1));
                }
                Err(e) => return Err(e),
            }
        }
        let mut out = String::new();
        out.push(if created { '+' } else { '=' });
        if let Some(bytes) = text {
            out.push_str(&String::from_utf8_lossy(&bytes));
        }
        Ok(out)
    })
}

pub fn adopt_marker_at(home: Option<&str>, text: &str) -> CoreResult<String> {
    attempt(|| {
        let (root, _) = open_root_at(home)?;
        let marker_path = root.join(STORE_NAME);
        match OpenOptions::new()
            .write(true)
            .create_new(true)
            .open(&marker_path)
        {
            Ok(mut f) => {
                f.write_all(text.as_bytes()).map_err(|_| EIO)?;
                let _ = f.sync_all();
                Ok("written".to_string())
            }
            Err(e) if e.kind() == ErrorKind::AlreadyExists => Ok("exists".to_string()),
            Err(_) => Err(EIO),
        }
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

pub fn directory(path: &str) -> CoreResult<()> {
    attempt(|| {
        if path.is_empty()
            || !is_absolute_cwd(path)
            || path.len() > DIRECTORY_MAX
            || path.as_bytes().contains(&0)
        {
            return Err(EINVAL);
        }
        let meta = fs::metadata(Path::new(path)).map_err(|_| EIO)?;
        if !meta.is_dir() {
            return Err(ENOTDIR);
        }
        Ok(())
    })
}

pub fn list_ids(max: usize) -> CoreResult<(Vec<String>, bool)> {
    store_attempt(false)?;
    attempt(|| {
        let env = std::env::var("JEV_FABRIC_HOME").ok();
        let (root, _) = open_root_at(env.as_deref())?;
        let mut ids = Vec::new();
        let mut truncated = false;
        let rd = fs::read_dir(&root).map_err(|_| EIO)?;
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
            return Err(EINVAL);
        }
        let env = std::env::var("JEV_FABRIC_HOME").ok();
        let (root, _) = open_root_at(env.as_deref())?;
        let job_dir = root.join(id);
        if !check_no_reparse_dir(&job_dir)? {
            return Err(EIO);
        }
        Ok(match read_file(&job_dir.join(name), limit)? {
            Some(b) => String::from_utf8_lossy(&b).into_owned(),
            None => String::new(),
        })
    })
}

pub fn probe_lease(id: &str) -> CoreResult<bool> {
    attempt(|| {
        if !is_id(id) {
            return Err(EINVAL);
        }
        let env = std::env::var("JEV_FABRIC_HOME").ok();
        let (root, _) = open_root_at(env.as_deref())?;
        let job_dir = root.join(id);
        if !check_no_reparse_dir(&job_dir)? {
            return Err(EIO);
        }
        let lease_path = job_dir.join(".lease");
        let w = wide_null(&lease_path);
        let handle = unsafe {
            CreateFileW(
                w.as_ptr(),
                FILE_GENERIC_READ | FILE_GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                std::ptr::null(),
                OPEN_EXISTING,
                FILE_FLAG_OPEN_REPARSE_POINT,
                std::ptr::null_mut(),
            )
        };
        if handle == INVALID_HANDLE_VALUE {
            let err = unsafe { GetLastError() };
            if err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND {
                return Ok(false);
            }
            return Err(EPERM);
        }
        let mut ov: OVERLAPPED = unsafe { std::mem::zeroed() };
        let locked = unsafe {
            LockFileEx(
                handle,
                LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                0,
                1,
                0,
                &mut ov,
            )
        };
        if locked != 0 {
            unsafe {
                UnlockFileEx(handle, 0, 1, 0, &mut ov);
                CloseHandle(handle);
            }
            Ok(false)
        } else {
            let err = unsafe { GetLastError() };
            unsafe { CloseHandle(handle) };
            if err == ERROR_LOCK_VIOLATION {
                Ok(true)
            } else {
                Err(EIO)
            }
        }
    })
}
