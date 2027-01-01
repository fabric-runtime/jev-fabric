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

#include "jev_proc.h"
#include "jev_streams.h"
#include "jev_sys.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* =========================================================================
 * POSIX Process-Group Supervisor (port of crates/jev-fabric/src/proc/unix.rs)
 * ========================================================================= */

#define PROC_ARGS_MAX        ((size_t)64u)
#define PROC_JOBS_MAX        ((size_t)32u)
#define PROC_ARG_BYTES_MAX   ((size_t)4096u)
#define PROC_TEXT_INPUT_MAX  ((size_t)131072u)
#define PROC_BYTES_INPUT_MAX ((size_t)67108864u)
#define PROC_LIMIT_MAX       ((size_t)16777220u)
#define PROC_CWD_MAX         ((size_t)4096u)
#define PROC_TIMEOUT_EXIT    ((int32_t)124)
#define PROC_TERM_GRACE_MS   UINT64_C(500)
#define PROC_DRAIN_GRACE_MS  UINT64_C(100)
#define PROC_BACKSTOP_MS     UINT64_C(50)

static atomic_int g_scope_state = 0; /* 0 = uninit, 1 = initializing, 2 = ready */
static atomic_int g_interrupt = 0;
static atomic_size_t g_running = 0u;
static atomic_int g_wake_r = -1;
static atomic_int g_wake_w = -1;

static void on_signal(int sig) {
    int saved = errno;
    if (sig == SIGINT || sig == SIGTERM) {
        atomic_store_explicit(&g_interrupt, sig, memory_order_seq_cst);
    }
    int w = atomic_load_explicit(&g_wake_w, memory_order_relaxed);
    if (w >= 0) {
        uint8_t b = 1u;
        ssize_t ignored = write(w, &b, 1u);
        (void)ignored;
    }
    errno = saved;
}

void jev_proc_install_signal_scope(void) {
    if (atomic_load_explicit(&g_scope_state, memory_order_acquire) == 2) {
        return;
    }
    int expected = 0;
    if (atomic_compare_exchange_strong_explicit(
            &g_scope_state, &expected, 1,
            memory_order_acq_rel, memory_order_acquire)) {
        int pfds[2] = { -1, -1 };
        int err_no = 0;
        if (jev_sys_pipe_cloexec(pfds, &err_no)) {
            (void)jev_sys_set_nonblock(pfds[0], &err_no);
            (void)jev_sys_set_nonblock(pfds[1], &err_no);
            atomic_store_explicit(&g_wake_w, pfds[1], memory_order_release);
            atomic_store_explicit(&g_wake_r, pfds[0], memory_order_release);
        }
        (void)signal(SIGPIPE, SIG_IGN);
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_signal;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        (void)sigaction(SIGINT, &sa, NULL);
        (void)sigaction(SIGTERM, &sa, NULL);
        (void)sigaction(SIGCHLD, &sa, NULL);
        atomic_store_explicit(&g_scope_state, 2, memory_order_release);
    } else {
        while (atomic_load_explicit(&g_scope_state, memory_order_acquire) != 2) {
            /* wait for concurrent initializer */
        }
    }
}

void jev_proc_cancel_scope(void) {
    jev_proc_install_signal_scope();
    atomic_store_explicit(&g_interrupt, SIGTERM, memory_order_seq_cst);
    int w = atomic_load_explicit(&g_wake_w, memory_order_relaxed);
    if (w >= 0) {
        uint8_t b = 1u;
        ssize_t ignored = write(w, &b, 1u);
        (void)ignored;
    }
}

bool jev_proc_launchable(void) {
    return atomic_load_explicit(&g_interrupt, memory_order_seq_cst) == 0;
}

bool jev_proc_stdin_available(void) {
    return fcntl(0, F_GETFL) >= 0;
}

bool jev_proc_create_pipe(jev_fd_t *out_r, jev_fd_t *out_w, jev_err_t *err) {
    if (out_r) *out_r = JEV_INVALID_FD;
    if (out_w) *out_w = JEV_INVALID_FD;
    if (!out_r || !out_w) {
        jev_err_set(err, EINVAL, "native pipe failed");
        return false;
    }
    int fds[2] = { -1, -1 };
    int err_no = 0;
    if (!jev_sys_pipe_cloexec(fds, &err_no)) {
        jev_err_set(err, (int32_t)err_no, "native pipe failed");
        return false;
    }
    *out_r = (jev_fd_t)fds[0];
    *out_w = (jev_fd_t)fds[1];
    return true;
}

void jev_proc_raw_free(jev_proc_raw_t *raw) {
    if (!raw) return;
    free(raw->stdout_bytes);
    free(raw->stderr_bytes);
    raw->stdout_bytes = NULL;
    raw->stdout_len = 0u;
    raw->stderr_bytes = NULL;
    raw->stderr_len = 0u;
    raw->code = 0;
    raw->flags = 0u;
}

void jev_supervise_init(jev_supervise_t *s,
                        const char *const *argv,
                        size_t argc,
                        uint64_t timeout_ms) {
    memset(s, 0, sizeof(*s));
    s->argv = argv;
    s->argc = argc;
    s->cwd = "";
    s->cwd_len = 0u;
    s->timeout_ms = timeout_ms;
    s->timeout_max = JEV_PROC_TIMEOUT_MAX_MS;
    s->ring_bytes = JEV_PROC_RING;
    s->limit = JEV_PROC_TAIL;
    s->stdin_file = JEV_INVALID_FD;
    s->log_out = JEV_INVALID_FD;
    s->log_err = JEV_INVALID_FD;
}

static void drain_wake(void) {
    int r = atomic_load_explicit(&g_wake_r, memory_order_relaxed);
    if (r < 0) return;
    uint8_t buf[64];
    for (;;) {
        ssize_t rc = read(r, buf, sizeof(buf));
        if (rc <= 0) break;
    }
}

/* ---- Bounded tail ring buffer ------------------------------------------- */

typedef struct tail_ring {
    uint8_t *buf;
    size_t limit;
    size_t total;
    bool cut;
    uint8_t _pad[7];
} tail_ring_t;

static void tail_init(tail_ring_t *t, size_t limit) {
    t->buf = NULL;
    t->limit = limit;
    t->total = 0u;
    t->cut = false;
    memset(t->_pad, 0, sizeof(t->_pad));
}

static void tail_free(tail_ring_t *t) {
    free(t->buf);
    t->buf = NULL;
    t->total = 0u;
}

static void tail_push(tail_ring_t *t, const uint8_t *data, size_t len) {
    if (len == 0u || !data) return;
    if (!t->buf) {
        t->buf = (uint8_t *)jev_xcalloc(t->limit, 1u);
    }
    if (t->total > t->limit || len > t->limit - t->total) {
        t->cut = true;
    }
    size_t i = 0u;
    while (i < len) {
        size_t at = t->total % t->limit;
        size_t rem = len - i;
        size_t room = t->limit - at;
        size_t n = rem < room ? rem : room;
        memcpy(t->buf + at, data + i, n);
        i += n;
        t->total += n;
    }
}

static uint8_t *tail_take(tail_ring_t *t, size_t *out_len) {
    if (t->total == 0u || !t->buf) {
        tail_free(t);
        *out_len = 0u;
        uint8_t *empty = (uint8_t *)jev_xmalloc(1u);
        empty[0] = 0u;
        return empty;
    }
    if (t->total <= t->limit) {
        size_t n = t->total;
        uint8_t *out = (uint8_t *)jev_xmalloc(n + 1u);
        memcpy(out, t->buf, n);
        out[n] = 0u;
        tail_free(t);
        *out_len = n;
        return out;
    }
    size_t at = t->total % t->limit;
    size_t first = t->limit - at;
    uint8_t *out = (uint8_t *)jev_xmalloc(t->limit + 1u);
    memcpy(out, t->buf + at, first);
    if (at > 0u) {
        memcpy(out + first, t->buf, at);
    }
    out[t->limit] = 0u;
    size_t n = t->limit;
    tail_free(t);
    *out_len = n;
    return out;
}

/* ---- Spool writer (plain 1 MiB or rolling ring) ------------------------- */

static bool pwrite_all_fd(int fd, const uint8_t *data, size_t len, uint64_t offset, int *out_errno) {
    size_t used = 0u;
    while (used < len) {
        ssize_t rc = pwrite(fd, data + used, len - used, (off_t)(offset + (uint64_t)used));
        if (rc < 0) {
            int e = errno;
            if (e == EINTR) continue;
            if (out_errno) *out_errno = e;
            return false;
        }
        if (rc == 0) {
            if (out_errno) *out_errno = EIO;
            return false;
        }
        used += (size_t)rc;
    }
    return true;
}

static void put_le64(uint8_t dst[8], uint64_t v) {
    dst[0] = (uint8_t)(v & UINT64_C(0xFF));
    dst[1] = (uint8_t)((v >> 8u) & UINT64_C(0xFF));
    dst[2] = (uint8_t)((v >> 16u) & UINT64_C(0xFF));
    dst[3] = (uint8_t)((v >> 24u) & UINT64_C(0xFF));
    dst[4] = (uint8_t)((v >> 32u) & UINT64_C(0xFF));
    dst[5] = (uint8_t)((v >> 40u) & UINT64_C(0xFF));
    dst[6] = (uint8_t)((v >> 48u) & UINT64_C(0xFF));
    dst[7] = (uint8_t)((v >> 56u) & UINT64_C(0xFF));
}

typedef struct spool_writer {
    uint64_t ring_bytes;
    uint64_t logged;
    int fd;
    int error_code;
    bool rolling;
    bool has_error;
    uint8_t _pad[6];
} spool_writer_t;

static void spool_writer_init(spool_writer_t *w, jev_fd_t handle, bool rolling, uint64_t ring_bytes) {
    uint64_t clamped = ring_bytes;
    if (clamped < JEV_PROC_RING) clamped = JEV_PROC_RING;
    if (clamped > JEV_SPOOL_RING_MAX) clamped = JEV_SPOOL_RING_MAX;
    w->ring_bytes = clamped;
    w->logged = 0u;
    w->fd = jev_fd_valid(handle) ? (int)handle : -1;
    w->error_code = 0;
    w->rolling = rolling;
    w->has_error = false;
    memset(w->_pad, 0, sizeof(w->_pad));
}

static void spool_writer_write_head(spool_writer_t *w, uint64_t flags) {
    if (w->fd < 0) return;
    uint8_t h[16];
    put_le64(h, w->logged);
    put_le64(h + 8u, flags);
    int e = 0;
    if (!pwrite_all_fd(w->fd, h, sizeof(h), 0u, &e)) {
        w->has_error = true;
        w->error_code = e != 0 ? e : EIO;
    }
}

static void spool_writer_write(spool_writer_t *w, const uint8_t *data, size_t len) {
    if (w->fd < 0 || w->has_error || len == 0u) return;
    if (w->rolling) {
        uint64_t ring = w->ring_bytes;
        size_t i = 0u;
        while (i < len) {
            uint64_t at = w->logged % ring;
            uint64_t room = ring - at;
            size_t rem = len - i;
            size_t n = (uint64_t)rem < room ? rem : (size_t)room;
            int e = 0;
            if (!pwrite_all_fd(w->fd, data + i, n, JEV_PROC_RING_HEAD + at, &e)) {
                w->has_error = true;
                w->error_code = e != 0 ? e : EIO;
                return;
            }
            w->logged += (uint64_t)n;
            i += n;
        }
        spool_writer_write_head(w, 0u);
        return;
    }
    if (w->logged >= (uint64_t)JEV_PROC_SPOOL_LIMIT) return;
    size_t room = (size_t)((uint64_t)JEV_PROC_SPOOL_LIMIT - w->logged);
    size_t n = len < room ? len : room;
    int e = 0;
    if (!pwrite_all_fd(w->fd, data, n, w->logged, &e)) {
        w->has_error = true;
        w->error_code = e != 0 ? e : EIO;
        return;
    }
    w->logged += (uint64_t)n;
}

static void spool_writer_finish(spool_writer_t *w) {
    if (w->rolling && w->fd >= 0) {
        spool_writer_write_head(w, 1u);
    }
    jev_sys_close_quietly(w->fd);
    w->fd = -1;
}

/* ---- Request validation & spawning -------------------------------------- */

static size_t arg_length(const jev_supervise_t *s, size_t idx) {
    if (s->arg_lens) return s->arg_lens[idx];
    return s->argv[idx] ? strlen(s->argv[idx]) : 0u;
}

static bool validate_request(const jev_supervise_t *s, bool has_stdin_file) {
    size_t input_max = s->bytes_input ? PROC_BYTES_INPUT_MAX : PROC_TEXT_INPUT_MAX;
    if (s->cwd_len > PROC_CWD_MAX) return false;
    if (s->cwd_len > 0u) {
        if (!s->cwd) return false;
        if (memchr(s->cwd, '\0', s->cwd_len) != NULL) return false;
        if (s->cwd[0] != '/') return false;
    }
    if (s->argc == 0u || s->argc > PROC_ARGS_MAX || !s->argv) return false;
    if (!s->argv[0] || arg_length(s, 0u) == 0u) return false;
    for (size_t i = 0u; i < s->argc; i++) {
        if (!s->argv[i]) return false;
        size_t len = arg_length(s, i);
        if (len > PROC_ARG_BYTES_MAX) return false;
        if (len > 0u && memchr(s->argv[i], '\0', len) != NULL) return false;
    }
    if (s->input_len > input_max) return false;
    if (s->input_len > 0u && !s->input) return false;
    if (s->limit < 1u || s->limit > PROC_LIMIT_MAX) return false;
    if (has_stdin_file && s->inherit_stdin) return false;
    if (s->timeout_ms < 1u || s->timeout_ms > s->timeout_max) return false;
    return true;
}

static char *resolve_in_path(const char *prog, const jev_env_pair_t *env, size_t env_count) {
    const char *path_val = "";
    for (size_t i = 0u; i < env_count; i++) {
        if (env[i].key && strcmp(env[i].key, "PATH") == 0) {
            path_val = env[i].value ? env[i].value : "";
            break;
        }
    }
    size_t prog_len = strlen(prog);
    const char *p = path_val;
    while (*p != '\0') {
        const char *colon = strchr(p, ':');
        size_t dir_len = colon ? (size_t)(colon - p) : strlen(p);
        if (dir_len > 0u) {
            size_t total = dir_len + 1u + prog_len;
            char *cand = (char *)jev_xmalloc(total + 1u);
            memcpy(cand, p, dir_len);
            cand[dir_len] = '/';
            memcpy(cand + dir_len + 1u, prog, prog_len);
            cand[total] = '\0';
            if (access(cand, X_OK) == 0) {
                return cand;
            }
            free(cand);
        }
        if (!colon) break;
        p = colon + 1;
    }
    return NULL;
}

static pid_t spawn_in_group(const jev_supervise_t *s,
                            int in_r,
                            int out_w,
                            int err_w,
                            int *out_errno) {
    char **arg_ptrs = (char **)jev_xcalloc(s->argc + 1u, sizeof(char *));
    for (size_t i = 0u; i < s->argc; i++) {
        size_t len = arg_length(s, i);
        arg_ptrs[i] = jev_xstrndup(s->argv[i], len);
    }
    arg_ptrs[s->argc] = NULL;

    char *c_cwd = (s->cwd_len > 0u) ? jev_xstrndup(s->cwd, s->cwd_len) : NULL;

    char **env_ptrs = NULL;
    char *resolved_prog = NULL;
    if (s->has_env) {
        if (s->env_count > 0u && !s->env) {
            *out_errno = EINVAL;
            goto fail_alloc;
        }
        env_ptrs = (char **)jev_xcalloc(s->env_count + 1u, sizeof(char *));
        for (size_t i = 0u; i < s->env_count; i++) {
            const char *k = s->env[i].key;
            const char *v = s->env[i].value;
            if (!k || !v) {
                *out_errno = EINVAL;
                goto fail_alloc;
            }
            size_t kl = strlen(k);
            size_t vl = strlen(v);
            char *kv = (char *)jev_xmalloc(kl + 1u + vl + 1u);
            memcpy(kv, k, kl);
            kv[kl] = '=';
            memcpy(kv + kl + 1u, v, vl);
            kv[kl + 1u + vl] = '\0';
            env_ptrs[i] = kv;
        }
        env_ptrs[s->env_count] = NULL;

        if (strchr(arg_ptrs[0], '/') == NULL) {
            resolved_prog = resolve_in_path(arg_ptrs[0], s->env, s->env_count);
            if (!resolved_prog) {
                *out_errno = ENOENT;
                goto fail_alloc;
            }
        } else {
            resolved_prog = jev_xstrdup(arg_ptrs[0]);
        }
    }

    int err_pipe[2] = { -1, -1 };
    if (!jev_sys_pipe_cloexec(err_pipe, out_errno)) {
        goto fail_alloc;
    }
    if (err_pipe[1] <= 2) {
        int moved = fcntl(err_pipe[1], F_DUPFD_CLOEXEC, 3);
        if (moved < 0) {
            *out_errno = errno;
            jev_sys_close_quietly(err_pipe[0]);
            jev_sys_close_quietly(err_pipe[1]);
            goto fail_alloc;
        }
        jev_sys_close_quietly(err_pipe[1]);
        err_pipe[1] = moved;
    }

    pid_t pid = fork();
    if (pid < 0) {
        *out_errno = errno;
        jev_sys_close_quietly(err_pipe[0]);
        jev_sys_close_quietly(err_pipe[1]);
        goto fail_alloc;
    }

    if (pid == 0) {
        close(err_pipe[0]);
        if (s->session) {
            if (setsid() < 0) {
                (void)setpgid(0, 0);
            }
        } else {
            (void)setpgid(0, 0);
        }

        sigset_t empty;
        sigemptyset(&empty);
        (void)sigprocmask(SIG_SETMASK, &empty, NULL);
        (void)signal(SIGINT, SIG_DFL);
        (void)signal(SIGTERM, SIG_DFL);
        (void)signal(SIGPIPE, SIG_DFL);
        (void)signal(SIGCHLD, SIG_DFL);

        /* Avoid clobbering out_w/err_w if stdin/stdout were closed before spawn. */
        if (out_w == 0) {
            int nfd = dup(out_w);
            if (nfd >= 0) out_w = nfd;
        }
        if (err_w == 0 || err_w == 1) {
            int nfd = dup(err_w);
            if (nfd >= 0) err_w = nfd;
        }

        if (!s->inherit_stdin && in_r >= 0) {
            if (in_r != 0) {
                (void)dup2(in_r, 0);
            } else {
                (void)fcntl(0, F_SETFD, 0);
            }
        }
        if (out_w != 1) {
            (void)dup2(out_w, 1);
        } else {
            (void)fcntl(1, F_SETFD, 0);
        }
        if (err_w != 2) {
            (void)dup2(err_w, 2);
        } else {
            (void)fcntl(2, F_SETFD, 0);
        }
        if (!s->inherit_stdin && in_r > 2) close(in_r);
        if (out_w > 2) close(out_w);
        if (err_w > 2) close(err_w);

        if (c_cwd) {
            if (chdir(c_cwd) != 0) {
                int32_t ce = (int32_t)errno;
                ssize_t ignored = write(err_pipe[1], &ce, sizeof(ce));
                (void)ignored;
                _exit(127);
            }
        }

        if (s->has_env && resolved_prog && env_ptrs) {
            execve(resolved_prog, arg_ptrs, env_ptrs);
        } else {
            execvp(arg_ptrs[0], arg_ptrs);
        }
        int32_t ce = (int32_t)errno;
        ssize_t ignored = write(err_pipe[1], &ce, sizeof(ce));
        (void)ignored;
        _exit(127);
    }

    if (!s->session) {
        (void)setpgid(pid, pid);
    }
    jev_sys_close_quietly(err_pipe[1]);

    uint8_t err_buf[4] = { 0u, 0u, 0u, 0u };
    size_t got = 0u;
    while (got < sizeof(err_buf)) {
        ssize_t rc = read(err_pipe[0], err_buf + got, sizeof(err_buf) - got);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (rc == 0) break;
        got += (size_t)rc;
    }
    jev_sys_close_quietly(err_pipe[0]);

    for (size_t i = 0u; i < s->argc; i++) free(arg_ptrs[i]);
    free(arg_ptrs);
    free(c_cwd);
    if (env_ptrs) {
        for (size_t i = 0u; i < s->env_count; i++) free(env_ptrs[i]);
        free(env_ptrs);
    }
    free(resolved_prog);

    if (got == sizeof(err_buf)) {
        int32_t child_errno = 0;
        memcpy(&child_errno, err_buf, sizeof(child_errno));
        int wait_st = 0;
        int wait_err = 0;
        (void)jev_sys_waitpid(pid, true, &wait_st, &wait_err);
        *out_errno = (int)child_errno;
        return (pid_t)-1;
    }
    return pid;

fail_alloc:
    for (size_t i = 0u; i < s->argc; i++) free(arg_ptrs[i]);
    free(arg_ptrs);
    free(c_cwd);
    if (env_ptrs) {
        for (size_t i = 0u; i < s->env_count; i++) free(env_ptrs[i]);
        free(env_ptrs);
    }
    free(resolved_prog);
    return (pid_t)-1;
}

bool jev_proc_supervise_bytes(jev_supervise_t *s,
                              jev_proc_raw_t *out,
                              jev_err_t *err) {
    if (out) {
        memset(out, 0, sizeof(*out));
    }
    if (!s || !out) {
        jev_err_set(err, EINVAL, JEV_PROC_FAILED);
        return false;
    }

    jev_proc_install_signal_scope();

    /* Take ownership of passed OS handles immediately so every exit path closes them. */
    jev_fd_t stdin_file = s->stdin_file;
    jev_fd_t log_out = s->log_out;
    jev_fd_t log_err = s->log_err;
    s->stdin_file = JEV_INVALID_FD;
    s->log_out = JEV_INVALID_FD;
    s->log_err = JEV_INVALID_FD;

    spool_writer_t out_spool;
    spool_writer_t err_spool;
    spool_writer_init(&out_spool, log_out, s->rolling, s->ring_bytes);
    spool_writer_init(&err_spool, log_err, s->rolling, s->ring_bytes);

    bool has_stdin_file = jev_fd_valid(stdin_file);
    if (!validate_request(s, has_stdin_file)) {
        if (has_stdin_file) jev_sys_close_quietly((int)stdin_file);
        spool_writer_finish(&out_spool);
        spool_writer_finish(&err_spool);
        jev_err_set(err, EINVAL, JEV_PROC_FAILED);
        return false;
    }

    if (atomic_fetch_add_explicit(&g_running, 1u, memory_order_seq_cst) >= PROC_JOBS_MAX) {
        atomic_fetch_sub_explicit(&g_running, 1u, memory_order_seq_cst);
        if (has_stdin_file) jev_sys_close_quietly((int)stdin_file);
        spool_writer_finish(&out_spool);
        spool_writer_finish(&err_spool);
        jev_err_set(err, EAGAIN, JEV_PROC_FAILED);
        return false;
    }

    int in_r = -1;
    int in_w = -1;
    int out_r = -1;
    int out_w = -1;
    int err_r = -1;
    int err_w = -1;
    int fail_errno = 0;

    if (atomic_load_explicit(&g_interrupt, memory_order_seq_cst) != 0) {
        fail_errno = EINTR;
        if (has_stdin_file) jev_sys_close_quietly((int)stdin_file);
        goto fail_guarded;
    }

    if (s->rolling) {
        spool_writer_write_head(&out_spool, 0u);
        spool_writer_write_head(&err_spool, 0u);
        if (out_spool.has_error || err_spool.has_error) {
            fail_errno = out_spool.has_error ? out_spool.error_code : err_spool.error_code;
            if (has_stdin_file) jev_sys_close_quietly((int)stdin_file);
            goto fail_guarded;
        }
    }

    if (has_stdin_file) {
        in_r = (int)stdin_file;
        in_w = -1;
    } else if (s->inherit_stdin) {
        in_r = -1;
        in_w = -1;
    } else {
        int pfds[2] = { -1, -1 };
        if (!jev_sys_pipe_cloexec(pfds, &fail_errno)) {
            goto fail_guarded;
        }
        in_r = pfds[0];
        in_w = pfds[1];
    }

    {
        int pfds[2] = { -1, -1 };
        if (!jev_sys_pipe_cloexec(pfds, &fail_errno)) {
            goto fail_guarded;
        }
        out_r = pfds[0];
        out_w = pfds[1];
    }

    {
        int pfds[2] = { -1, -1 };
        if (!jev_sys_pipe_cloexec(pfds, &fail_errno)) {
            goto fail_guarded;
        }
        err_r = pfds[0];
        err_w = pfds[1];
    }

    pid_t pid = spawn_in_group(s, in_r, out_w, err_w, &fail_errno);
    if (pid < 0) {
        goto fail_guarded;
    }

    if (s->on_spawn) {
        s->on_spawn((uint32_t)pid, s->on_spawn_ctx);
    }

    jev_sys_close_quietly(in_r);
    in_r = -1;
    jev_sys_close_quietly(out_w);
    out_w = -1;
    jev_sys_close_quietly(err_w);
    err_w = -1;

    if (in_w >= 0) {
        if (s->input_len == 0u) {
            jev_sys_close_quietly(in_w);
            in_w = -1;
        } else if (!jev_sys_set_nonblock(in_w, &fail_errno)) {
            jev_sys_kill_group(pid, SIGKILL);
            int ws = 0;
            int we = 0;
            (void)jev_sys_waitpid(pid, true, &ws, &we);
            goto fail_guarded;
        }
    }
    {
        int ign = 0;
        (void)jev_sys_set_nonblock(out_r, &ign);
        (void)jev_sys_set_nonblock(err_r, &ign);
    }

    tail_ring_t out_tail;
    tail_ring_t err_tail;
    tail_init(&out_tail, s->limit);
    tail_init(&err_tail, s->limit);

    uint32_t flags = 0u;
    int32_t code = 0;
    int status = 0;
    bool reaped = false;
    size_t sent = 0u;

    uint64_t start_ms = jev_sys_now_ms();
    uint64_t deadline_ms = start_ms + s->timeout_ms;
    bool has_term_at = false;
    uint64_t term_at_ms = 0u;
    bool has_exited_at = false;
    uint64_t exited_at_ms = 0u;

    int wake_r = atomic_load_explicit(&g_wake_r, memory_order_relaxed);
    uint8_t read_buf[16384];

    while (!reaped || out_r >= 0 || err_r >= 0) {
        drain_wake();
        uint64_t now = jev_sys_now_ms();

        int sig = atomic_load_explicit(&g_interrupt, memory_order_seq_cst);
        bool aborted = s->cancel_flag != NULL
            && atomic_load_explicit(s->cancel_flag, memory_order_seq_cst);
        if (!reaped && (sig != 0 || aborted) && (flags & JEV_REPORT_CANCELLED) == 0u) {
            flags |= JEV_REPORT_CANCELLED;
            int32_t report_sig = s->has_cancelled_as
                ? s->cancelled_as
                : (sig != 0 ? (int32_t)sig : (int32_t)SIGTERM);
            code = 128 + report_sig;
            jev_sys_kill_group(pid, SIGTERM);
            has_term_at = true;
            term_at_ms = now;
        } else if (has_term_at) {
            if (!reaped && now >= term_at_ms && (now - term_at_ms) >= PROC_TERM_GRACE_MS) {
                jev_sys_kill_group(pid, SIGKILL);
                has_term_at = false;
            }
        }

        if (!reaped && now >= deadline_ms
            && (flags & (JEV_REPORT_TIMED_OUT | JEV_REPORT_CANCELLED)) == 0u) {
            flags |= JEV_REPORT_TIMED_OUT;
            code = PROC_TIMEOUT_EXIT;
            jev_sys_kill_group(pid, SIGKILL);
        }

        if (!reaped) {
            int st = 0;
            int we = 0;
            pid_t wpid = jev_sys_waitpid(pid, false, &st, &we);
            if (wpid == pid) {
                reaped = true;
                status = st;
                has_exited_at = true;
                exited_at_ms = jev_sys_now_ms();
                jev_sys_kill_group(pid, SIGKILL);
                if (in_w >= 0) {
                    jev_sys_close_quietly(in_w);
                    in_w = -1;
                }
            } else if (wpid < 0) {
                jev_sys_kill_group(pid, SIGKILL);
                tail_free(&out_tail);
                tail_free(&err_tail);
                fail_errno = we;
                goto fail_guarded;
            }
        }

        if (has_exited_at) {
            uint64_t ex_now = jev_sys_now_ms();
            if (ex_now > exited_at_ms && (ex_now - exited_at_ms) > PROC_DRAIN_GRACE_MS) {
                if (out_r >= 0) flags |= JEV_REPORT_STDOUT_CUT;
                if (err_r >= 0) flags |= JEV_REPORT_STDERR_CUT;
                break;
            }
        }

        if (out_spool.has_error || err_spool.has_error) {
            int se = out_spool.has_error ? out_spool.error_code : err_spool.error_code;
            jev_sys_kill_group(pid, SIGKILL);
            int ws = 0;
            int we = 0;
            (void)jev_sys_waitpid(pid, true, &ws, &we);
            tail_free(&out_tail);
            tail_free(&err_tail);
            fail_errno = se;
            goto fail_guarded;
        }

        if (reaped && out_r < 0 && err_r < 0) {
            break;
        }

        int poll_ms = (int)PROC_BACKSTOP_MS;
        uint64_t now2 = jev_sys_now_ms();
        if (!reaped) {
            if ((flags & (JEV_REPORT_TIMED_OUT | JEV_REPORT_CANCELLED)) == 0u) {
                uint64_t rem = deadline_ms > now2 ? (deadline_ms - now2) : 0u;
                if (rem < (uint64_t)poll_ms) poll_ms = (int)rem;
            }
            if (has_term_at) {
                uint64_t t_end = term_at_ms + PROC_TERM_GRACE_MS;
                uint64_t rem = t_end > now2 ? (t_end - now2) : 0u;
                if (rem < (uint64_t)poll_ms) poll_ms = (int)rem;
            }
        } else if (has_exited_at) {
            uint64_t e_end = exited_at_ms + PROC_DRAIN_GRACE_MS + 1u;
            uint64_t rem = e_end > now2 ? (e_end - now2) : 0u;
            if (rem < (uint64_t)poll_ms) poll_ms = (int)rem;
        }
        if (poll_ms < 0) poll_ms = 0;

        struct pollfd pfds[4];
        pfds[0].fd = wake_r;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        pfds[1].fd = out_r;
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;
        pfds[2].fd = err_r;
        pfds[2].events = POLLIN;
        pfds[2].revents = 0;
        pfds[3].fd = in_w;
        pfds[3].events = POLLOUT;
        pfds[3].revents = 0;

        nfds_t nfds = (in_w >= 0) ? (nfds_t)4u : (nfds_t)3u;
        int rc = poll(pfds, nfds, poll_ms);
        if (rc < 0 && errno == EINTR) {
            continue;
        }

        if (out_r >= 0 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            for (;;) {
                ssize_t n = read(out_r, read_buf, sizeof(read_buf));
                if (n > 0) {
                    spool_writer_write(&out_spool, read_buf, (size_t)n);
                    tail_push(&out_tail, read_buf, (size_t)n);
                    if (out_tail.cut) flags |= JEV_REPORT_STDOUT_CUT;
                    if (s->on_output) s->on_output(s->on_output_ctx);
                } else if (n == 0) {
                    jev_sys_close_quietly(out_r);
                    out_r = -1;
                    break;
                } else {
                    int e = errno;
                    if (e == EAGAIN || e == EWOULDBLOCK) break;
                    if (e == EINTR) continue;
                    jev_sys_close_quietly(out_r);
                    out_r = -1;
                    break;
                }
            }
        }

        if (err_r >= 0 && (pfds[2].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            for (;;) {
                ssize_t n = read(err_r, read_buf, sizeof(read_buf));
                if (n > 0) {
                    spool_writer_write(&err_spool, read_buf, (size_t)n);
                    tail_push(&err_tail, read_buf, (size_t)n);
                    if (err_tail.cut) flags |= JEV_REPORT_STDERR_CUT;
                    if (s->on_output) s->on_output(s->on_output_ctx);
                } else if (n == 0) {
                    jev_sys_close_quietly(err_r);
                    err_r = -1;
                    break;
                } else {
                    int e = errno;
                    if (e == EAGAIN || e == EWOULDBLOCK) break;
                    if (e == EINTR) continue;
                    jev_sys_close_quietly(err_r);
                    err_r = -1;
                    break;
                }
            }
        }

        if (in_w >= 0 && (pfds[3].revents & (POLLOUT | POLLERR | POLLHUP)) != 0) {
            ssize_t n = write(in_w, s->input + sent, s->input_len - sent);
            if (n > 0) {
                sent += (size_t)n;
                if (sent >= s->input_len) {
                    jev_sys_close_quietly(in_w);
                    in_w = -1;
                }
            } else if (n < 0) {
                int e = errno;
                if (e != EAGAIN && e != EWOULDBLOCK && e != EINTR) {
                    jev_sys_close_quietly(in_w);
                    in_w = -1;
                }
            }
        }
    }

    jev_sys_close_quietly(in_w);
    jev_sys_close_quietly(out_r);
    jev_sys_close_quietly(err_r);
    spool_writer_finish(&out_spool);
    spool_writer_finish(&err_spool);
    atomic_fetch_sub_explicit(&g_running, 1u, memory_order_seq_cst);

    if ((flags & (JEV_REPORT_TIMED_OUT | JEV_REPORT_CANCELLED)) == 0u) {
        code = jev_sys_exit_code(status);
    }

    out->stdout_bytes = tail_take(&out_tail, &out->stdout_len);
    out->stderr_bytes = tail_take(&err_tail, &out->stderr_len);
    out->code = code;
    out->flags = flags;
    return true;

fail_guarded:
    jev_sys_close_quietly(in_r);
    jev_sys_close_quietly(in_w);
    jev_sys_close_quietly(out_r);
    jev_sys_close_quietly(out_w);
    jev_sys_close_quietly(err_r);
    jev_sys_close_quietly(err_w);
    spool_writer_finish(&out_spool);
    spool_writer_finish(&err_spool);
    atomic_fetch_sub_explicit(&g_running, 1u, memory_order_seq_cst);
    jev_err_set(err, (int32_t)fail_errno, JEV_PROC_FAILED);
    return false;
}

/* WHATWG / Rust String::from_utf8_lossy maximal-subpart replacement decoder. */
static char *utf8_lossy_decode(const uint8_t *bytes, size_t len, size_t *out_len) {
    static const uint8_t k_rep[3] = { 0xEFu, 0xBFu, 0xBDu };
    jev_buf_t out;
    jev_buf_init_cap(&out, len);
    size_t i = 0u;
    while (i < len) {
        uint8_t b0 = bytes[i];
        if (b0 < 0x80u) {
            jev_buf_push(&out, (char)b0);
            i++;
        } else if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1u < len && bytes[i + 1u] >= 0x80u && bytes[i + 1u] <= 0xBFu) {
                jev_buf_append(&out, bytes + i, 2u);
                i += 2u;
            } else {
                jev_buf_append(&out, k_rep, 3u);
                i++;
            }
        } else if (b0 >= 0xE0u && b0 <= 0xEFu) {
            uint8_t lo = (b0 == 0xE0u) ? 0xA0u : 0x80u;
            uint8_t hi = (b0 == 0xEDu) ? 0x9Fu : 0xBFu;
            if (i + 1u < len && bytes[i + 1u] >= lo && bytes[i + 1u] <= hi) {
                if (i + 2u < len && bytes[i + 2u] >= 0x80u && bytes[i + 2u] <= 0xBFu) {
                    jev_buf_append(&out, bytes + i, 3u);
                    i += 3u;
                } else {
                    jev_buf_append(&out, k_rep, 3u);
                    i += 2u;
                }
            } else {
                jev_buf_append(&out, k_rep, 3u);
                i++;
            }
        } else if (b0 >= 0xF0u && b0 <= 0xF4u) {
            uint8_t lo = (b0 == 0xF0u) ? 0x90u : 0x80u;
            uint8_t hi = (b0 == 0xF4u) ? 0x8Fu : 0xBFu;
            if (i + 1u < len && bytes[i + 1u] >= lo && bytes[i + 1u] <= hi) {
                if (i + 2u < len && bytes[i + 2u] >= 0x80u && bytes[i + 2u] <= 0xBFu) {
                    if (i + 3u < len && bytes[i + 3u] >= 0x80u && bytes[i + 3u] <= 0xBFu) {
                        jev_buf_append(&out, bytes + i, 4u);
                        i += 4u;
                    } else {
                        jev_buf_append(&out, k_rep, 3u);
                        i += 3u;
                    }
                } else {
                    jev_buf_append(&out, k_rep, 3u);
                    i += 2u;
                }
            } else {
                jev_buf_append(&out, k_rep, 3u);
                i++;
            }
        } else {
            jev_buf_append(&out, k_rep, 3u);
            i++;
        }
    }
    return jev_buf_take(&out, out_len);
}

bool jev_proc_run_in(const char *const *argv,
                     const size_t *arg_lens,
                     size_t argc,
                     const char *input,
                     size_t input_len,
                     uint64_t timeout_ms,
                     bool inherit_stdin,
                     const char *cwd,
                     size_t cwd_len,
                     jev_report_t *out,
                     jev_err_t *err) {
    if (!out) {
        jev_err_set(err, EINVAL, JEV_PROC_FAILED);
        return false;
    }
    jev_supervise_t s;
    jev_supervise_init(&s, argv, argc, timeout_ms);
    s.arg_lens = arg_lens;
    s.input = (const uint8_t *)input;
    s.input_len = input_len;
    s.inherit_stdin = inherit_stdin;
    s.cwd = cwd ? cwd : "";
    s.cwd_len = cwd ? cwd_len : 0u;

    jev_proc_raw_t raw;
    if (!jev_proc_supervise_bytes(&s, &raw, err)) {
        return false;
    }

    jev_report_raw_t rraw;
    rraw.stdout_text = utf8_lossy_decode(raw.stdout_bytes, raw.stdout_len, &rraw.stdout_len);
    rraw.stderr_text = utf8_lossy_decode(raw.stderr_bytes, raw.stderr_len, &rraw.stderr_len);
    rraw.code = raw.code;
    rraw.flags = raw.flags;
    jev_proc_raw_free(&raw);

    *out = jev_report_decode(rraw);
    return true;
}

bool jev_proc_capture(const char *const *argv,
                      const size_t *arg_lens,
                      size_t argc,
                      const uint8_t *input,
                      size_t input_len,
                      uint64_t timeout_ms,
                      size_t limit,
                      const jev_env_pair_t *env,
                      size_t env_count,
                      bool has_env,
                      atomic_bool *cancel_flag,
                      jev_proc_raw_t *out,
                      jev_err_t *err) {
    jev_supervise_t s;
    jev_supervise_init(&s, argv, argc, timeout_ms);
    s.arg_lens = arg_lens;
    s.input = input;
    s.input_len = input_len;
    s.limit = limit;
    s.env = env;
    s.env_count = env_count;
    s.has_env = has_env;
    s.cancel_flag = cancel_flag;
    s.bytes_input = true;
    return jev_proc_supervise_bytes(&s, out, err);
}

#else
typedef int jev_proc_unix_unused_tu_t;
#endif /* !defined(_WIN32) */
