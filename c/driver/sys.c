#if !defined(_WIN32)
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#endif

#include "jev_sys.h"

#include <errno.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>

uint64_t jev_sys_now_ms(void) {
    return (uint64_t)GetTickCount64();
}

void jev_sys_sleep_ms(uint64_t ms) {
    if (ms == 0u) return;
    while (ms > 0u) {
        DWORD chunk = ms > 60000u ? 60000u : (DWORD)ms;
        Sleep(chunk);
        ms -= chunk;
    }
}
#else
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

void jev_sys_close_quietly(int fd) {
    if (fd >= 0) {
        (void)close(fd);
    }
}

int jev_sys_openat(int dir, const char *name, int flags, unsigned int mode, int *out_errno) {
    if (!name) {
        if (out_errno) *out_errno = EINVAL;
        return -1;
    }
    for (;;) {
        int rc = openat(dir, name, flags, mode);
        if (rc >= 0) return rc;
        int e = errno;
        if (e != EINTR) {
            if (out_errno) *out_errno = e;
            return -1;
        }
    }
}

#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
static atomic_bool g_no_openat2 = false;
#endif

int jev_sys_open_no_symlinks(int dir, const char *path, int flags, int *out_errno) {
    if (!path) {
        if (out_errno) *out_errno = EINVAL;
        return -1;
    }
#if defined(__APPLE__) && defined(O_NOFOLLOW_ANY)
    int mac_flags = (flags & ~O_NOFOLLOW) | O_NOFOLLOW_ANY;
    return jev_sys_openat(dir, path, mac_flags, 0u, out_errno);
#elif defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
    if (atomic_load_explicit(&g_no_openat2, memory_order_relaxed)) {
        if (out_errno) *out_errno = ENOSYS;
        return -1;
    }
    struct open_how_compat {
        uint64_t flags;
        uint64_t mode;
        uint64_t resolve;
    };
    const long k_sys_openat2 = 437;
    const uint64_t k_resolve_no_symlinks = 0x04u;
    struct open_how_compat how = {
        .flags = (uint64_t)(unsigned int)flags,
        .mode = 0u,
        .resolve = k_resolve_no_symlinks,
    };
    for (;;) {
        long rc = syscall(k_sys_openat2, dir, path, &how, sizeof(how));
        if (rc >= 0) return (int)rc;
        int e = errno;
        if (e == EINTR) continue;
        if (e == ENOSYS || e == EPERM) {
            atomic_store_explicit(&g_no_openat2, true, memory_order_relaxed);
        }
        if (out_errno) *out_errno = e;
        return -1;
    }
#else
    (void)dir;
    (void)flags;
    if (out_errno) *out_errno = ENOSYS;
    return -1;
#endif
}

bool jev_sys_mkdirat(int dir, const char *name, mode_t mode, int *out_errno) {
    if (!name) {
        if (out_errno) *out_errno = EINVAL;
        return false;
    }
    if (mkdirat(dir, name, mode) < 0) {
        if (out_errno) *out_errno = errno;
        return false;
    }
    return true;
}

bool jev_sys_unlinkat(int dir, const char *name, int flags, int *out_errno) {
    if (!name) {
        if (out_errno) *out_errno = EINVAL;
        return false;
    }
    if (unlinkat(dir, name, flags) < 0) {
        if (out_errno) *out_errno = errno;
        return false;
    }
    return true;
}

bool jev_sys_renameat(int from, const char *a, int to, const char *b, int *out_errno) {
    if (!a || !b) {
        if (out_errno) *out_errno = EINVAL;
        return false;
    }
    if (renameat(from, a, to, b) < 0) {
        if (out_errno) *out_errno = errno;
        return false;
    }
    return true;
}

bool jev_sys_linkat(int from, const char *a, int to, const char *b, int *out_errno) {
    if (!a || !b) {
        if (out_errno) *out_errno = EINVAL;
        return false;
    }
    if (linkat(from, a, to, b, 0) < 0) {
        if (out_errno) *out_errno = errno;
        return false;
    }
    return true;
}

int jev_sys_flock(int fd, int how, int *out_errno) {
    for (;;) {
        if (flock(fd, how) == 0) return 1;
        int e = errno;
        if (e == EINTR) continue;
        if ((how & LOCK_NB) != 0 && (e == EWOULDBLOCK || e == EAGAIN)) {
            return 0;
        }
        if (out_errno) *out_errno = e;
        return -1;
    }
}

bool jev_sys_fstat(int fd, struct stat *out_st, int *out_errno) {
    memset(out_st, 0, sizeof(*out_st));
    if (fstat(fd, out_st) < 0) {
        if (out_errno) *out_errno = errno;
        return false;
    }
    return true;
}

bool jev_sys_fsync(int fd, int *out_errno) {
    for (;;) {
        if (fsync(fd) == 0) return true;
        int e = errno;
        if (e != EINTR) {
            if (out_errno) *out_errno = e;
            return false;
        }
    }
}

bool jev_sys_set_cloexec(int fd, int *out_errno) {
    int cur = fcntl(fd, F_GETFD);
    if (cur < 0) {
        if (out_errno) *out_errno = errno;
        return false;
    }
    if (fcntl(fd, F_SETFD, cur | FD_CLOEXEC) < 0) {
        if (out_errno) *out_errno = errno;
        return false;
    }
    return true;
}

bool jev_sys_set_nonblock(int fd, int *out_errno) {
    int cur = fcntl(fd, F_GETFL);
    if (cur < 0) {
        if (out_errno) *out_errno = errno;
        return false;
    }
    if (fcntl(fd, F_SETFL, cur | O_NONBLOCK) < 0) {
        if (out_errno) *out_errno = errno;
        return false;
    }
    return true;
}

bool jev_sys_pipe_cloexec(int out_fds[2], int *out_errno) {
    int fds[2] = { -1, -1 };
    if (pipe(fds) < 0) {
        if (out_errno) *out_errno = errno;
        return false;
    }
    if (!jev_sys_set_cloexec(fds[0], out_errno) || !jev_sys_set_cloexec(fds[1], out_errno)) {
        jev_sys_close_quietly(fds[0]);
        jev_sys_close_quietly(fds[1]);
        return false;
    }
    out_fds[0] = fds[0];
    out_fds[1] = fds[1];
    return true;
}

void jev_sys_kill_group(pid_t pid, int sig) {
    if (pid > 0) {
        (void)kill(-pid, sig);
    }
}

pid_t jev_sys_waitpid(pid_t pid, bool block, int *out_status, int *out_errno) {
    int status = 0;
    int flags = block ? 0 : WNOHANG;
    for (;;) {
        pid_t rc = waitpid(pid, &status, flags);
        if (rc >= 0) {
            if (out_status) *out_status = status;
            return rc;
        }
        int e = errno;
        if (e != EINTR) {
            if (out_errno) *out_errno = e;
            return (pid_t)-1;
        }
    }
}

int32_t jev_sys_exit_code(int status) {
    if (WIFEXITED(status)) {
        return (int32_t)WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + (int32_t)WTERMSIG(status);
    }
    return 1;
}

uint64_t jev_sys_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * UINT64_C(1000) + (uint64_t)(ts.tv_nsec / 1000000L);
}

void jev_sys_sleep_ms(uint64_t ms) {
    if (ms == 0u) return;
    struct timespec req;
    req.tv_sec = (time_t)(ms / 1000u);
    req.tv_nsec = (long)((ms % 1000u) * 1000000u);
    struct timespec rem;
    while (nanosleep(&req, &rem) < 0 && errno == EINTR) {
        req = rem;
    }
}
#endif
