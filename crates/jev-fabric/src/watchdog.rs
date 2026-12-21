//! Owner crash watchdog (`src/proc/watchdog.ts`).
//!
//! On Unix, spawns one small `/bin/sh` process in its own process group holding
//! the read end of a pipe whose only writer is this process (with `O_CLOEXEC`).
//! If this process dies abruptly (`SIGKILL`), EOF on the pipe causes the
//! watchdog to SIGTERM -> sleep 0.5 -> SIGKILL all listed process groups and
//! `exec <self> --RTS __session-reaper <dir>...`.
//!
//! On Windows, every supervised child is already attached to a Job Object with
//! `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`, so abrupt parent death terminates
//! children immediately.

#[cfg(unix)]
mod imp {
    use std::collections::BTreeSet;
    use std::fs::File;
    use std::io::Write;
    use std::os::unix::io::{FromRawFd, IntoRawFd};
    use std::os::unix::process::CommandExt;
    use std::process::{Command, Stdio};
    use std::sync::{Arc, Mutex};

    const SCRIPT: &str = "\
trap '' HUP INT
g=''
while IFS= read -r l; do
  case $l in
    +*) g=\"$g ${l#+}\" ;;
    -*) n=''; for x in $g; do [ \"$x\" = \"${l#-}\" ] || n=\"$n $x\"; done; g=$n ;;
  esac
done
[ -n \"$g\" ] || exit 0
for x in $g; do kill -s TERM -- \"-${x%%:*}\" 2>/dev/null; done
sleep 0.5
for x in $g; do kill -s KILL -- \"-${x%%:*}\" 2>/dev/null; done
for x in $g; do set -- \"$@\" \"${x#*:}\"; done
exec \"$@\"";

    struct Inner {
        reaper: Vec<String>,
        listed: BTreeSet<String>,
        writer: Option<File>,
        started: bool,
    }

    pub struct Watchdog {
        inner: Arc<Mutex<Inner>>,
    }

    impl Watchdog {
        pub fn new(reaper: Vec<String>) -> Self {
            Self {
                inner: Arc::new(Mutex::new(Inner {
                    reaper,
                    listed: BTreeSet::new(),
                    writer: None,
                    started: false,
                })),
            }
        }

        fn start_locked(inner_arc: &Arc<Mutex<Inner>>, g: &mut Inner) {
            g.started = true;
            let Ok((r, mut w)) = crate::proc::create_pipe() else {
                g.writer = None;
                return;
            };
            let r_fd = r.into_raw_fd();
            // Clear CLOEXEC on read end so /bin/sh inherits stdin, keep CLOEXEC on write end.
            unsafe {
                let flags = libc::fcntl(r_fd, libc::F_GETFD);
                if flags >= 0 {
                    libc::fcntl(r_fd, libc::F_SETFD, flags & !libc::FD_CLOEXEC);
                }
            }
            let r_stdio = unsafe { Stdio::from_raw_fd(r_fd) };
            let mut cmd = Command::new("/bin/sh");
            cmd.arg("-c")
                .arg(SCRIPT)
                .arg("jev-fabric-watchdog")
                .args(&g.reaper)
                .stdin(r_stdio)
                .stdout(Stdio::null())
                .stderr(Stdio::null());
            unsafe {
                cmd.pre_exec(|| {
                    libc::setpgid(0, 0);
                    Ok(())
                });
            }
            match cmd.spawn() {
                Ok(mut child) => {
                    let mut ok = true;
                    for entry in &g.listed {
                        if writeln!(w, "+{}", entry).is_err() {
                            ok = false;
                            break;
                        }
                    }
                    g.writer = if ok { Some(w) } else { None };
                    let arc = Arc::clone(inner_arc);
                    std::thread::spawn(move || {
                        let _ = child.wait();
                        let mut st = arc.lock().unwrap_or_else(|e| e.into_inner());
                        st.started = false;
                        st.writer = None;
                    });
                }
                Err(_) => {
                    g.writer = None;
                }
            }
        }

        fn send_locked(g: &mut Inner, line: &str) {
            if let Some(w) = g.writer.as_mut() {
                if writeln!(w, "{}", line).is_err() {
                    g.writer = None;
                    g.started = false;
                }
            }
        }

        pub fn add(&self, pgid: u32, dir: &str) {
            let entry = format!("{}:{}", pgid, dir);
            let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
            g.listed.insert(entry.clone());
            if !g.started {
                Self::start_locked(&self.inner, &mut g);
            } else {
                Self::send_locked(&mut g, &format!("+{}", entry));
            }
        }

        pub fn remove(&self, pgid: u32, dir: &str) {
            let entry = format!("{}:{}", pgid, dir);
            let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
            if !g.listed.remove(&entry) {
                return;
            }
            if g.writer.is_none() && !g.listed.is_empty() {
                Self::start_locked(&self.inner, &mut g);
            } else {
                Self::send_locked(&mut g, &format!("-{}", entry));
            }
        }

        pub fn close(&self) {
            let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
            g.writer = None;
        }
    }
}

#[cfg(windows)]
mod imp {
    pub struct Watchdog;

    impl Watchdog {
        pub fn new(_reaper: Vec<String>) -> Self {
            Self
        }

        pub fn add(&self, _pgid: u32, _dir: &str) {}
        pub fn remove(&self, _pgid: u32, _dir: &str) {}
        pub fn close(&self) {}
    }
}

pub use imp::Watchdog;
