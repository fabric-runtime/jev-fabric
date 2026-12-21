//! Windows private storage root and job files:
//! - Rejects symlinks/junctions via `FILE_FLAG_OPEN_REPARSE_POINT` and
//!   `FILE_ATTRIBUTE_REPARSE_POINT`
//! - Enforces single-link regular files via `GetFileInformationByHandle`
//! - Uses kernel-owned `LockFileEx` advisory leases on `.lease`

use std::fs::{self, File, OpenOptions};
use std::io::{ErrorKind, Read, Seek, SeekFrom, Write};
use std::os::windows::ffi::OsStrExt;
use std::os::windows::io::{AsRawHandle, FromRawHandle};
use std::os::windows::process::CommandExt;
use std::path::{Component, Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::Mutex;
use std::time::Duration;

use jev_core::cli::is_absolute_cwd;
use jev_core::result::{fail, CoreResult, ErrInfo};
use jev_core::store as policy;

use windows_sys::Win32::Foundation::{
    CloseHandle, GetLastError, SetHandleInformation, ERROR_FILE_NOT_FOUND, ERROR_LOCK_VIOLATION,
    ERROR_PATH_NOT_FOUND, HANDLE, HANDLE_FLAG_INHERIT, INVALID_HANDLE_VALUE,
};
use windows_sys::Win32::System::Console::{
    GetStdHandle, STD_ERROR_HANDLE, STD_INPUT_HANDLE, STD_OUTPUT_HANDLE,
};
use windows_sys::Win32::Storage::FileSystem::{
    CreateFileW, GetFileAttributesW, GetFileInformationByHandle, LockFileEx, MoveFileExW,
    UnlockFileEx, BY_HANDLE_FILE_INFORMATION, FILE_ATTRIBUTE_DIRECTORY,
    FILE_ATTRIBUTE_REPARSE_POINT, FILE_FLAG_OPEN_REPARSE_POINT, FILE_GENERIC_READ,
    FILE_GENERIC_WRITE, FILE_SHARE_DELETE, FILE_SHARE_READ, FILE_SHARE_WRITE,
    INVALID_FILE_ATTRIBUTES, LOCKFILE_EXCLUSIVE_LOCK, LOCKFILE_FAIL_IMMEDIATELY,
    MOVEFILE_REPLACE_EXISTING, MOVEFILE_WRITE_THROUGH, OPEN_ALWAYS, OPEN_EXISTING,
};
use windows_sys::Win32::System::IO::OVERLAPPED;
use windows_sys::Win32::System::Threading::{
    CREATE_NEW_PROCESS_GROUP, CREATE_NO_WINDOW,
};

const ID_LEN: usize = 32;
const LEAF_MAX: usize = 64;
const TEXT_MAX: usize = 1_048_576;
const JOBS_MAX: usize = 4096;
const STORE_MAX: usize = 4096;
const DIRECTORY_MAX: usize = 4096;
const PATH_MAX: usize = 4096;
pub const STORE_NAME: &str = ".jev-fabric-store.json";
pub const FAILED: &str = "native private job operation failed";

const EPERM: i32 = 1;
const EIO: i32 = 5;
const EBUSY: i32 = 16;
const ENOTDIR: i32 = 20;
const EINVAL: i32 = 22;
const EFBIG: i32 = 27;
const ENOSPC: i32 = 28;
const EPIPE: i32 = 32;
const EWOULDBLOCK: i32 = 11;

static CLAIMED_LEASE: Mutex<Option<File>> = Mutex::new(None);

pub struct LeaseHandle {
    _file: File,
}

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

static ID_SEQ: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(1);

fn random_hex() -> String {
    let now = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0);
    let pid = std::process::id() as u128;
    let seq = ID_SEQ.fetch_add(1, std::sync::atomic::Ordering::Relaxed) as u128;
    let mut a = now ^ (pid << 64) ^ seq.wrapping_mul(0x9e37_79b9_7f4a_7c15);
    a ^= a >> 33;
    a = a.wrapping_mul(0xff51_afd7_ed55_8ccd_u128);
    a ^= a >> 33;
    let bytes = a.to_le_bytes();
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut out = String::with_capacity(32);
    for b in bytes {
        out.push(HEX[(b >> 4) as usize] as char);
        out.push(HEX[(b & 0xF) as usize] as char);
    }
    out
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

fn open_root() -> Result<(PathBuf, bool), i32> {
    let env = std::env::var("JEV_FABRIC_HOME").ok();
    open_root_at(env.as_deref())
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
            Component::Prefix(p) => cur.push(p.as_os_str()),
            Component::RootDir => cur.push(comp.as_os_str()),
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

fn open_job(id: &str) -> Result<PathBuf, i32> {
    if !is_id(id) {
        return Err(EINVAL);
    }
    let (root, _) = open_root()?;
    let dir = root.join(id);
    if !check_no_reparse_dir(&dir)? {
        return Err(2);
    }
    Ok(dir)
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

fn open_locked_file(path: &Path, nonblock: bool) -> Result<File, i32> {
    let w = wide_null(path);
    let handle = unsafe {
        CreateFileW(
            w.as_ptr(),
            FILE_GENERIC_READ | FILE_GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            std::ptr::null(),
            OPEN_ALWAYS,
            FILE_FLAG_OPEN_REPARSE_POINT,
            std::ptr::null_mut(),
        )
    };
    if handle == INVALID_HANDLE_VALUE {
        return Err(EPERM);
    }
    let mut ov: OVERLAPPED = unsafe { std::mem::zeroed() };
    let flags = LOCKFILE_EXCLUSIVE_LOCK | if nonblock { LOCKFILE_FAIL_IMMEDIATELY } else { 0 };
    let ok = unsafe { LockFileEx(handle, flags, 0, 1, 0, &mut ov) };
    if ok == 0 {
        let err = unsafe { GetLastError() };
        unsafe { CloseHandle(handle) };
        if nonblock && err == ERROR_LOCK_VIOLATION {
            return Err(EWOULDBLOCK);
        }
        return Err(EIO);
    }
    Ok(unsafe { File::from_raw_handle(handle as _) })
}

pub fn parent_pid() -> String {
    "0".to_string()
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

pub fn make(max_jobs: usize) -> CoreResult<String> {
    store_attempt(true)?;
    attempt(|| {
        if max_jobs == 0 || max_jobs > JOBS_MAX {
            return Err(EINVAL);
        }
        let (root, _) = open_root()?;
        let mut count = 0usize;
        let rd = fs::read_dir(&root).map_err(|_| EIO)?;
        for entry in rd.flatten() {
            if count >= max_jobs {
                break;
            }
            if let Some(name) = entry.file_name().to_str() {
                if !name.starts_with('.') {
                    count += 1;
                }
            }
        }
        if count >= max_jobs {
            return Err(ENOSPC);
        }
        let id = random_hex();
        fs::create_dir(root.join(&id)).map_err(|_| EIO)?;
        Ok(id)
    })
}

pub fn put(id: &str, name: &str, text: &str) -> CoreResult<()> {
    attempt(|| {
        if !is_id(id) || !is_leaf(name) || text.len() > TEXT_MAX {
            return Err(EINVAL);
        }
        let dir = open_job(id)?;
        let temp = dir.join(format!(".{}.tmp", random_hex()));
        let target = dir.join(name);
        {
            let mut f = OpenOptions::new()
                .write(true)
                .create_new(true)
                .open(&temp)
                .map_err(|_| EIO)?;
            f.write_all(text.as_bytes()).map_err(|_| EIO)?;
            let _ = f.sync_all();
        }
        let w_src = wide_null(&temp);
        let w_dst = wide_null(&target);
        let ok = unsafe {
            MoveFileExW(
                w_src.as_ptr(),
                w_dst.as_ptr(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH,
            )
        };
        if ok == 0 {
            let _ = fs::remove_file(&temp);
            return Err(EIO);
        }
        Ok(())
    })
}

pub fn claim(id: &str) -> CoreResult<()> {
    attempt(|| {
        let dir = open_job(id)?;
        let mut slot = CLAIMED_LEASE.lock().unwrap_or_else(|e| e.into_inner());
        if slot.is_some() {
            return Err(EBUSY);
        }
        let file = open_locked_file(&dir.join(".lease"), true)?;
        *slot = Some(file);
        Ok(())
    })
}

pub fn hold(id: &str) -> CoreResult<LeaseHandle> {
    attempt(|| {
        let dir = open_job(id)?;
        let file = open_locked_file(&dir.join(".lease"), true)?;
        Ok(LeaseHandle { _file: file })
    })
}

pub fn open_spool(id: &str, name: &str, writing: bool) -> CoreResult<File> {
    attempt(|| {
        if !is_id(id) || !is_leaf(name) {
            return Err(EINVAL);
        }
        let dir = open_job(id)?;
        let path = dir.join(name);
        if writing {
            OpenOptions::new()
                .write(true)
                .create_new(true)
                .open(&path)
                .map_err(|_| EIO)
        } else {
            OpenOptions::new().read(true).open(&path).map_err(|_| 2)
        }
    })
}

pub fn reopen_spool_write(id: &str, name: &str) -> CoreResult<File> {
    attempt(|| {
        if !is_id(id) || !is_leaf(name) {
            return Err(EINVAL);
        }
        let dir = open_job(id)?;
        OpenOptions::new()
            .write(true)
            .open(dir.join(name))
            .map_err(|_| EIO)
    })
}

pub fn present_in_job(id: &str, name: &str) -> bool {
    let Ok(dir) = open_job(id) else { return false };
    dir.join(name).exists()
}

pub fn spawn_detached(argv: &[String]) -> CoreResult<()> {
    attempt(|| {
        if argv.is_empty() {
            return Err(EINVAL);
        }
        // Prevent the detached worker from inheriting our caller's piped
        // stdin/stdout/stderr handles (otherwise callers like `Bun.spawn` or
        // `subprocess.run` waiting for EOF on `start`'s stdout hang until the
        // detached worker exits).
        unsafe {
            for std_id in [STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE] {
                let h = GetStdHandle(std_id);
                if !h.is_null() && h != INVALID_HANDLE_VALUE {
                    SetHandleInformation(h, HANDLE_FLAG_INHERIT, 0);
                }
            }
        }
        Command::new(&argv[0])
            .args(&argv[1..])
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .creation_flags(CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP)
            .spawn()
            .map_err(|_| EIO)?;
        Ok(())
    })
}

pub fn enqueue(id: &str, text: &str, close_after: bool, limit: usize) -> CoreResult<usize> {
    attempt(|| {
        if !is_id(id) || limit > TEXT_MAX {
            return Err(EINVAL);
        }
        let dir = open_job(id)?;
        let mut file = open_locked_file(&dir.join("input.queue"), false)?;
        if dir.join("input.closed").exists() {
            return Err(EPIPE);
        }
        let size = file.metadata().map_err(|_| EIO)?.len() as usize;
        let data = text.as_bytes();
        if size + data.len() > limit {
            return Err(ENOSPC);
        }
        if !data.is_empty() {
            file.seek(SeekFrom::End(0)).map_err(|_| EIO)?;
            file.write_all(data).map_err(|_| EIO)?;
        }
        if close_after {
            let _ = OpenOptions::new()
                .write(true)
                .create_new(true)
                .open(dir.join("input.closed"));
        }
        Ok(size + data.len())
    })
}

pub fn dequeue(id: &str, limit: usize) -> CoreResult<Vec<u8>> {
    attempt(|| {
        if !is_id(id) || limit > TEXT_MAX {
            return Err(EINVAL);
        }
        let dir = open_job(id)?;
        let mut file = open_locked_file(&dir.join("input.queue"), false)?;
        let size = file.metadata().map_err(|_| EIO)?.len() as usize;
        if size > limit {
            return Err(EFBIG);
        }
        let mut out = Vec::with_capacity(size + 1);
        out.push(if dir.join("input.closed").exists() {
            b'C'
        } else {
            b'O'
        });
        file.seek(SeekFrom::Start(0)).map_err(|_| EIO)?;
        file.read_to_end(&mut out).map_err(|_| EIO)?;
        if size > 0 {
            file.set_len(0).map_err(|_| EIO)?;
        }
        Ok(out)
    })
}

pub fn remove_job(id: &str) -> CoreResult<()> {
    attempt(|| {
        let dir = open_job(id)?;
        if dir.join(".lease").exists() {
            let _f = open_locked_file(&dir.join(".lease"), true).map_err(|_| EBUSY)?;
        }
        fs::remove_dir_all(&dir).map_err(|_| EIO)
    })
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
        let (root, _) = open_root()?;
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
        let dir = open_job(id)?;
        Ok(match read_file(&dir.join(name), limit)? {
            Some(b) => String::from_utf8_lossy(&b).into_owned(),
            None => String::new(),
        })
    })
}

pub fn probe_lease(id: &str) -> CoreResult<bool> {
    attempt(|| {
        let dir = open_job(id)?;
        let lease_path = dir.join(".lease");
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

#[allow(dead_code)]
fn _handle_of(f: &File) -> HANDLE {
    f.as_raw_handle() as HANDLE
}
