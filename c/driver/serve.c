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

#include "jev_serve.h"

#include "jev_base.h"
#include "jev_cli_core.h"
#include "jev_codec.h"
#include "jev_decision.h"
#include "jev_decision_core.h"
#include "jev_jev.h"
#include "jev_jobs.h"
#include "jev_jobs_core.h"
#include "jev_monitor.h"
#include "jev_print.h"
#include "jev_proc.h"
#include "jev_serve_core.h"
#include "jev_session.h"
#include "jev_spool.h"
#include "jev_store.h"
#include "jev_sys.h"
#include "jev_text.h"
#include "jev_time.h"
#include "jev_time_core.h"
#include "jev_watchdog.h"
#include "jev_wire.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif

/* =========================================================================
 * Protocol 2 Concurrent JSONL `serve` Session Driver (ISO C23 + FTLC)
 * Port of crates/jev-fabric/src/serve.rs
 * All structs ordered largest-alignment-first with explicit padding.
 * ========================================================================= */

/* ---- Cross-platform synchronization & detached thread helpers ----------- */

typedef struct serve_mutex {
#if defined(_WIN32)
    CRITICAL_SECTION cs;
#else
    pthread_mutex_t mu;
#endif
} serve_mutex_t;

typedef struct serve_cond {
#if defined(_WIN32)
    CONDITION_VARIABLE cv;
#else
    pthread_cond_t cv;
#endif
} serve_cond_t;

static void serve_mutex_init(serve_mutex_t *m) {
#if defined(_WIN32)
    InitializeCriticalSection(&m->cs);
#else
    (void)pthread_mutex_init(&m->mu, NULL);
#endif
}

static void serve_mutex_destroy(serve_mutex_t *m) {
#if defined(_WIN32)
    DeleteCriticalSection(&m->cs);
#else
    (void)pthread_mutex_destroy(&m->mu);
#endif
}

static void serve_mutex_lock(serve_mutex_t *m) {
#if defined(_WIN32)
    EnterCriticalSection(&m->cs);
#else
    (void)pthread_mutex_lock(&m->mu);
#endif
}

static void serve_mutex_unlock(serve_mutex_t *m) {
#if defined(_WIN32)
    LeaveCriticalSection(&m->cs);
#else
    (void)pthread_mutex_unlock(&m->mu);
#endif
}

static void serve_cond_init(serve_cond_t *c) {
#if defined(_WIN32)
    InitializeConditionVariable(&c->cv);
#else
    (void)pthread_cond_init(&c->cv, NULL);
#endif
}

static void serve_cond_destroy(serve_cond_t *c) {
#if defined(_WIN32)
    (void)c;
#else
    (void)pthread_cond_destroy(&c->cv);
#endif
}

static void serve_cond_wait(serve_cond_t *c, serve_mutex_t *m) {
#if defined(_WIN32)
    (void)SleepConditionVariableCS(&c->cv, &m->cs, INFINITE);
#else
    (void)pthread_cond_wait(&c->cv, &m->mu);
#endif
}

static void serve_cond_broadcast(serve_cond_t *c) {
#if defined(_WIN32)
    WakeAllConditionVariable(&c->cv);
#else
    (void)pthread_cond_broadcast(&c->cv);
#endif
}

typedef void (*serve_thread_fn)(void *arg);

typedef struct serve_thread_start {
    serve_thread_fn fn;
    void *arg;
} serve_thread_start_t;

#if defined(_WIN32)
static DWORD WINAPI serve_win_trampoline(LPVOID raw) {
    serve_thread_start_t *st = (serve_thread_start_t *)raw;
    serve_thread_fn fn = st->fn;
    void *arg = st->arg;
    free(st);
    fn(arg);
    return 0;
}
#else
static void *serve_posix_trampoline(void *raw) {
    serve_thread_start_t *st = (serve_thread_start_t *)raw;
    serve_thread_fn fn = st->fn;
    void *arg = st->arg;
    free(st);
    fn(arg);
    return NULL;
}
#endif

static bool serve_spawn_detached(serve_thread_fn fn, void *arg) {
    serve_thread_start_t *st = (serve_thread_start_t *)jev_xmalloc(sizeof(*st));
    st->fn = fn;
    st->arg = arg;
#if defined(_WIN32)
    HANDLE h = CreateThread(NULL, 0, serve_win_trampoline, st, 0, NULL);
    if (h != NULL) {
        CloseHandle(h);
        return true;
    }
    free(st);
    return false;
#else
    pthread_attr_t attr;
    bool has_attr = (pthread_attr_init(&attr) == 0);
    if (has_attr) {
        (void)pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    }
    pthread_t th;
    int rc = pthread_create(&th, has_attr ? &attr : NULL, serve_posix_trampoline, st);
    if (has_attr) {
        (void)pthread_attr_destroy(&attr);
    }
    if (rc == 0) {
        if (!has_attr) {
            (void)pthread_detach(th);
        }
        return true;
    }
    free(st);
    return false;
#endif
}

/* ---- Platform & raw stdio helpers --------------------------------------- */

static char *serve_platform(size_t *out_len) {
#if defined(__APPLE__)
    const char *os = "macos";
#elif defined(__linux__)
    const char *os = "linux";
#elif defined(_WIN32)
    const char *os = "windows";
#else
    const char *os = "unknown";
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
    const char *arch = "aarch64";
#elif defined(__x86_64__) || defined(_M_X64)
    const char *arch = "x86_64";
#else
    const char *arch = "unknown";
#endif

    return jev_cli_platform_of(os, strlen(os), arch, strlen(arch), out_len);
}

static bool serve_write_std(bool is_stderr, const char *data, size_t len) {
    if (len == 0u) return true;
#if defined(_WIN32)
    HANDLE h = GetStdHandle(is_stderr ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE);
    if (h == NULL || h == INVALID_HANDLE_VALUE) return false;
    size_t off = 0u;
    while (off < len) {
        size_t rem = len - off;
        DWORD chunk = (rem > (size_t)0x40000000u) ? (DWORD)0x40000000u : (DWORD)rem;
        DWORD written = 0u;
        if (!WriteFile(h, data + off, chunk, &written, NULL) || written == 0u) {
            return false;
        }
        off += (size_t)written;
    }
    return true;
#else
    int fd = is_stderr ? STDERR_FILENO : STDOUT_FILENO;
    size_t off = 0u;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += (size_t)n;
    }
    return true;
#endif
}

static void serve_write_stderr_line(const char *msg, size_t len) {
    jev_buf_t b;
    jev_buf_init_cap(&b, len + 1u);
    if (msg && len > 0u) {
        jev_buf_append(&b, msg, len);
    }
    jev_buf_push(&b, '\n');
    (void)serve_write_std(true, jev_buf_cstr(&b), b.len);
    jev_buf_free(&b);
}

static int32_t serve_fatal(const jev_err_t *e) {
    const char *msg = jev_err_msg(e);
    serve_write_stderr_line(msg, strlen(msg));
    return (e && e->has_err) ? e->code : 1;
}

/* ---- Refcounted cancel flag, ticket, and session ------------------------ */

typedef struct serve_session serve_session_t;

typedef struct serve_cancel_flag {
    atomic_size_t refs;
    atomic_bool flag;
    uint8_t _pad[7];
} serve_cancel_flag_t;

static serve_cancel_flag_t *serve_cancel_flag_new(void) {
    serve_cancel_flag_t *f = (serve_cancel_flag_t *)jev_xcalloc(1u, sizeof(*f));
    atomic_init(&f->refs, 1u);
    atomic_init(&f->flag, false);
    return f;
}

static serve_cancel_flag_t *serve_cancel_flag_ref(serve_cancel_flag_t *f) {
    if (!f) return NULL;
    atomic_fetch_add_explicit(&f->refs, 1u, memory_order_relaxed);
    return f;
}

static void serve_cancel_flag_unref(serve_cancel_flag_t *f) {
    if (!f) return;
    if (atomic_fetch_sub_explicit(&f->refs, 1u, memory_order_acq_rel) == 1u) {
        free(f);
    }
}

typedef struct serve_ticket {
    serve_session_t *session;
    jev_json_t *id;
    atomic_size_t refs;
    atomic_bool answered;
    uint8_t _pad[7];
} serve_ticket_t;

typedef struct serve_child_io {
    char *dir;
    size_t dir_len;
    char *public_id;
    size_t public_id_len;
    jev_session_child_t *child;
    jev_feeder_t feeder;
    jev_fd_t input;
} serve_child_io_t;

typedef struct serve_decision_entry {
    char *key;
    size_t key_len;
    serve_cancel_flag_t *cancel;
    serve_ticket_t *ticket;
} serve_decision_entry_t;

typedef struct serve_state {
    jev_hub_t hub;
    serve_child_io_t *children;
    size_t children_len;
    size_t children_cap;
    serve_cancel_flag_t **watches;
    size_t watches_len;
    size_t watches_cap;
    serve_decision_entry_t *decisions;
    size_t decisions_len;
    size_t decisions_cap;
    char *ending_message;
    size_t ending_message_len;
    int32_t concluded_code;
    bool has_concluded_code;
    uint8_t _pad[3];
} serve_state_t;

typedef struct serve_settings {
    jev_strvec_t self_argv;
    char *platform;
    size_t platform_len;
    jev_serve_defaults_t defaults;
    uint64_t timeout;
} serve_settings_t;

struct serve_session {
    serve_mutex_t state_lock;
    serve_cond_t done_cv;
    serve_mutex_t stdout_lock;
    serve_settings_t settings;
    serve_state_t state;
    jev_session_t *jev;
    jev_watchdog_t *watchdog;
    uint64_t started_ms;
    atomic_size_t refs;
    bool stdout_gone;
    uint8_t _pad[7];
};

static serve_session_t *serve_session_ref(serve_session_t *s);
static void serve_session_unref(serve_session_t *s);
static serve_ticket_t *serve_ticket_ref(serve_ticket_t *t);
static void serve_ticket_unref(serve_ticket_t *t);
static void serve_ticket_send(serve_ticket_t *t, bool ok,
                              const char *result_json, size_t result_len,
                              const jev_err_t *err);
static void serve_session_println(serve_session_t *s, const char *text, size_t len);
static bool serve_session_try_conclude_locked(serve_session_t *s, jev_strvec_t *out_dirs);
static void serve_session_finalize(serve_session_t *s, const jev_strvec_t *started_dirs);
static void serve_session_apply_effects(serve_session_t *s,
                                        const char *dir, size_t dir_len,
                                        jev_feeder_effects_t *effects);
static void serve_session_begin_end(serve_session_t *s, int32_t code, const char *message);

static serve_session_t *serve_session_ref(serve_session_t *s) {
    if (!s) return NULL;
    atomic_fetch_add_explicit(&s->refs, 1u, memory_order_relaxed);
    return s;
}

static void serve_child_io_free(serve_child_io_t *ch) {
    if (!ch) return;
    jev_fd_close(ch->input);
    ch->input = JEV_INVALID_FD;
    for (size_t i = 0u; i < ch->feeder.queue_len; i += 1u) {
        serve_ticket_unref((serve_ticket_t *)ch->feeder.queue[i].id);
        ch->feeder.queue[i].id = NULL;
    }
    jev_feeder_free(&ch->feeder);
    jev_session_child_unref(ch->child);
    ch->child = NULL;
    free(ch->dir);
    free(ch->public_id);
    ch->dir = NULL;
    ch->public_id = NULL;
}

static void serve_state_free(serve_state_t *st) {
    if (!st) return;
    jev_hub_free(&st->hub);
    for (size_t i = 0u; i < st->children_len; i += 1u) {
        serve_child_io_free(&st->children[i]);
    }
    free(st->children);
    for (size_t i = 0u; i < st->watches_len; i += 1u) {
        serve_cancel_flag_unref(st->watches[i]);
    }
    free(st->watches);
    for (size_t i = 0u; i < st->decisions_len; i += 1u) {
        free(st->decisions[i].key);
        serve_cancel_flag_unref(st->decisions[i].cancel);
        serve_ticket_unref(st->decisions[i].ticket);
    }
    free(st->decisions);
    free(st->ending_message);
    memset(st, 0, sizeof(*st));
}

static void serve_settings_free(serve_settings_t *cfg) {
    if (!cfg) return;
    jev_strvec_free(&cfg->self_argv);
    free(cfg->platform);
    memset(cfg, 0, sizeof(*cfg));
}

static void serve_session_unref(serve_session_t *s) {
    if (!s) return;
    if (atomic_fetch_sub_explicit(&s->refs, 1u, memory_order_acq_rel) == 1u) {
        jev_watchdog_free(s->watchdog);
        jev_session_free(s->jev);
        serve_state_free(&s->state);
        serve_settings_free(&s->settings);
        serve_mutex_destroy(&s->stdout_lock);
        serve_cond_destroy(&s->done_cv);
        serve_mutex_destroy(&s->state_lock);
        free(s);
    }
}

static serve_ticket_t *serve_ticket_ref(serve_ticket_t *t) {
    if (!t) return NULL;
    atomic_fetch_add_explicit(&t->refs, 1u, memory_order_relaxed);
    return t;
}

static void serve_ticket_unref(serve_ticket_t *t) {
    if (!t) return;
    if (atomic_fetch_sub_explicit(&t->refs, 1u, memory_order_acq_rel) == 1u) {
        jev_json_free(t->id);
        serve_session_unref(t->session);
        free(t);
    }
}

static void serve_ticket_send(serve_ticket_t *t, bool ok,
                              const char *result_json, size_t result_len,
                              const jev_err_t *err) {
    if (!t) return;
    if (atomic_exchange_explicit(&t->answered, true, memory_order_seq_cst)) {
        return;
    }
    jev_buf_t line;
    jev_buf_init(&line);
    jev_serve_respond_into(t->id, ok, result_json, result_len, err, &line);
    serve_session_println(t->session, jev_buf_cstr(&line), line.len);
    jev_buf_free(&line);

    jev_strvec_t finish_dirs;
    jev_strvec_init(&finish_dirs);
    bool should_finalize = false;

    serve_mutex_lock(&t->session->state_lock);
    (void)jev_hub_answer(&t->session->state.hub);
    should_finalize = serve_session_try_conclude_locked(t->session, &finish_dirs);
    serve_mutex_unlock(&t->session->state_lock);

    if (should_finalize) {
        serve_session_finalize(t->session, &finish_dirs);
    }
    jev_strvec_free(&finish_dirs);
}

/* ---- State container helpers (caller holds state_lock) ------------------ */

static serve_child_io_t *serve_find_child_locked(serve_state_t *st,
                                                 const char *dir, size_t dir_len) {
    for (size_t i = 0u; i < st->children_len; i += 1u) {
        if (st->children[i].dir_len == dir_len
            && memcmp(st->children[i].dir, dir, dir_len) == 0) {
            return &st->children[i];
        }
    }
    return NULL;
}

static void serve_insert_child_locked(serve_state_t *st, serve_child_io_t item) {
    serve_child_io_t *existing = serve_find_child_locked(st, item.dir, item.dir_len);
    if (existing) {
        serve_child_io_free(existing);
        *existing = item;
        return;
    }
    if (st->children_len == st->children_cap) {
        size_t next = (st->children_cap > 0u) ? (st->children_cap * 2u) : 8u;
        st->children = (serve_child_io_t *)jev_xrealloc(
            st->children, next * sizeof(serve_child_io_t));
        st->children_cap = next;
    }
    st->children[st->children_len++] = item;
}

static void serve_watches_push_locked(serve_state_t *st, serve_cancel_flag_t *flag) {
    if (st->watches_len == st->watches_cap) {
        size_t next = (st->watches_cap > 0u) ? (st->watches_cap * 2u) : 8u;
        st->watches = (serve_cancel_flag_t **)jev_xrealloc(
            st->watches, next * sizeof(serve_cancel_flag_t *));
        st->watches_cap = next;
    }
    st->watches[st->watches_len++] = serve_cancel_flag_ref(flag);
}

static void serve_watches_remove_locked(serve_state_t *st, const serve_cancel_flag_t *flag) {
    size_t write_idx = 0u;
    for (size_t i = 0u; i < st->watches_len; i += 1u) {
        if (st->watches[i] == flag) {
            serve_cancel_flag_unref(st->watches[i]);
        } else {
            st->watches[write_idx++] = st->watches[i];
        }
    }
    st->watches_len = write_idx;
}

static void serve_decisions_insert_locked(serve_state_t *st,
                                          const char *key, size_t key_len,
                                          serve_cancel_flag_t *cancel,
                                          serve_ticket_t *ticket) {
    for (size_t i = 0u; i < st->decisions_len; i += 1u) {
        if (st->decisions[i].key_len == key_len
            && memcmp(st->decisions[i].key, key, key_len) == 0) {
            serve_cancel_flag_unref(st->decisions[i].cancel);
            serve_ticket_unref(st->decisions[i].ticket);
            st->decisions[i].cancel = serve_cancel_flag_ref(cancel);
            st->decisions[i].ticket = serve_ticket_ref(ticket);
            return;
        }
    }
    if (st->decisions_len == st->decisions_cap) {
        size_t next = (st->decisions_cap > 0u) ? (st->decisions_cap * 2u) : 8u;
        st->decisions = (serve_decision_entry_t *)jev_xrealloc(
            st->decisions, next * sizeof(serve_decision_entry_t));
        st->decisions_cap = next;
    }
    serve_decision_entry_t *e = &st->decisions[st->decisions_len++];
    e->key = jev_xstrndup(key, key_len);
    e->key_len = key_len;
    e->cancel = serve_cancel_flag_ref(cancel);
    e->ticket = serve_ticket_ref(ticket);
}

static bool serve_decisions_pop_locked(serve_state_t *st,
                                       const char *key, size_t key_len,
                                       serve_cancel_flag_t **out_cancel,
                                       serve_ticket_t **out_ticket) {
    for (size_t i = 0u; i < st->decisions_len; i += 1u) {
        if (st->decisions[i].key_len == key_len
            && memcmp(st->decisions[i].key, key, key_len) == 0) {
            *out_cancel = st->decisions[i].cancel;
            *out_ticket = st->decisions[i].ticket;
            free(st->decisions[i].key);
            st->decisions_len -= 1u;
            if (i < st->decisions_len) {
                st->decisions[i] = st->decisions[st->decisions_len];
            }
            return true;
        }
    }
    return false;
}

static void serve_decisions_remove_if_same_locked(serve_state_t *st,
                                                  const char *key, size_t key_len,
                                                  const serve_cancel_flag_t *expected) {
    for (size_t i = 0u; i < st->decisions_len; i += 1u) {
        if (st->decisions[i].key_len == key_len
            && memcmp(st->decisions[i].key, key, key_len) == 0) {
            if (st->decisions[i].cancel == expected) {
                free(st->decisions[i].key);
                serve_cancel_flag_unref(st->decisions[i].cancel);
                serve_ticket_unref(st->decisions[i].ticket);
                st->decisions_len -= 1u;
                if (i < st->decisions_len) {
                    st->decisions[i] = st->decisions[st->decisions_len];
                }
            }
            return;
        }
    }
}

/* ---- Session creation, time, I/O & ticketing ---------------------------- */

static serve_session_t *serve_session_new(uint64_t timeout_ms,
                                          char *self_path_owned, size_t self_path_len,
                                          jev_serve_defaults_t defaults,
                                          char *platform_owned, size_t platform_len,
                                          jev_client_t *client,
                                          uint32_t decision_concurrency) {
    serve_session_t *s = (serve_session_t *)jev_xcalloc(1u, sizeof(*s));
    serve_mutex_init(&s->state_lock);
    serve_cond_init(&s->done_cv);
    serve_mutex_init(&s->stdout_lock);

    jev_strvec_init(&s->settings.self_argv);
    jev_strvec_push_take(&s->settings.self_argv, self_path_owned, self_path_len);
    s->settings.platform = platform_owned;
    s->settings.platform_len = platform_len;
    s->settings.defaults = defaults;
    s->settings.timeout = timeout_ms;

    jev_hub_init(&s->state.hub);
    s->state.ending_message = jev_xstrdup("");
    s->state.ending_message_len = 0u;
    s->state.concluded_code = 0;
    s->state.has_concluded_code = false;

    jev_strvec_t reaper;
    jev_strvec_clone(&s->settings.self_argv, &reaper);
    jev_strvec_push(&reaper, "--RTS");
    jev_strvec_push(&reaper, "__session-reaper");
    s->watchdog = jev_watchdog_new((const char *const *)reaper.items,
                                   reaper.lens, reaper.len);
    jev_strvec_free(&reaper);

    s->jev = jev_session_with_concurrency(client, decision_concurrency);
    s->started_ms = jev_sys_now_ms();
    atomic_init(&s->refs, 1u);
    s->stdout_gone = false;
    return s;
}

static void serve_session_println(serve_session_t *s, const char *text, size_t len) {
    serve_mutex_lock(&s->stdout_lock);
    if (s->stdout_gone) {
        serve_mutex_unlock(&s->stdout_lock);
        return;
    }
    jev_buf_t buf;
    jev_buf_init_cap(&buf, len + 1u);
    if (text && len > 0u) {
        jev_buf_append(&buf, text, len);
    }
    jev_buf_push(&buf, '\n');
    if (!serve_write_std(false, jev_buf_cstr(&buf), buf.len)) {
        s->stdout_gone = true;
    }
    jev_buf_free(&buf);
    serve_mutex_unlock(&s->stdout_lock);
}

static uint64_t serve_elapsed_ms(const serve_session_t *s) {
    uint64_t now = jev_sys_now_ms();
    return (now >= s->started_ms) ? (now - s->started_ms) : UINT64_C(0);
}

static uint64_t serve_scope_remaining(const serve_session_t *s) {
    jev_time_budget_t budget = {
        .started = UINT64_C(0),
        .duration = s->settings.timeout,
    };
    return jev_time_remaining(budget, serve_elapsed_ms(s));
}

static uint64_t serve_remaining(const serve_session_t *s) {
    uint64_t rem = serve_scope_remaining(s);
    return (rem < JEV_SERVE_MAX_TIMEOUT) ? rem : JEV_SERVE_MAX_TIMEOUT;
}

static uint64_t serve_child_left(const serve_session_t *s) {
    uint32_t capped = jev_time_cap(serve_scope_remaining(s), JEV_TIME_JOB_MAX);
    return jev_serve_left((uint64_t)capped);
}

static serve_ticket_t *serve_session_ticket(serve_session_t *s, jev_json_t *id_owned) {
    serve_mutex_lock(&s->state_lock);
    (void)jev_hub_accept(&s->state.hub);
    serve_mutex_unlock(&s->state_lock);

    serve_ticket_t *t = (serve_ticket_t *)jev_xcalloc(1u, sizeof(*t));
    t->session = serve_session_ref(s);
    t->id = id_owned;
    atomic_init(&t->refs, 1u);
    atomic_init(&t->answered, false);
    return t;
}

static void serve_session_reply(serve_session_t *s, jev_json_t *id_owned,
                                bool ok, const char *result_json, size_t result_len,
                                const jev_err_t *err) {
    serve_ticket_t *t = serve_session_ticket(s, id_owned);
    serve_ticket_send(t, ok, result_json, result_len, err);
    serve_ticket_unref(t);
}

static void serve_session_refuse(serve_session_t *s, jev_json_t *id_owned,
                                 int32_t code, const char *msg) {
    jev_err_t err;
    jev_err_init(&err);
    jev_err_set(&err, code, msg);
    serve_session_reply(s, id_owned, false, NULL, 0u, &err);
    jev_err_free(&err);
}

/* ---- Subprocess, watch & step execution --------------------------------- */

static bool serve_subprocess(const jev_serve_call_t *call,
                             jev_buf_t *out, jev_err_t *err) {
    jev_proc_raw_t raw;
    memset(&raw, 0, sizeof(raw));
    jev_err_t cap_err;
    jev_err_init(&cap_err);
    bool started_ok = jev_proc_capture(
        (const char *const *)call->argv.items,
        call->argv.lens,
        call->argv.len,
        (const uint8_t *)(call->input ? call->input : ""),
        call->input_len,
        call->timeout,
        JEV_SERVE_CAPTURE_MAX,
        NULL, 0u, false,
        NULL,
        &raw, &cap_err);
    bool ok = jev_serve_outcome(
        started_ok, &cap_err,
        raw.code, raw.flags,
        raw.stdout_bytes, raw.stdout_len,
        raw.stderr_bytes, raw.stderr_len,
        call->many, out, err);
    jev_proc_raw_free(&raw);
    jev_err_free(&cap_err);
    return ok;
}

typedef struct serve_watch_timer_arg {
    serve_cancel_flag_t *cancel;
    serve_cancel_flag_t *done;
    uint64_t limit_ms;
} serve_watch_timer_arg_t;

static void serve_watch_timer_body(void *raw) {
    serve_watch_timer_arg_t *a = (serve_watch_timer_arg_t *)raw;
    uint64_t start = jev_sys_now_ms();
    while (!atomic_load_explicit(&a->done->flag, memory_order_seq_cst)) {
        uint64_t now = jev_sys_now_ms();
        uint64_t elapsed = (now >= start) ? (now - start) : UINT64_C(0);
        if (elapsed >= a->limit_ms) {
            atomic_store_explicit(&a->cancel->flag, true, memory_order_seq_cst);
            break;
        }
        jev_sys_sleep_ms(UINT64_C(25));
    }
    serve_cancel_flag_unref(a->cancel);
    serve_cancel_flag_unref(a->done);
    free(a);
}

static void serve_watch_line_cb(const char *line, size_t len, void *ctx) {
    jev_strvec_t *lines = (jev_strvec_t *)ctx;
    jev_strvec_push_n(lines, line ? line : "", line ? len : 0u);
}

static bool serve_run_watch(serve_session_t *s,
                            const char *job, size_t job_len,
                            const char *literal, size_t literal_len,
                            bool has_timeout, uint64_t timeout,
                            uint64_t remaining,
                            jev_buf_t *out, jev_err_t *err) {
    uint64_t ms = jev_serve_inner(has_timeout, timeout, s->settings.defaults.watch, remaining);
    if (ms == UINT64_C(0)) {
        jev_serve_expired(err);
        return false;
    }

    serve_cancel_flag_t *cancel = serve_cancel_flag_new();
    serve_mutex_lock(&s->state_lock);
    serve_watches_push_locked(&s->state, cancel);
    serve_mutex_unlock(&s->state_lock);

    serve_cancel_flag_t *done_flag = serve_cancel_flag_new();
    serve_watch_timer_arg_t *ta = (serve_watch_timer_arg_t *)jev_xmalloc(sizeof(*ta));
    ta->cancel = serve_cancel_flag_ref(cancel);
    ta->done = serve_cancel_flag_ref(done_flag);
    ta->limit_ms = ms + JEV_SERVE_GRACE;
    if (!serve_spawn_detached(serve_watch_timer_body, ta)) {
        serve_cancel_flag_unref(ta->cancel);
        serve_cancel_flag_unref(ta->done);
        free(ta);
    }

    jev_buf_t ms_buf;
    jev_buf_init(&ms_buf);
    jev_buf_append_u64(&ms_buf, ms);

    jev_strvec_t lines;
    jev_strvec_init(&lines);
    jev_err_t watch_err;
    jev_err_init(&watch_err);
    bool res_ok = jev_monitor_watch(job, job_len,
                                    jev_buf_cstr(&ms_buf), ms_buf.len,
                                    literal, literal_len,
                                    serve_watch_line_cb, &lines,
                                    &cancel->flag, &watch_err);
    jev_buf_free(&ms_buf);

    atomic_store_explicit(&done_flag->flag, true, memory_order_seq_cst);
    serve_mutex_lock(&s->state_lock);
    serve_watches_remove_locked(&s->state, cancel);
    serve_mutex_unlock(&s->state_lock);

    serve_cancel_flag_unref(done_flag);
    serve_cancel_flag_unref(cancel);

    bool ok = false;
    if (res_ok) {
        ok = jev_serve_relayed(0, &lines, false, NULL, 0u, true, out, err);
    } else {
        const char *em = jev_err_msg(&watch_err);
        ok = jev_serve_relayed(watch_err.code, &lines, true, em, strlen(em), true, out, err);
    }
    jev_err_free(&watch_err);
    jev_strvec_free(&lines);
    return ok;
}

static bool serve_run_step(serve_session_t *s, const jev_serve_op_t *op,
                           uint64_t remaining, jev_buf_t *out, jev_err_t *err) {
    if (op->kind == JEV_OP_WATCH) {
        const char *job = op->u.watch.job ? op->u.watch.job : "";
        return serve_run_watch(s, job, strlen(job),
                               op->u.watch.literal ? op->u.watch.literal : "",
                               op->u.watch.literal_len,
                               op->u.watch.has_timeout, op->u.watch.timeout,
                               remaining, out, err);
    }
    jev_serve_call_t call;
    memset(&call, 0, sizeof(call));
    if (!jev_serve_plan(&s->settings.self_argv, op, s->settings.defaults,
                        remaining, &call, err)) {
        return false;
    }
    bool ok = serve_subprocess(&call, out, err);
    jev_serve_call_free(&call);
    return ok;
}

/* ---- Feeder effects & background pipe writer ---------------------------- */

typedef struct serve_write_task {
    serve_session_t *sess;
    serve_ticket_t *ticket;
    char *dir;
    size_t dir_len;
    char *text;
    size_t text_len;
    jev_fd_t fd;
} serve_write_task_t;

typedef struct serve_respond_item {
    serve_ticket_t *ticket;
    char *json;
    size_t json_len;
    jev_err_t err;
    bool ok;
    uint8_t _pad[7];
} serve_respond_item_t;

static void serve_write_task_body(void *raw) {
    serve_write_task_t *wt = (serve_write_task_t *)raw;
    bool ok = false;
    if (jev_fd_valid(wt->fd)) {
        jev_err_t werr;
        jev_err_init(&werr);
        ok = jev_fd_write_all(wt->fd,
                              (const uint8_t *)(wt->text ? wt->text : ""),
                              wt->text_len, &werr);
        jev_err_free(&werr);
    }

    jev_feeder_effects_t next_effects;
    jev_feeder_effects_init(&next_effects);
    jev_fd_t leftover_fd = wt->fd;
    bool ticket_transferred = false;

    serve_mutex_lock(&wt->sess->state_lock);
    serve_child_io_t *ch = serve_find_child_locked(&wt->sess->state, wt->dir, wt->dir_len);
    if (ch) {
        if (!jev_fd_valid(ch->input)) {
            ch->input = leftover_fd;
            leftover_fd = JEV_INVALID_FD;
        }
        jev_feeder_wrote(&ch->feeder, wt->ticket, ok, wt->text_len, &next_effects);
        ticket_transferred = true;
    }
    serve_mutex_unlock(&wt->sess->state_lock);

    jev_fd_close(leftover_fd);
    if (!ticket_transferred) {
        serve_ticket_unref(wt->ticket);
    }

    serve_session_apply_effects(wt->sess, wt->dir, wt->dir_len, &next_effects);
    jev_feeder_effects_free(&next_effects);

    free(wt->dir);
    free(wt->text);
    serve_session_unref(wt->sess);
    free(wt);
}

static void serve_session_apply_effects(serve_session_t *s,
                                        const char *dir, size_t dir_len,
                                        jev_feeder_effects_t *effects) {
    if (!effects || effects->len == 0u) return;

    serve_write_task_t **to_write = NULL;
    size_t to_write_len = 0u;
    size_t to_write_cap = 0u;

    serve_respond_item_t *to_respond = NULL;
    size_t to_respond_len = 0u;
    size_t to_respond_cap = 0u;

    jev_fd_t *to_close = NULL;
    size_t to_close_len = 0u;
    size_t to_close_cap = 0u;

    serve_mutex_lock(&s->state_lock);
    for (size_t i = 0u; i < effects->len; i += 1u) {
        jev_feeder_effect_t *fx = &effects->items[i];
        switch (fx->kind) {
        case JEV_FEEDER_EFFECT_CLOSE: {
            serve_child_io_t *ch = serve_find_child_locked(&s->state, dir, dir_len);
            if (ch && jev_fd_valid(ch->input)) {
                if (to_close_len == to_close_cap) {
                    size_t next = (to_close_cap > 0u) ? (to_close_cap * 2u) : 4u;
                    to_close = (jev_fd_t *)jev_xrealloc(to_close, next * sizeof(jev_fd_t));
                    to_close_cap = next;
                }
                to_close[to_close_len++] = ch->input;
                ch->input = JEV_INVALID_FD;
            }
            break;
        }
        case JEV_FEEDER_EFFECT_RESPOND: {
            jev_hub_fed(&s->state.hub, dir);
            serve_child_io_t *ch = serve_find_child_locked(&s->state, dir, dir_len);
            if (to_respond_len == to_respond_cap) {
                size_t next = (to_respond_cap > 0u) ? (to_respond_cap * 2u) : 4u;
                to_respond = (serve_respond_item_t *)jev_xrealloc(
                    to_respond, next * sizeof(serve_respond_item_t));
                to_respond_cap = next;
            }
            serve_respond_item_t *ri = &to_respond[to_respond_len++];
            memset(ri, 0, sizeof(*ri));
            jev_err_init(&ri->err);
            ri->ticket = (serve_ticket_t *)fx->id;
            fx->id = NULL;
            if (fx->error.has_err) {
                ri->ok = false;
                jev_err_move(&ri->err, &fx->error);
            } else {
                ri->ok = true;
                if (ch) {
                    ri->json = jev_jobs_write_json(ch->public_id, ch->public_id_len,
                                                   fx->bytes, fx->closed, &ri->json_len);
                } else {
                    jev_buf_t cid;
                    jev_buf_init_cap(&cid, dir_len + 2u);
                    jev_buf_append_c(&cid, "s-");
                    jev_buf_append(&cid, dir, dir_len);
                    ri->json = jev_jobs_write_json(jev_buf_cstr(&cid), cid.len,
                                                   fx->bytes, fx->closed, &ri->json_len);
                    jev_buf_free(&cid);
                }
            }
            break;
        }
        case JEV_FEEDER_EFFECT_WRITE: {
            serve_child_io_t *ch = serve_find_child_locked(&s->state, dir, dir_len);
            jev_fd_t fd = JEV_INVALID_FD;
            if (ch && jev_fd_valid(ch->input)) {
                fd = ch->input;
                ch->input = JEV_INVALID_FD;
            }
            serve_write_task_t *wt = (serve_write_task_t *)jev_xcalloc(1u, sizeof(*wt));
            wt->sess = serve_session_ref(s);
            wt->ticket = (serve_ticket_t *)fx->id;
            fx->id = NULL;
            wt->dir = jev_xstrndup(dir, dir_len);
            wt->dir_len = dir_len;
            wt->text = fx->text;
            wt->text_len = fx->text_len;
            fx->text = NULL;
            fx->text_len = 0u;
            wt->fd = fd;

            if (to_write_len == to_write_cap) {
                size_t next = (to_write_cap > 0u) ? (to_write_cap * 2u) : 4u;
                to_write = (serve_write_task_t **)jev_xrealloc(
                    to_write, next * sizeof(serve_write_task_t *));
                to_write_cap = next;
            }
            to_write[to_write_len++] = wt;
            break;
        }
        }
    }
    serve_mutex_unlock(&s->state_lock);

    /* Close pipes outside the lock. */
    for (size_t i = 0u; i < to_close_len; i += 1u) {
        jev_fd_close(to_close[i]);
    }
    free(to_close);

    /* Send responses outside the lock. */
    for (size_t i = 0u; i < to_respond_len; i += 1u) {
        serve_respond_item_t *ri = &to_respond[i];
        serve_ticket_send(ri->ticket, ri->ok, ri->json, ri->json_len, &ri->err);
        serve_ticket_unref(ri->ticket);
        free(ri->json);
        jev_err_free(&ri->err);
    }
    free(to_respond);

    /* Run pipe writes in background threads so a slow child never blocks `stop`. */
    for (size_t i = 0u; i < to_write_len; i += 1u) {
        serve_write_task_t *wt = to_write[i];
        if (!serve_spawn_detached(serve_write_task_body, wt)) {
            serve_write_task_body(wt);
        }
    }
    free(to_write);
}

/* ---- Session child spawning & lifecycle hooks --------------------------- */

static void serve_refresh_finished(serve_session_t *s) {
    jev_strvec_t candidates;
    jev_strvec_init(&candidates);

    serve_mutex_lock(&s->state_lock);
    for (size_t i = 0u; i < s->state.hub.children_len; i += 1u) {
        const jev_hub_child_t *c = &s->state.hub.children[i].child;
        if (c->live && !c->finished) {
            jev_strvec_push(&candidates, s->state.hub.children[i].dir);
        }
    }
    serve_mutex_unlock(&s->state_lock);

    jev_strvec_t done_dirs;
    jev_strvec_init(&done_dirs);
    for (size_t i = 0u; i < candidates.len; i += 1u) {
        char *text = NULL;
        size_t text_len = 0u;
        jev_err_t tmp_err;
        jev_err_init(&tmp_err);
        if (jev_store_read_job_file(candidates.items[i], candidates.lens[i],
                                    "receipt.json", 12u,
                                    JEV_JOBS_DRIVER_SPOOL_LIMIT,
                                    &text, &text_len, &tmp_err)) {
            if (text_len > 0u) {
                jev_strvec_push_n(&done_dirs, candidates.items[i], candidates.lens[i]);
            }
            free(text);
        }
        jev_err_free(&tmp_err);
    }

    if (done_dirs.len > 0u) {
        serve_mutex_lock(&s->state_lock);
        for (size_t i = 0u; i < done_dirs.len; i += 1u) {
            jev_hub_finished(&s->state.hub, done_dirs.items[i]);
        }
        serve_mutex_unlock(&s->state_lock);
    }
    jev_strvec_free(&done_dirs);
    jev_strvec_free(&candidates);
}

typedef struct serve_hook_ctx {
    serve_session_t *sess;
    char *dir;
    size_t dir_len;
} serve_hook_ctx_t;

static void serve_hook_spawned(uint32_t pid, void *ctx) {
    serve_hook_ctx_t *h = (serve_hook_ctx_t *)ctx;
    serve_mutex_lock(&h->sess->state_lock);
    (void)jev_hub_spawned(&h->sess->state.hub, h->dir);
    serve_mutex_unlock(&h->sess->state_lock);
    jev_watchdog_add(h->sess->watchdog, pid, h->dir, h->dir_len);
}

static void serve_hook_reaped(uint32_t pid, void *ctx) {
    serve_hook_ctx_t *h = (serve_hook_ctx_t *)ctx;
    serve_mutex_lock(&h->sess->state_lock);
    (void)jev_hub_reaped(&h->sess->state.hub, h->dir);
    serve_mutex_unlock(&h->sess->state_lock);
    jev_watchdog_remove(h->sess->watchdog, pid, h->dir, h->dir_len);
}

static void serve_hook_ended(bool published, void *ctx) {
    (void)published;
    serve_hook_ctx_t *h = (serve_hook_ctx_t *)ctx;
    jev_strvec_t finish_dirs;
    jev_strvec_init(&finish_dirs);
    bool should_finalize = false;

    serve_mutex_lock(&h->sess->state_lock);
    (void)jev_hub_exited(&h->sess->state.hub, h->dir);
    should_finalize = serve_session_try_conclude_locked(h->sess, &finish_dirs);
    serve_mutex_unlock(&h->sess->state_lock);

    if (should_finalize) {
        serve_session_finalize(h->sess, &finish_dirs);
    }
    jev_strvec_free(&finish_dirs);

    free(h->dir);
    serve_session_unref(h->sess);
    free(h);
}

static void serve_fail_child(serve_session_t *s, const char *dir,
                             const jev_err_t *err, serve_ticket_t *ticket) {
    jev_strvec_t finish_dirs;
    jev_strvec_init(&finish_dirs);
    bool should_finalize = false;

    serve_mutex_lock(&s->state_lock);
    (void)jev_hub_exited(&s->state.hub, dir);
    should_finalize = serve_session_try_conclude_locked(s, &finish_dirs);
    serve_mutex_unlock(&s->state_lock);

    if (should_finalize) {
        serve_session_finalize(s, &finish_dirs);
    }
    jev_strvec_free(&finish_dirs);

    serve_ticket_send(ticket, false, NULL, 0u, err);
    serve_ticket_unref(ticket);
}

static void serve_handle_spawn(serve_session_t *s,
                               jev_json_t *id_owned,
                               const jev_strvec_t *argv,
                               bool pipe,
                               bool has_timeout, uint64_t timeout,
                               const char *label, size_t label_len,
                               const char *cwd, size_t cwd_len,
                               uint64_t spool_bytes) {
    serve_mutex_lock(&s->state_lock);
    bool has_room = jev_hub_room(&s->state.hub);
    serve_mutex_unlock(&s->state_lock);
    if (!has_room) {
        serve_refresh_finished(s);
    }
    serve_mutex_lock(&s->state_lock);
    bool has_room2 = jev_hub_room(&s->state.hub);
    serve_mutex_unlock(&s->state_lock);
    if (!has_room2) {
        serve_session_refuse(s, id_owned, 22, JEV_SERVE_TOO_MANY_CHILDREN_MSG);
        return;
    }

    uint64_t lifetime = jev_serve_child_lifetime(has_timeout, timeout, serve_child_left(s));
    serve_ticket_t *ticket = serve_session_ticket(s, id_owned);

    jev_err_t err;
    jev_err_init(&err);

    if (cwd_len > 0u) {
        jev_err_t dir_err;
        jev_err_init(&dir_err);
        bool ok_dir = jev_store_directory(cwd, cwd_len, &dir_err);
        jev_err_free(&dir_err);
        if (!ok_dir) {
            jev_err_set(&err, 2, "cwd must be an existing directory");
            serve_ticket_send(ticket, false, NULL, 0u, &err);
            serve_ticket_unref(ticket);
            jev_err_free(&err);
            return;
        }
    }

    char *dir = NULL;
    size_t dir_len = 0u;
    if (!jev_store_make(JEV_JOBS_DRIVER_MAX_JOBS, &dir, &dir_len, &err)) {
        serve_ticket_send(ticket, false, NULL, 0u, &err);
        serve_ticket_unref(ticket);
        jev_err_free(&err);
        return;
    }

    serve_mutex_lock(&s->state_lock);
    const char *start_err = jev_hub_starting(&s->state.hub, dir);
    serve_mutex_unlock(&s->state_lock);
    if (start_err != NULL) {
        jev_err_set(&err, 22, JEV_SERVE_TOO_MANY_CHILDREN_MSG);
        serve_ticket_send(ticket, false, NULL, 0u, &err);
        serve_ticket_unref(ticket);
        jev_err_free(&err);
        free(dir);
        return;
    }

    size_t clock_len = 0u;
    char *clock_str = jev_store_clock_ms(&clock_len);
    size_t meta_len = 0u;
    char *meta = jev_jobs_meta_with_spool(label, label_len,
                                          clock_str, clock_len,
                                          "session", 7u,
                                          pipe, spool_bytes,
                                          &meta_len);
    free(clock_str);

    if (!jev_store_put(dir, dir_len, "meta.json", 9u, meta, meta_len, &err)) {
        serve_fail_child(s, dir, &err, ticket);
        jev_err_free(&err);
        free(meta);
        free(dir);
        return;
    }

    serve_hook_ctx_t *hctx = (serve_hook_ctx_t *)jev_xmalloc(sizeof(*hctx));
    hctx->sess = serve_session_ref(s);
    hctx->dir = jev_xstrndup(dir, dir_len);
    hctx->dir_len = dir_len;

    jev_session_hooks_t hooks = {
        .spawned = serve_hook_spawned,
        .spawned_ctx = hctx,
        .reaped = serve_hook_reaped,
        .reaped_ctx = hctx,
        .ended = serve_hook_ended,
        .ended_ctx = hctx,
    };

    jev_session_child_t *child = NULL;
    bool started = jev_session_start(dir, dir_len, meta, meta_len,
                                     (const char *const *)argv->items,
                                     argv->lens, argv->len,
                                     lifetime,
                                     cwd, cwd_len,
                                     pipe, &hooks, &child, &err);
    if (!started) {
        free(hctx->dir);
        serve_session_unref(hctx->sess);
        free(hctx);
        serve_fail_child(s, dir, &err, ticket);
    } else if (child == NULL) {
        free(hctx->dir);
        serve_session_unref(hctx->sess);
        free(hctx);
        jev_err_t stop_err;
        jev_err_init(&stop_err);
        (void)jev_store_put(dir, dir_len, "stop", 4u, "stop", 4u, &stop_err);
        jev_err_free(&stop_err);
        jev_err_set(&err, 1, JEV_SERVE_NOT_STARTED_MSG);
        serve_fail_child(s, dir, &err, ticket);
    } else {
        jev_fd_t input = jev_session_child_take_input(child);
        jev_buf_t pub;
        jev_buf_init_cap(&pub, dir_len + 2u);
        jev_buf_append_c(&pub, "s-");
        jev_buf_append(&pub, dir, dir_len);
        size_t pub_len = 0u;
        char *pub_id = jev_buf_take(&pub, &pub_len);

        serve_child_io_t item;
        memset(&item, 0, sizeof(item));
        item.dir = jev_xstrndup(dir, dir_len);
        item.dir_len = dir_len;
        item.public_id = pub_id;
        item.public_id_len = pub_len;
        item.child = child;
        jev_feeder_init(&item.feeder, pipe);
        item.input = input;

        serve_mutex_lock(&s->state_lock);
        serve_insert_child_locked(&s->state, item);
        jev_hub_ready(&s->state.hub, dir);
        serve_mutex_unlock(&s->state_lock);

        size_t run_len = 0u;
        char *run_json = jev_jobs_running(dir, dir_len, meta, meta_len, &run_len);
        serve_ticket_send(ticket, true, run_json, run_len, NULL);
        free(run_json);
        serve_ticket_unref(ticket);
    }

    jev_err_free(&err);
    free(meta);
    free(dir);
}

/* ---- Background worker task bodies -------------------------------------- */

typedef struct serve_step_task {
    serve_session_t *sess;
    serve_ticket_t *ticket;
    jev_serve_op_t op;
    uint64_t remaining;
} serve_step_task_t;

static void serve_step_task_body(void *raw) {
    serve_step_task_t *t = (serve_step_task_t *)raw;
    jev_buf_t out;
    jev_buf_init(&out);
    jev_err_t err;
    jev_err_init(&err);

    bool ok = serve_run_step(t->sess, &t->op, t->remaining, &out, &err);
    serve_ticket_send(t->ticket, ok, jev_buf_cstr(&out), out.len, &err);

    jev_buf_free(&out);
    jev_err_free(&err);
    jev_serve_op_free(&t->op);
    serve_ticket_unref(t->ticket);
    serve_session_unref(t->sess);
    free(t);
}

static void serve_spawn_step_task(serve_session_t *s, jev_json_t *id_owned,
                                  jev_serve_op_t *op_move, uint64_t remaining) {
    serve_step_task_t *t = (serve_step_task_t *)jev_xcalloc(1u, sizeof(*t));
    t->sess = serve_session_ref(s);
    t->ticket = serve_session_ticket(s, id_owned);
    t->op = *op_move;
    memset(op_move, 0, sizeof(*op_move));
    op_move->kind = JEV_OP_CAPABILITIES;
    t->remaining = remaining;
    if (!serve_spawn_detached(serve_step_task_body, t)) {
        serve_step_task_body(t);
    }
}

typedef struct serve_stop_task {
    serve_session_t *sess;
    serve_ticket_t *ticket;
    jev_session_child_t *child;
    char *dir;
    size_t dir_len;
} serve_stop_task_t;

static void serve_stop_task_body(void *raw) {
    serve_stop_task_t *t = (serve_stop_task_t *)raw;
    jev_buf_t out;
    jev_buf_init(&out);
    jev_err_t err;
    jev_err_init(&err);

    bool ok = jev_store_put(t->dir, t->dir_len, "stop", 4u, "stop", 4u, &err);
    if (ok) {
        jev_session_child_stop(t->child);

        jev_serve_op_t wait_op;
        memset(&wait_op, 0, sizeof(wait_op));
        wait_op.kind = JEV_OP_WAIT;
        wait_op.u.wait.job = jev_xstrndup(t->dir, t->dir_len);
        wait_op.u.wait.has_timeout = true;
        wait_op.u.wait.timeout = UINT64_C(3000);

        jev_serve_call_t call;
        memset(&call, 0, sizeof(call));
        ok = jev_serve_plan(&t->sess->settings.self_argv, &wait_op,
                            t->sess->settings.defaults,
                            serve_remaining(t->sess), &call, &err);
        jev_serve_op_free(&wait_op);
        if (ok) {
            ok = serve_subprocess(&call, &out, &err);
            jev_serve_call_free(&call);
        }
    }

    serve_ticket_send(t->ticket, ok, jev_buf_cstr(&out), out.len, &err);

    jev_buf_free(&out);
    jev_err_free(&err);
    free(t->dir);
    jev_session_child_unref(t->child);
    serve_ticket_unref(t->ticket);
    serve_session_unref(t->sess);
    free(t);
}

typedef struct serve_read_task {
    serve_ticket_t *ticket;
    char *job;
    size_t job_len;
    char *stream;
    size_t stream_len;
    uint64_t offset;
    uint64_t max_bytes;
    uint64_t wait_ms;
    bool base64;
    uint8_t _pad[7];
} serve_read_task_t;

static void serve_read_task_body(void *raw) {
    serve_read_task_t *t = (serve_read_task_t *)raw;
    char *json = NULL;
    size_t json_len = 0u;
    jev_err_t err;
    jev_err_init(&err);

    bool ok = jev_spool_read(t->job, t->job_len,
                             t->stream, t->stream_len,
                             t->offset, t->max_bytes, t->wait_ms,
                             t->base64, &json, &json_len, &err);
    serve_ticket_send(t->ticket, ok, json, json_len, &err);

    free(json);
    jev_err_free(&err);
    free(t->job);
    free(t->stream);
    serve_ticket_unref(t->ticket);
    free(t);
}

static void serve_spawn_read_task(serve_session_t *s, jev_json_t *id_owned,
                                  const char *job, size_t job_len,
                                  const char *stream, size_t stream_len,
                                  uint64_t offset, uint64_t max_bytes,
                                  uint64_t wait_ms, bool base64) {
    serve_read_task_t *t = (serve_read_task_t *)jev_xcalloc(1u, sizeof(*t));
    t->ticket = serve_session_ticket(s, id_owned);
    t->job = jev_xstrndup(job ? job : "", job ? job_len : 0u);
    t->job_len = job ? job_len : 0u;
    t->stream = jev_xstrndup(stream ? stream : "", stream ? stream_len : 0u);
    t->stream_len = stream ? stream_len : 0u;
    t->offset = offset;
    t->max_bytes = max_bytes;
    t->wait_ms = wait_ms;
    t->base64 = base64;
    if (!serve_spawn_detached(serve_read_task_body, t)) {
        serve_read_task_body(t);
    }
}

typedef struct serve_jev_task {
    serve_session_t *sess;
    serve_ticket_t *ticket;
    serve_cancel_flag_t *cancel;
    jev_json_t *request;
    char *key;
    size_t key_len;
    char *provider;
    size_t provider_len;
    char *credential;
    size_t credential_len;
    uint64_t timeout;
    bool has_timeout;
    uint8_t _pad[7];
} serve_jev_task_t;

static void serve_jev_task_body(void *raw) {
    serve_jev_task_t *t = (serve_jev_task_t *)raw;
    jev_buf_t out;
    jev_buf_init(&out);
    jev_err_t err;
    jev_err_init(&err);
    bool ok = false;

    if (atomic_load_explicit(&t->cancel->flag, memory_order_seq_cst)) {
        jev_err_set(&err, 130, "decision cancelled");
    } else if (serve_remaining(t->sess) <= JEV_SERVE_GRACE) {
        jev_serve_expired(&err);
    } else {
        jev_buf_t checked;
        jev_buf_init(&checked);
        if (jev_serve_validated(t->request, &checked, &err)) {
            uint64_t cap = t->has_timeout ? t->timeout : JEV_SERVE_MAX_TIMEOUT;
            ok = jev_session_evaluate_encoded(
                t->sess->jev,
                serve_scope_remaining(t->sess),
                jev_buf_cstr(&checked), checked.len,
                cap,
                t->provider, t->provider_len,
                t->credential, t->credential_len,
                &out, &err);
        }
        jev_buf_free(&checked);
    }

    serve_mutex_lock(&t->sess->state_lock);
    serve_decisions_remove_if_same_locked(&t->sess->state, t->key, t->key_len, t->cancel);
    serve_mutex_unlock(&t->sess->state_lock);

    serve_ticket_send(t->ticket, ok, jev_buf_cstr(&out), out.len, &err);

    jev_buf_free(&out);
    jev_err_free(&err);
    jev_json_free(t->request);
    free(t->key);
    free(t->provider);
    free(t->credential);
    serve_cancel_flag_unref(t->cancel);
    serve_ticket_unref(t->ticket);
    serve_session_unref(t->sess);
    free(t);
}

typedef struct serve_decide_task {
    serve_session_t *sess;
    serve_ticket_t *ticket;
    serve_cancel_flag_t *cancel;
    jev_json_t *request;
    char *key;
    size_t key_len;
    char *credential;
    size_t credential_len;
    uint64_t timeout;
    bool has_timeout;
    bool speculative;
    uint8_t _pad[6];
} serve_decide_task_t;

static void serve_decide_task_body(void *raw) {
    serve_decide_task_t *t = (serve_decide_task_t *)raw;
    jev_buf_t out;
    jev_buf_init(&out);
    jev_err_t err;
    jev_err_init(&err);
    bool ok = false;

    if (atomic_load_explicit(&t->cancel->flag, memory_order_seq_cst)) {
        jev_err_set(&err, 130, "decision cancelled");
    } else if (serve_remaining(t->sess) <= JEV_SERVE_GRACE) {
        jev_serve_expired(&err);
    } else {
        jev_buf_t text;
        jev_buf_init(&text);
        if (jev_codec_encode_with_limit(t->request, JEV_SERVE_LINE_MAX, &text, &err)) {
            uint64_t cap = t->has_timeout ? t->timeout : JEV_SERVE_MAX_TIMEOUT;
            ok = jev_session_evaluate_decision_encoded_opts(
                t->sess->jev,
                serve_scope_remaining(t->sess),
                jev_buf_cstr(&text), text.len,
                t->credential, t->credential_len,
                cap,
                t->speculative,
                &t->cancel->flag,
                &out, &err);
        }
        jev_buf_free(&text);
    }

    serve_mutex_lock(&t->sess->state_lock);
    serve_decisions_remove_if_same_locked(&t->sess->state, t->key, t->key_len, t->cancel);
    serve_mutex_unlock(&t->sess->state_lock);

    serve_ticket_send(t->ticket, ok, jev_buf_cstr(&out), out.len, &err);

    jev_buf_free(&out);
    jev_err_free(&err);
    jev_json_free(t->request);
    free(t->key);
    free(t->credential);
    serve_cancel_flag_unref(t->cancel);
    serve_ticket_unref(t->ticket);
    serve_session_unref(t->sess);
    free(t);
}

/* ---- Request dispatch --------------------------------------------------- */

static void serve_handle_session_request(serve_session_t *s,
                                         jev_json_t *id_owned,
                                         jev_serve_op_t *op,
                                         const char *dir, size_t dir_len,
                                         uint64_t remaining) {
    serve_mutex_lock(&s->state_lock);
    bool is_addressed = (serve_find_child_locked(&s->state, dir, dir_len) != NULL)
        && (jev_hub_addressed(&s->state.hub, dir) != NULL);
    serve_mutex_unlock(&s->state_lock);

    if (!is_addressed) {
        jev_serve_op_free(op);
        serve_session_refuse(s, id_owned, 22, JEV_SERVE_UNKNOWN_CHILD_MSG);
        return;
    }

    switch (op->kind) {
    case JEV_OP_WRITE: {
        serve_mutex_lock(&s->state_lock);
        bool queued = jev_hub_queue(&s->state.hub, dir);
        serve_mutex_unlock(&s->state_lock);
        if (!queued) {
            jev_serve_op_free(op);
            serve_session_refuse(s, id_owned, 1, JEV_SERVE_TOO_MANY_PENDING_MSG);
            return;
        }
        serve_ticket_t *ticket = serve_session_ticket(s, id_owned);
        jev_feeder_effects_t effects;
        jev_feeder_effects_init(&effects);
        bool attached = false;

        serve_mutex_lock(&s->state_lock);
        serve_child_io_t *ch = serve_find_child_locked(&s->state, dir, dir_len);
        if (ch) {
            jev_feeder_arrive_write(&ch->feeder, ticket,
                                    op->u.write.text ? op->u.write.text : "",
                                    op->u.write.text_len, &effects);
            attached = true;
        }
        serve_mutex_unlock(&s->state_lock);

        jev_serve_op_free(op);
        if (!attached) {
            serve_ticket_unref(ticket);
        }
        serve_session_apply_effects(s, dir, dir_len, &effects);
        jev_feeder_effects_free(&effects);
        break;
    }
    case JEV_OP_CLOSE_INPUT: {
        serve_mutex_lock(&s->state_lock);
        bool queued = jev_hub_queue(&s->state.hub, dir);
        serve_mutex_unlock(&s->state_lock);
        if (!queued) {
            jev_serve_op_free(op);
            serve_session_refuse(s, id_owned, 1, JEV_SERVE_TOO_MANY_PENDING_MSG);
            return;
        }
        serve_ticket_t *ticket = serve_session_ticket(s, id_owned);
        jev_feeder_effects_t effects;
        jev_feeder_effects_init(&effects);
        bool attached = false;

        serve_mutex_lock(&s->state_lock);
        serve_child_io_t *ch = serve_find_child_locked(&s->state, dir, dir_len);
        if (ch) {
            jev_feeder_arrive_close(&ch->feeder, ticket, &effects);
            attached = true;
        }
        serve_mutex_unlock(&s->state_lock);

        jev_serve_op_free(op);
        if (!attached) {
            serve_ticket_unref(ticket);
        }
        serve_session_apply_effects(s, dir, dir_len, &effects);
        jev_feeder_effects_free(&effects);
        break;
    }
    case JEV_OP_STOP: {
        jev_session_child_t *child = NULL;
        serve_mutex_lock(&s->state_lock);
        if (!jev_hub_queue(&s->state.hub, dir)) {
            serve_mutex_unlock(&s->state_lock);
            jev_serve_op_free(op);
            serve_session_refuse(s, id_owned, 1, JEV_SERVE_TOO_MANY_PENDING_MSG);
            return;
        }
        serve_child_io_t *ch = serve_find_child_locked(&s->state, dir, dir_len);
        if (ch) {
            child = jev_session_child_ref(ch->child);
        }
        jev_hub_fed(&s->state.hub, dir);
        serve_mutex_unlock(&s->state_lock);

        jev_serve_op_free(op);
        if (!child) {
            serve_session_refuse(s, id_owned, 22, JEV_SERVE_UNKNOWN_CHILD_MSG);
            return;
        }

        serve_stop_task_t *st = (serve_stop_task_t *)jev_xcalloc(1u, sizeof(*st));
        st->sess = serve_session_ref(s);
        st->ticket = serve_session_ticket(s, id_owned);
        st->child = child;
        st->dir = jev_xstrndup(dir, dir_len);
        st->dir_len = dir_len;
        if (!serve_spawn_detached(serve_stop_task_body, st)) {
            serve_stop_task_body(st);
        }
        break;
    }
    case JEV_OP_READ: {
        uint64_t wait_ms = jev_serve_inner(op->u.read.has_wait, op->u.read.wait,
                                           UINT64_C(0), remaining);
        const char *stream = op->u.read.stream ? op->u.read.stream : "";
        serve_spawn_read_task(s, id_owned,
                              dir, dir_len,
                              stream, strlen(stream),
                              op->u.read.offset, op->u.read.max,
                              wait_ms, op->u.read.base64);
        jev_serve_op_free(op);
        break;
    }
    default: {
        jev_serve_retarget(op, dir, dir_len);
        serve_spawn_step_task(s, id_owned, op, remaining);
        break;
    }
    }
}

static void serve_handle_unaddressed(serve_session_t *s,
                                     jev_json_t *id_owned,
                                     jev_serve_op_t *op,
                                     uint64_t remaining) {
    switch (op->kind) {
    case JEV_OP_VALIDATE: {
        jev_buf_t out;
        jev_buf_init(&out);
        jev_err_t err;
        jev_err_init(&err);
        bool ok = jev_serve_validated(op->u.json_req.request, &out, &err);
        jev_serve_op_free(op);
        serve_session_reply(s, id_owned, ok, jev_buf_cstr(&out), out.len, &err);
        jev_buf_free(&out);
        jev_err_free(&err);
        break;
    }
    case JEV_OP_CAPABILITIES: {
        jev_serve_op_free(op);
        size_t cap_len = 0u;
        char *cap = jev_cli_capabilities(JEV_CLI_VERSION, strlen(JEV_CLI_VERSION),
                                         s->settings.platform, s->settings.platform_len,
                                         &cap_len);
        serve_session_reply(s, id_owned, true, cap, cap_len, NULL);
        free(cap);
        break;
    }
    case JEV_OP_SPAWN: {
        const char *label = op->u.spawn.label ? op->u.spawn.label : "";
        const char *cwd = op->u.spawn.cwd ? op->u.spawn.cwd : "";
        serve_handle_spawn(s, id_owned,
                           &op->u.spawn.argv,
                           op->u.spawn.pipe,
                           op->u.spawn.has_timeout, op->u.spawn.timeout,
                           label, strlen(label),
                           cwd, strlen(cwd),
                           op->u.spawn.spool_bytes);
        jev_serve_op_free(op);
        break;
    }
    case JEV_OP_LIST: {
        if (op->u.list.sessions) {
            jev_serve_op_free(op);
            jev_strvec_t started;
            jev_strvec_init(&started);
            serve_mutex_lock(&s->state_lock);
            jev_hub_started(&s->state.hub, &started);
            serve_mutex_unlock(&s->state_lock);

            jev_jobs_entry_t *entries = NULL;
            size_t entry_count = 0u;
            jev_jobs_inspect_all((const char *const *)started.items,
                                 started.lens, started.len,
                                 true, &entries, &entry_count);
            size_t json_len = 0u;
            char *json = jev_jobs_list_json(entries, entry_count, false, &json_len);
            serve_session_reply(s, id_owned, true, json, json_len, NULL);
            free(json);
            jev_jobs_entries_free(entries, entry_count);
            jev_strvec_free(&started);
        } else {
            serve_spawn_step_task(s, id_owned, op, remaining);
        }
        break;
    }
    case JEV_OP_WRITE: {
        const char *job = op->u.write.job ? op->u.write.job : "";
        const char *text = op->u.write.text ? op->u.write.text : "";
        char *json = NULL;
        size_t json_len = 0u;
        jev_err_t err;
        jev_err_init(&err);
        bool ok = jev_spool_queue_write(job, strlen(job), text, op->u.write.text_len,
                                        false, &json, &json_len, &err);
        jev_serve_op_free(op);
        serve_session_reply(s, id_owned, ok, json, json_len, &err);
        free(json);
        jev_err_free(&err);
        break;
    }
    case JEV_OP_CLOSE_INPUT: {
        const char *job = op->u.close_input.job ? op->u.close_input.job : "";
        char *json = NULL;
        size_t json_len = 0u;
        jev_err_t err;
        jev_err_init(&err);
        bool ok = jev_spool_queue_write(job, strlen(job), "", 0u,
                                        true, &json, &json_len, &err);
        jev_serve_op_free(op);
        serve_session_reply(s, id_owned, ok, json, json_len, &err);
        free(json);
        jev_err_free(&err);
        break;
    }
    case JEV_OP_READ: {
        uint64_t wait_ms = jev_serve_inner(op->u.read.has_wait, op->u.read.wait,
                                           UINT64_C(0), remaining);
        const char *job = op->u.read.job ? op->u.read.job : "";
        const char *stream = op->u.read.stream ? op->u.read.stream : "";
        serve_spawn_read_task(s, id_owned,
                              job, strlen(job),
                              stream, strlen(stream),
                              op->u.read.offset, op->u.read.max,
                              wait_ms, op->u.read.base64);
        jev_serve_op_free(op);
        break;
    }
    case JEV_OP_JEV: {
        jev_buf_t key_buf;
        jev_buf_init(&key_buf);
        jev_serve_encoded_id_into(id_owned, &key_buf);
        size_t key_len = 0u;
        char *key = jev_buf_take(&key_buf, &key_len);

        serve_cancel_flag_t *cancel = serve_cancel_flag_new();
        serve_ticket_t *ticket = serve_session_ticket(s, id_owned);

        serve_mutex_lock(&s->state_lock);
        serve_decisions_insert_locked(&s->state, key, key_len, cancel, ticket);
        serve_mutex_unlock(&s->state_lock);

        serve_jev_task_t *t = (serve_jev_task_t *)jev_xcalloc(1u, sizeof(*t));
        t->sess = serve_session_ref(s);
        t->ticket = ticket;
        t->cancel = cancel;
        t->request = op->u.jev.request;
        op->u.jev.request = NULL;
        t->key = key;
        t->key_len = key_len;
        t->provider = op->u.jev.provider ? op->u.jev.provider : jev_xstrdup("");
        t->provider_len = strlen(t->provider);
        op->u.jev.provider = NULL;
        t->credential = op->u.jev.credential ? op->u.jev.credential : jev_xstrdup("");
        t->credential_len = strlen(t->credential);
        op->u.jev.credential = NULL;
        t->timeout = op->u.jev.timeout;
        t->has_timeout = op->u.jev.has_timeout;
        jev_serve_op_free(op);

        if (!serve_spawn_detached(serve_jev_task_body, t)) {
            serve_jev_task_body(t);
        }
        break;
    }
    case JEV_OP_DECIDE: {
        jev_buf_t key_buf;
        jev_buf_init(&key_buf);
        jev_serve_encoded_id_into(id_owned, &key_buf);
        size_t key_len = 0u;
        char *key = jev_buf_take(&key_buf, &key_len);

        serve_cancel_flag_t *cancel = serve_cancel_flag_new();
        serve_ticket_t *ticket = serve_session_ticket(s, id_owned);

        serve_mutex_lock(&s->state_lock);
        serve_decisions_insert_locked(&s->state, key, key_len, cancel, ticket);
        serve_mutex_unlock(&s->state_lock);

        serve_decide_task_t *t = (serve_decide_task_t *)jev_xcalloc(1u, sizeof(*t));
        t->sess = serve_session_ref(s);
        t->ticket = ticket;
        t->cancel = cancel;
        t->request = op->u.decide.request;
        op->u.decide.request = NULL;
        t->key = key;
        t->key_len = key_len;
        t->credential = op->u.decide.credential ? op->u.decide.credential : jev_xstrdup("");
        t->credential_len = strlen(t->credential);
        op->u.decide.credential = NULL;
        t->timeout = op->u.decide.timeout;
        t->has_timeout = op->u.decide.has_timeout;
        t->speculative = op->u.decide.speculative;
        jev_serve_op_free(op);

        if (!serve_spawn_detached(serve_decide_task_body, t)) {
            serve_decide_task_body(t);
        }
        break;
    }
    case JEV_OP_CANCEL: {
        jev_buf_t key;
        jev_buf_init(&key);
        jev_serve_encoded_id_into(op->u.cancel.target_id, &key);
        jev_serve_op_free(op);

        serve_cancel_flag_t *flag = NULL;
        serve_ticket_t *target_ticket = NULL;
        serve_mutex_lock(&s->state_lock);
        bool found = serve_decisions_pop_locked(&s->state,
                                                jev_buf_cstr(&key), key.len,
                                                &flag, &target_ticket);
        serve_mutex_unlock(&s->state_lock);

        bool cancelled = false;
        if (found) {
            atomic_store_explicit(&flag->flag, true, memory_order_seq_cst);
            jev_err_t ce;
            jev_err_init(&ce);
            jev_err_set(&ce, 130, "decision cancelled");
            serve_ticket_send(target_ticket, false, NULL, 0u, &ce);
            jev_err_free(&ce);
            serve_cancel_flag_unref(flag);
            serve_ticket_unref(target_ticket);
            cancelled = true;
        }

        jev_buf_t res;
        jev_buf_init(&res);
        jev_buf_append_c(&res, "{\"cancelled\":");
        jev_buf_append_c(&res, cancelled ? "true" : "false");
        jev_buf_append_c(&res, ",\"targetId\":");
        jev_buf_append(&res, jev_buf_cstr(&key), key.len);
        jev_buf_push(&res, '}');

        serve_session_reply(s, id_owned, true, jev_buf_cstr(&res), res.len, NULL);
        jev_buf_free(&res);
        jev_buf_free(&key);
        break;
    }
    case JEV_OP_VALIDATE_DECISION: {
        jev_buf_t out;
        jev_buf_init(&out);
        jev_err_t err;
        jev_err_init(&err);
        bool ok = jev_serve_validated_decision_with(op->u.json_req.request,
                                                    jev_dec_wire_validate_request,
                                                    &out, &err);
        jev_serve_op_free(op);
        serve_session_reply(s, id_owned, ok, jev_buf_cstr(&out), out.len, &err);
        jev_buf_free(&out);
        jev_err_free(&err);
        break;
    }
    case JEV_OP_DECISION_PROVIDERS: {
        jev_serve_op_free(op);
        jev_json_t *prov = jev_dec_cfg_providers();
        jev_buf_t out;
        jev_buf_init(&out);
        jev_err_t err;
        jev_err_init(&err);
        bool ok = jev_codec_encode(prov, &out, &err);
        jev_json_free(prov);
        serve_session_reply(s, id_owned, ok, jev_buf_cstr(&out), out.len, &err);
        jev_buf_free(&out);
        jev_err_free(&err);
        break;
    }
    case JEV_OP_RESOLVE_DECISION: {
        jev_buf_t text;
        jev_buf_init(&text);
        jev_buf_t out;
        jev_buf_init(&out);
        jev_err_t err;
        jev_err_init(&err);
        bool ok = jev_codec_encode_with_limit(op->u.json_req.request,
                                              JEV_SERVE_LINE_MAX, &text, &err);
        jev_serve_op_free(op);
        if (ok) {
            ok = jev_dec_targets_offline(jev_buf_cstr(&text), text.len, &out, &err);
        }
        jev_buf_free(&text);
        serve_session_reply(s, id_owned, ok, jev_buf_cstr(&out), out.len, &err);
        jev_buf_free(&out);
        jev_err_free(&err);
        break;
    }
    default: {
        serve_spawn_step_task(s, id_owned, op, remaining);
        break;
    }
    }
}

static void serve_session_handle_line(serve_session_t *s, const uint8_t *bytes, size_t len) {
    if (len == 0u) {
        return;
    }
    serve_mutex_lock(&s->state_lock);
    bool serving = jev_hub_serving(&s->state.hub);
    serve_mutex_unlock(&s->state_lock);
    if (!serving) {
        return;
    }

    jev_json_t *value = NULL;
    jev_err_t err;
    jev_err_init(&err);
    if (!jev_serve_read_line(bytes, len, &value, &err)) {
        serve_session_reply(s, jev_json_null(), false, NULL, 0u, &err);
        jev_err_free(&err);
        return;
    }

    jev_json_t *id = jev_serve_id(value);
    jev_serve_op_t op;
    memset(&op, 0, sizeof(op));
    op.kind = JEV_OP_CAPABILITIES;
    if (!jev_serve_request(value, &op, &err)) {
        jev_json_free(value);
        serve_session_reply(s, id, false, NULL, 0u, &err);
        jev_err_free(&err);
        return;
    }
    jev_json_free(value);
    jev_err_free(&err);

    uint64_t remaining = serve_remaining(s);
    if (remaining <= JEV_SERVE_GRACE) {
        jev_serve_op_free(&op);
        serve_session_refuse(s, id, JEV_SERVE_EXPIRED_CODE, JEV_SERVE_EXPIRED_MSG);
        serve_session_begin_end(s, JEV_SERVE_EXPIRED_CODE, JEV_SERVE_EXPIRED_MSG);
        return;
    }

    const char *target = jev_serve_session_target(&op);
    if (target != NULL) {
        size_t dir_len = strlen(target + 2u);
        char *dir = jev_xstrndup(target + 2u, dir_len);
        serve_handle_session_request(s, id, &op, dir, dir_len, remaining);
        free(dir);
    } else {
        serve_handle_unaddressed(s, id, &op, remaining);
    }
}

/* ---- Session teardown, straggler deadline & finalization ---------------- */

typedef struct serve_end_fx {
    char *dir;
    size_t dir_len;
    jev_feeder_effects_t effects;
} serve_end_fx_t;

typedef struct serve_end_handle {
    char *dir;
    size_t dir_len;
    jev_session_child_t *child;
} serve_end_handle_t;

static void serve_straggler_timer_body(void *raw) {
    serve_session_t *s = (serve_session_t *)raw;
    uint64_t deadline = jev_sys_now_ms() + UINT64_C(3000);
    for (;;) {
        serve_mutex_lock(&s->state_lock);
        bool done = s->state.has_concluded_code;
        serve_mutex_unlock(&s->state_lock);
        if (done) {
            break;
        }
        if (jev_sys_now_ms() >= deadline) {
            jev_proc_cancel_scope();
            serve_mutex_lock(&s->state_lock);
            for (size_t i = 0u; i < s->state.watches_len; i += 1u) {
                atomic_store_explicit(&s->state.watches[i]->flag, true, memory_order_seq_cst);
            }
            serve_mutex_unlock(&s->state_lock);
            break;
        }
        jev_sys_sleep_ms(UINT64_C(50));
    }
    serve_session_unref(s);
}

static bool serve_session_try_conclude_locked(serve_session_t *s, jev_strvec_t *out_dirs) {
    if (s->state.hub.concluded || !jev_hub_conclude(&s->state.hub)) {
        return false;
    }
    jev_hub_started(&s->state.hub, out_dirs);
    return true;
}

static void serve_session_finalize(serve_session_t *s, const jev_strvec_t *started_dirs) {
    jev_watchdog_close(s->watchdog);
    if (started_dirs) {
        for (size_t i = 0u; i < started_dirs->len; i += 1u) {
            jev_err_t ignored;
            jev_err_init(&ignored);
            (void)jev_store_remove_job(started_dirs->items[i], started_dirs->lens[i], &ignored);
            jev_err_free(&ignored);
        }
    }
    serve_mutex_lock(&s->state_lock);
    int32_t code = s->state.hub.ending.set ? s->state.hub.ending.code : 0;
    s->state.concluded_code = code;
    s->state.has_concluded_code = true;
    serve_cond_broadcast(&s->done_cv);
    serve_mutex_unlock(&s->state_lock);
}

static void serve_session_begin_end(serve_session_t *s, int32_t code, const char *message) {
    const char *msg = message ? message : "";
    serve_end_fx_t *fx_list = NULL;
    serve_end_handle_t *handles = NULL;
    size_t child_count = 0u;
    jev_strvec_t finish_dirs;
    jev_strvec_init(&finish_dirs);
    bool should_finalize = false;

    serve_mutex_lock(&s->state_lock);
    if (!jev_hub_end(&s->state.hub, code, msg)) {
        serve_mutex_unlock(&s->state_lock);
        jev_strvec_free(&finish_dirs);
        return;
    }
    free(s->state.ending_message);
    s->state.ending_message_len = strlen(msg);
    s->state.ending_message = jev_xstrndup(msg, s->state.ending_message_len);

    child_count = s->state.children_len;
    if (child_count > 0u) {
        fx_list = (serve_end_fx_t *)jev_xcalloc(child_count, sizeof(*fx_list));
        handles = (serve_end_handle_t *)jev_xcalloc(child_count, sizeof(*handles));
        for (size_t i = 0u; i < child_count; i += 1u) {
            serve_child_io_t *ch = &s->state.children[i];
            fx_list[i].dir = jev_xstrndup(ch->dir, ch->dir_len);
            fx_list[i].dir_len = ch->dir_len;
            jev_feeder_effects_init(&fx_list[i].effects);
            jev_feeder_end(&ch->feeder, &fx_list[i].effects);

            handles[i].dir = jev_xstrndup(ch->dir, ch->dir_len);
            handles[i].dir_len = ch->dir_len;
            handles[i].child = jev_session_child_ref(ch->child);
        }
    }
    should_finalize = serve_session_try_conclude_locked(s, &finish_dirs);
    serve_mutex_unlock(&s->state_lock);

    for (size_t i = 0u; i < child_count; i += 1u) {
        serve_session_apply_effects(s, fx_list[i].dir, fx_list[i].dir_len, &fx_list[i].effects);
        jev_feeder_effects_free(&fx_list[i].effects);
        free(fx_list[i].dir);
    }
    free(fx_list);

    for (size_t i = 0u; i < child_count; i += 1u) {
        jev_err_t ignored;
        jev_err_init(&ignored);
        (void)jev_store_put(handles[i].dir, handles[i].dir_len, "stop", 4u, "stop", 4u, &ignored);
        jev_err_free(&ignored);
        jev_session_child_stop(handles[i].child);
        jev_session_child_unref(handles[i].child);
        free(handles[i].dir);
    }
    free(handles);

    if (should_finalize) {
        serve_session_finalize(s, &finish_dirs);
        jev_strvec_free(&finish_dirs);
        return;
    }
    jev_strvec_free(&finish_dirs);

    /* Force stragglers after 3 seconds. */
    serve_session_t *timer_sess = serve_session_ref(s);
    if (!serve_spawn_detached(serve_straggler_timer_body, timer_sess)) {
        serve_session_unref(timer_sess);
    }
}

static int32_t serve_session_wait_finished(serve_session_t *s,
                                           char **out_msg, size_t *out_len) {
    serve_mutex_lock(&s->state_lock);
    while (!s->state.has_concluded_code) {
        serve_cond_wait(&s->done_cv, &s->state_lock);
    }
    int32_t code = s->state.concluded_code;
    if (out_msg) {
        *out_msg = jev_xstrndup(s->state.ending_message ? s->state.ending_message : "",
                                s->state.ending_message_len);
    }
    if (out_len) {
        *out_len = s->state.ending_message_len;
    }
    serve_mutex_unlock(&s->state_lock);
    return code;
}

/* ---- Stdin JSONL reader thread ------------------------------------------ */

static void serve_read_stdin_body(void *raw) {
    serve_session_t *s = (serve_session_t *)raw;
    jev_framer_t f;
    jev_framer_init(&f);
    size_t reads = 0u;
    uint8_t *buf = (uint8_t *)jev_xmalloc(JEV_SERVE_READ_CHUNK);

    for (;;) {
        serve_mutex_lock(&s->state_lock);
        bool done = s->state.has_concluded_code;
        serve_mutex_unlock(&s->state_lock);
        if (done) {
            break;
        }

        size_t got = 0u;
        bool is_eof = false;
        bool is_err = false;
        bool is_eintr = false;

#if defined(_WIN32)
        HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
        if (h == NULL || h == INVALID_HANDLE_VALUE) {
            is_err = true;
        } else {
            DWORD nr = 0u;
            if (!ReadFile(h, buf, (DWORD)JEV_SERVE_READ_CHUNK, &nr, NULL)) {
                DWORD gle = GetLastError();
                if (gle == ERROR_BROKEN_PIPE || gle == ERROR_HANDLE_EOF) {
                    is_eof = true;
                } else {
                    is_err = true;
                }
            } else if (nr == 0u) {
                is_eof = true;
            } else {
                got = (size_t)nr;
            }
        }
#else
        ssize_t n = read(STDIN_FILENO, buf, JEV_SERVE_READ_CHUNK);
        if (n < 0) {
            if (errno == EINTR) {
                is_eintr = true;
            } else {
                is_err = true;
            }
        } else if (n == 0) {
            is_eof = true;
        } else {
            got = (size_t)n;
        }
#endif

        if (is_eintr) {
            continue;
        }
        if (is_err) {
            serve_session_begin_end(s, 1, "serve could not read its input");
            break;
        }
        if (is_eof) {
            jev_lines_t last;
            jev_lines_init(&last);
            jev_framer_last(&f, &last);
            for (size_t i = 0u; i < last.len; i += 1u) {
                serve_session_handle_line(s, last.items[i].data, last.items[i].len);
            }
            jev_lines_free(&last);
            serve_session_begin_end(s, 0, "");
            break;
        }

        reads += 1u;
        if (reads > JEV_SERVE_READS_MAX) {
            serve_session_begin_end(s, 1, "serve read limit reached; start a new session");
            break;
        }

        jev_lines_t lines;
        jev_lines_init(&lines);
        jev_framer_frame(&f, buf, got, &lines);
        for (size_t i = 0u; i < lines.len; i += 1u) {
            serve_session_handle_line(s, lines.items[i].data, lines.items[i].len);
        }
        jev_lines_free(&lines);

        if (jev_framer_overflowed(&f)) {
            static const char *const OVERFLOW_MSG = "request line exceeds 16 MiB";
            jev_err_t oe;
            jev_err_init(&oe);
            jev_err_set(&oe, 2, OVERFLOW_MSG);
            jev_json_t *null_id = jev_json_null();
            jev_buf_t resp;
            jev_buf_init(&resp);
            jev_serve_respond_into(null_id, false, NULL, 0u, &oe, &resp);
            serve_session_println(s, jev_buf_cstr(&resp), resp.len);
            jev_buf_free(&resp);
            jev_json_free(null_id);
            jev_err_free(&oe);
            serve_session_begin_end(s, 2, OVERFLOW_MSG);
            break;
        }
    }

    free(buf);
    jev_framer_free(&f);
    serve_session_unref(s);
}

/* ---- Public entry points ------------------------------------------------ */

int32_t jev_serve_run(uint64_t timeout_ms,
                      const char *const *args,
                      const size_t *arg_lens,
                      size_t argc) {
    jev_strvec_t arg_vec;
    jev_strvec_init(&arg_vec);
    if (args) {
        for (size_t i = 0u; i < argc; i += 1u) {
            const char *a = args[i] ? args[i] : "";
            size_t alen = arg_lens ? arg_lens[i] : strlen(a);
            jev_strvec_push_n(&arg_vec, a, alen);
        }
    }

    uint32_t decision_concurrency = JEV_SERVE_CONCURRENCY_DEFAULT;
    uint32_t calls = 0u;
    uint32_t tokens = 0u;
    jev_err_t err;
    jev_err_init(&err);

    if (!jev_serve_options((const char *const *)arg_vec.items, arg_vec.len,
                           &decision_concurrency, &calls, &tokens, &err)) {
        int32_t code = serve_fatal(&err);
        jev_err_free(&err);
        jev_strvec_free(&arg_vec);
        return code;
    }
    jev_strvec_free(&arg_vec);

    jev_client_t client;
    jev_client_init(&client);
    if (!jev_connect((uint64_t)calls, (uint64_t)tokens, &client, &err)) {
        int32_t code = serve_fatal(&err);
        jev_client_free(&client);
        jev_err_free(&err);
        return code;
    }

    uint64_t work = UINT64_C(0);
    uint64_t wait = UINT64_C(0);
    uint64_t watch = UINT64_C(0);
    if (!jev_time_work(&work, &err)
        || !jev_time_wait(&wait, &err)
        || !jev_time_watch(&watch, &err)) {
        int32_t code = serve_fatal(&err);
        jev_client_free(&client);
        jev_err_free(&err);
        return code;
    }

    if (!jev_proc_stdin_available()) {
        jev_err_set(&err, 1, "serve requires readable stdin");
        int32_t code = serve_fatal(&err);
        jev_client_free(&client);
        jev_err_free(&err);
        return code;
    }

    char *self_path = NULL;
    size_t self_path_len = 0u;
    if (!jev_store_self_path(&self_path, &self_path_len, &err)) {
        int32_t code = serve_fatal(&err);
        jev_client_free(&client);
        jev_err_free(&err);
        return code;
    }
    jev_err_free(&err);

    jev_proc_install_signal_scope();

    size_t platform_len = 0u;
    char *platform = serve_platform(&platform_len);
    jev_serve_defaults_t defaults = {
        .work = work,
        .wait = wait,
        .watch = watch,
    };

    serve_session_t *session = serve_session_new(timeout_ms,
                                                 self_path, self_path_len,
                                                 defaults,
                                                 platform, platform_len,
                                                 &client,
                                                 decision_concurrency);
    jev_client_free(&client);

    jev_buf_t banner;
    jev_buf_init(&banner);
    jev_serve_banner_with_concurrency_into(
        &banner,
        jev_str_c(JEV_CLI_VERSION),
        jev_str_make(session->settings.platform, session->settings.platform_len),
        timeout_ms,
        calls,
        tokens,
        decision_concurrency);
    serve_session_println(session, jev_buf_cstr(&banner), banner.len);
    jev_buf_free(&banner);

    serve_session_t *reader_session = serve_session_ref(session);
    if (!serve_spawn_detached(serve_read_stdin_body, reader_session)) {
        serve_read_stdin_body(reader_session);
    }

    char *message = NULL;
    size_t message_len = 0u;
    int32_t code = serve_session_wait_finished(session, &message, &message_len);
    if (code != 0 && message_len > 0u) {
        serve_write_stderr_line(message, message_len);
    }
    free(message);
    serve_session_unref(session);
    return code;
}

int32_t jev_serve_main(const char *const *args,
                       const size_t *arg_lens,
                       size_t argc) {
    bool has_raw = (argc > 0u && args != NULL && args[0] != NULL);
    const char *raw = has_raw ? args[0] : NULL;
    size_t raw_len = has_raw ? (arg_lens ? arg_lens[0] : strlen(raw)) : 0u;

    uint64_t ms = UINT64_C(0);
    jev_err_t err;
    jev_err_init(&err);
    if (!jev_serve_deadline(has_raw, raw, raw_len, &ms, &err)) {
        int32_t code = serve_fatal(&err);
        jev_err_free(&err);
        return code;
    }
    jev_err_free(&err);

    if (argc <= 1u || !args) {
        return jev_serve_run(ms, NULL, NULL, 0u);
    }
    return jev_serve_run(ms, args + 1u, arg_lens ? (arg_lens + 1u) : NULL, argc - 1u);
}
