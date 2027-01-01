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

#include "jev_watchdog.h"
#include "jev_sys.h"

#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Owner Crash Watchdog Driver (ISO C23)
 * Port of crates/jev-fabric/src/watchdog.rs
 * ========================================================================= */

#if !defined(_WIN32)

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>

static const char WATCHDOG_SCRIPT[] =
    "trap '' HUP INT\n"
    "g=''\n"
    "while IFS= read -r l; do\n"
    "  case $l in\n"
    "    +*) g=\"$g ${l#+}\" ;;\n"
    "    -*) n=''; for x in $g; do [ \"$x\" = \"${l#-}\" ] || n=\"$n $x\"; done; g=$n ;;\n"
    "  esac\n"
    "done\n"
    "[ -n \"$g\" ] || exit 0\n"
    "for x in $g; do kill -s TERM -- \"-${x%%:*}\" 2>/dev/null; done\n"
    "sleep 0.5\n"
    "for x in $g; do kill -s KILL -- \"-${x%%:*}\" 2>/dev/null; done\n"
    "for x in $g; do set -- \"$@\" \"${x#*:}\"; done\n"
    "exec \"$@\"";

struct jev_watchdog {
    pthread_mutex_t mu;
    jev_strvec_t reaper;
    jev_strvec_t listed;
    atomic_size_t refs;
    uint64_t gen;
    int writer;
    bool started;
    uint8_t _pad[3];
};

typedef struct watchdog_wait_arg {
    jev_watchdog_t *wd;
    uint64_t gen;
    pid_t pid;
    uint8_t _pad[4];
} watchdog_wait_arg_t;

static void watchdog_unref(jev_watchdog_t *wd) {
    if (!wd) return;
    if (atomic_fetch_sub_explicit(&wd->refs, 1u, memory_order_acq_rel) == 1u) {
        if (wd->writer >= 0) {
            jev_sys_close_quietly(wd->writer);
            wd->writer = -1;
        }
        jev_strvec_free(&wd->reaper);
        jev_strvec_free(&wd->listed);
        (void)pthread_mutex_destroy(&wd->mu);
        free(wd);
    }
}

static bool write_all_fd(int fd, const char *data, size_t len) {
    size_t used = 0u;
    while (used < len) {
        ssize_t rc = write(fd, data + used, len - used);
        if (rc < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (rc == 0) {
            return false;
        }
        used += (size_t)rc;
    }
    return true;
}

static bool write_line_fd(int fd, char prefix, const char *entry, size_t entry_len) {
    jev_buf_t b;
    jev_buf_init_cap(&b, entry_len + 2u);
    jev_buf_push(&b, prefix);
    jev_buf_append(&b, entry, entry_len);
    jev_buf_push(&b, '\n');
    bool ok = write_all_fd(fd, jev_buf_cstr(&b), b.len);
    jev_buf_free(&b);
    return ok;
}

static void *wait_child_thread(void *arg) {
    watchdog_wait_arg_t *wa = (watchdog_wait_arg_t *)arg;
    jev_watchdog_t *wd = wa->wd;
    pid_t pid = wa->pid;
    uint64_t my_gen = wa->gen;
    free(wa);

    int status = 0;
    int e = 0;
    (void)jev_sys_waitpid(pid, true, &status, &e);

    (void)pthread_mutex_lock(&wd->mu);
    if (wd->gen == my_gen) {
        wd->started = false;
        if (wd->writer >= 0) {
            jev_sys_close_quietly(wd->writer);
            wd->writer = -1;
        }
    }
    (void)pthread_mutex_unlock(&wd->mu);

    watchdog_unref(wd);
    return NULL;
}

static bool listed_insert_sorted(jev_strvec_t *v, const char *entry, size_t len) {
    size_t lo = 0u;
    size_t hi = v->len;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        size_t mlen = v->lens[mid];
        size_t cmp_len = len < mlen ? len : mlen;
        int cmp = memcmp(v->items[mid], entry, cmp_len);
        if (cmp == 0) {
            if (mlen == len) {
                return false; /* already present */
            }
            cmp = mlen < len ? -1 : 1;
        }
        if (cmp < 0) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    jev_strvec_push_n(v, entry, len);
    if (lo < v->len - 1u) {
        char *item = v->items[v->len - 1u];
        size_t ilen = v->lens[v->len - 1u];
        memmove(v->items + lo + 1u, v->items + lo, (v->len - 1u - lo) * sizeof(char *));
        memmove(v->lens + lo + 1u, v->lens + lo, (v->len - 1u - lo) * sizeof(size_t));
        v->items[lo] = item;
        v->lens[lo] = ilen;
    }
    return true;
}

static bool listed_remove_sorted(jev_strvec_t *v, const char *entry, size_t len) {
    size_t lo = 0u;
    size_t hi = v->len;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        size_t mlen = v->lens[mid];
        size_t cmp_len = len < mlen ? len : mlen;
        int cmp = memcmp(v->items[mid], entry, cmp_len);
        if (cmp == 0) {
            if (mlen == len) {
                free(v->items[mid]);
                if (mid + 1u < v->len) {
                    memmove(v->items + mid, v->items + mid + 1u,
                            (v->len - 1u - mid) * sizeof(char *));
                    memmove(v->lens + mid, v->lens + mid + 1u,
                            (v->len - 1u - mid) * sizeof(size_t));
                }
                v->len -= 1u;
                return true;
            }
            cmp = mlen < len ? -1 : 1;
        }
        if (cmp < 0) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return false;
}

static void start_locked(jev_watchdog_t *wd) {
    wd->started = true;
    wd->gen += UINT64_C(1);
    if (wd->writer >= 0) {
        jev_sys_close_quietly(wd->writer);
        wd->writer = -1;
    }

    int pfds[2] = { -1, -1 };
    int err_no = 0;
    if (!jev_sys_pipe_cloexec(pfds, &err_no)) {
        wd->writer = -1;
        return;
    }
    int r_fd = pfds[0];
    int w_fd = pfds[1];

    /* Build argv before fork so child only calls async-signal-safe functions. */
    size_t total_args = 4u + wd->reaper.len;
    char **argv = (char **)jev_xmalloc((total_args + 1u) * sizeof(char *));
    char arg0[] = "/bin/sh";
    char arg1[] = "-c";
    char arg3[] = "jev-fabric-watchdog";
    char *script_copy = jev_xstrdup(WATCHDOG_SCRIPT);
    argv[0] = arg0;
    argv[1] = arg1;
    argv[2] = script_copy;
    argv[3] = arg3;
    for (size_t i = 0u; i < wd->reaper.len; i += 1u) {
        argv[4u + i] = wd->reaper.items[i];
    }
    argv[total_args] = NULL;

    pid_t pid = fork();
    if (pid < 0) {
        free(script_copy);
        free(argv);
        jev_sys_close_quietly(r_fd);
        jev_sys_close_quietly(w_fd);
        wd->writer = -1;
        return;
    }

    if (pid == 0) {
        (void)setpgid(0, 0);
        if (w_fd > 2) {
            (void)close(w_fd);
        }
        if (r_fd != 0) {
            if (dup2(r_fd, 0) < 0) {
                _exit(127);
            }
            (void)close(r_fd);
        } else {
            int flags = fcntl(0, F_GETFD);
            if (flags >= 0) {
                (void)fcntl(0, F_SETFD, flags & ~FD_CLOEXEC);
            }
        }
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)dup2(devnull, 1);
            (void)dup2(devnull, 2);
            if (devnull > 2) {
                (void)close(devnull);
            }
        }
        (void)execv("/bin/sh", argv);
        _exit(127);
    }

    /* Parent */
    free(script_copy);
    free(argv);
    jev_sys_close_quietly(r_fd);

    bool ok = true;
    for (size_t i = 0u; i < wd->listed.len; i += 1u) {
        if (!write_line_fd(w_fd, '+', wd->listed.items[i], wd->listed.lens[i])) {
            ok = false;
            break;
        }
    }
    if (ok) {
        wd->writer = w_fd;
    } else {
        jev_sys_close_quietly(w_fd);
        wd->writer = -1;
    }

    watchdog_wait_arg_t *wa = (watchdog_wait_arg_t *)jev_xmalloc(sizeof(*wa));
    wa->wd = wd;
    wa->gen = wd->gen;
    wa->pid = pid;
    atomic_fetch_add_explicit(&wd->refs, 1u, memory_order_relaxed);

    pthread_t th;
    if (pthread_create(&th, NULL, wait_child_thread, wa) == 0) {
        (void)pthread_detach(th);
    } else {
        free(wa);
        atomic_fetch_sub_explicit(&wd->refs, 1u, memory_order_relaxed);
    }
}

static void send_locked(jev_watchdog_t *wd, char prefix, const char *entry, size_t entry_len) {
    if (wd->writer >= 0) {
        if (!write_line_fd(wd->writer, prefix, entry, entry_len)) {
            jev_sys_close_quietly(wd->writer);
            wd->writer = -1;
            wd->started = false;
        }
    }
}

jev_watchdog_t *jev_watchdog_new(const char *const *reaper_argv,
                                 const size_t *reaper_lens,
                                 size_t reaper_argc) {
    jev_watchdog_t *wd = (jev_watchdog_t *)jev_xcalloc(1u, sizeof(*wd));
    (void)pthread_mutex_init(&wd->mu, NULL);
    jev_strvec_init(&wd->reaper);
    jev_strvec_init(&wd->listed);
    if (reaper_argv) {
        for (size_t i = 0u; i < reaper_argc; i += 1u) {
            const char *s = reaper_argv[i] ? reaper_argv[i] : "";
            size_t len = reaper_lens ? reaper_lens[i] : strlen(s);
            jev_strvec_push_n(&wd->reaper, s, len);
        }
    }
    atomic_init(&wd->refs, 1u);
    wd->gen = UINT64_C(0);
    wd->writer = -1;
    wd->started = false;
    return wd;
}

void jev_watchdog_add(jev_watchdog_t *wd, uint32_t pgid,
                      const char *dir, size_t dir_len) {
    if (!wd) return;
    jev_buf_t entry;
    jev_buf_init(&entry);
    jev_buf_append_u64(&entry, (uint64_t)pgid);
    jev_buf_push(&entry, ':');
    jev_buf_append(&entry, dir ? dir : "", dir ? dir_len : 0u);

    (void)pthread_mutex_lock(&wd->mu);
    (void)listed_insert_sorted(&wd->listed, jev_buf_cstr(&entry), entry.len);
    if (!wd->started) {
        start_locked(wd);
    } else {
        send_locked(wd, '+', jev_buf_cstr(&entry), entry.len);
    }
    (void)pthread_mutex_unlock(&wd->mu);
    jev_buf_free(&entry);
}

void jev_watchdog_remove(jev_watchdog_t *wd, uint32_t pgid,
                         const char *dir, size_t dir_len) {
    if (!wd) return;
    jev_buf_t entry;
    jev_buf_init(&entry);
    jev_buf_append_u64(&entry, (uint64_t)pgid);
    jev_buf_push(&entry, ':');
    jev_buf_append(&entry, dir ? dir : "", dir ? dir_len : 0u);

    (void)pthread_mutex_lock(&wd->mu);
    if (listed_remove_sorted(&wd->listed, jev_buf_cstr(&entry), entry.len)) {
        if (wd->writer < 0 && wd->listed.len > 0u) {
            start_locked(wd);
        } else {
            send_locked(wd, '-', jev_buf_cstr(&entry), entry.len);
        }
    }
    (void)pthread_mutex_unlock(&wd->mu);
    jev_buf_free(&entry);
}

void jev_watchdog_close(jev_watchdog_t *wd) {
    if (!wd) return;
    (void)pthread_mutex_lock(&wd->mu);
    if (wd->writer >= 0) {
        jev_sys_close_quietly(wd->writer);
        wd->writer = -1;
    }
    (void)pthread_mutex_unlock(&wd->mu);
}

void jev_watchdog_free(jev_watchdog_t *wd) {
    if (!wd) return;
    jev_watchdog_close(wd);
    watchdog_unref(wd);
}

#else /* defined(_WIN32) */

struct jev_watchdog {
    uint64_t unused;
};

jev_watchdog_t *jev_watchdog_new(const char *const *reaper_argv,
                                 const size_t *reaper_lens,
                                 size_t reaper_argc) {
    (void)reaper_argv;
    (void)reaper_lens;
    (void)reaper_argc;
    return (jev_watchdog_t *)jev_xcalloc(1u, sizeof(jev_watchdog_t));
}

void jev_watchdog_add(jev_watchdog_t *wd, uint32_t pgid,
                      const char *dir, size_t dir_len) {
    (void)wd;
    (void)pgid;
    (void)dir;
    (void)dir_len;
}

void jev_watchdog_remove(jev_watchdog_t *wd, uint32_t pgid,
                         const char *dir, size_t dir_len) {
    (void)wd;
    (void)pgid;
    (void)dir;
    (void)dir_len;
}

void jev_watchdog_close(jev_watchdog_t *wd) {
    (void)wd;
}

void jev_watchdog_free(jev_watchdog_t *wd) {
    free(wd);
}

#endif
