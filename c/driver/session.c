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

#include "jev_session.h"
#include "jev_codec.h"
#include "jev_jobs.h"
#include "jev_jobs_core.h"
#include "jev_proc.h"
#include "jev_report.h"
#include "jev_spool.h"
#include "jev_spool_core.h"
#include "jev_streams.h"
#include "jev_sys.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#endif

/* =========================================================================
 * In-Process Supervision of `serve` Session Children & Crash Reaper (ISO C23)
 * Port of crates/jev-fabric/src/session.rs
 * ========================================================================= */

static const char *const WORKER_LOGS[2] = { "worker-out.log", "worker-err.log" };

static void make_header_bytes(uint64_t count, bool ended, uint8_t out[16]) {
    uint64_t flags = ended ? UINT64_C(1) : UINT64_C(0);
    for (size_t i = 0u; i < 8u; i += 1u) {
        out[i] = (uint8_t)((count >> (i * 8u)) & UINT64_C(0xFF));
        out[8u + i] = (uint8_t)((flags >> (i * 8u)) & UINT64_C(0xFF));
    }
}

static void mark_spool(const char *dir, size_t dir_len,
                       const char *name, size_t name_len,
                       uint64_t count, bool ended) {
    jev_fd_t fd = JEV_INVALID_FD;
    jev_err_t err;
    jev_err_init(&err);
    if (jev_store_reopen_spool_write(dir, dir_len, name, name_len, &fd, &err)) {
        uint8_t hdr[16];
        make_header_bytes(count, ended, hdr);
        (void)jev_fd_write_at(fd, UINT64_C(0), hdr, sizeof(hdr), NULL);
        jev_fd_close(fd);
    }
    jev_err_free(&err);
}

/* ---- Refcounted session control & SessionChild -------------------------- */

typedef struct session_ctrl {
    atomic_size_t refs;
    atomic_bool cancel_flag;
    atomic_bool sweep_done;
    uint8_t _pad[6];
} session_ctrl_t;

static session_ctrl_t *session_ctrl_new(void) {
    session_ctrl_t *c = (session_ctrl_t *)jev_xcalloc(1u, sizeof(*c));
    atomic_init(&c->refs, 1u);
    atomic_init(&c->cancel_flag, false);
    atomic_init(&c->sweep_done, false);
    return c;
}

static session_ctrl_t *session_ctrl_ref(session_ctrl_t *c) {
    if (!c) return NULL;
    atomic_fetch_add_explicit(&c->refs, 1u, memory_order_relaxed);
    return c;
}

static void session_ctrl_unref(session_ctrl_t *c) {
    if (!c) return;
    if (atomic_fetch_sub_explicit(&c->refs, 1u, memory_order_acq_rel) == 1u) {
        free(c);
    }
}

struct jev_session_child {
    char *dir;
    size_t dir_len;
    session_ctrl_t *ctrl;
    jev_worker_shared_t *worker;
    atomic_size_t refs;
    atomic_intptr_t input;
};

jev_session_child_t *jev_session_child_ref(jev_session_child_t *child) {
    if (!child) return NULL;
    atomic_fetch_add_explicit(&child->refs, 1u, memory_order_relaxed);
    return child;
}

void jev_session_child_unref(jev_session_child_t *child) {
    if (!child) return;
    if (atomic_fetch_sub_explicit(&child->refs, 1u, memory_order_acq_rel) == 1u) {
        jev_fd_t fd = (jev_fd_t)atomic_exchange_explicit(
            &child->input, (intptr_t)JEV_INVALID_FD, memory_order_seq_cst);
        jev_fd_close(fd);
        free(child->dir);
        session_ctrl_unref(child->ctrl);
        jev_worker_shared_unref(child->worker);
        free(child);
    }
}

void jev_session_child_stop(jev_session_child_t *child) {
    if (!child) return;
    atomic_store_explicit(&child->ctrl->cancel_flag, true, memory_order_seq_cst);
    jev_worker_shared_request_stop(child->worker);
}

jev_fd_t jev_session_child_take_input(jev_session_child_t *child) {
    if (!child) return JEV_INVALID_FD;
    return (jev_fd_t)atomic_exchange_explicit(
        &child->input, (intptr_t)JEV_INVALID_FD, memory_order_seq_cst);
}

jev_str_t jev_session_child_dir(const jev_session_child_t *child) {
    if (!child) return jev_str_make("", 0u);
    return jev_str_make(child->dir, child->dir_len);
}

/* ---- Sweeper, Supervisor & Observer threads ----------------------------- */

typedef struct sweep_ctx {
    char *dir;
    size_t dir_len;
    session_ctrl_t *ctrl;
    jev_worker_shared_t *worker;
} sweep_ctx_t;

static void run_sweep_body(sweep_ctx_t *sc) {
    while (!atomic_load_explicit(&sc->ctrl->sweep_done, memory_order_seq_cst)) {
        jev_sys_sleep_ms(JEV_JOBS_REST_MAX_MS);
        if (atomic_load_explicit(&sc->ctrl->sweep_done, memory_order_seq_cst)
            || atomic_load_explicit(&sc->ctrl->cancel_flag, memory_order_seq_cst)) {
            break;
        }
        if (jev_store_present_in_job(sc->dir, sc->dir_len, "stop", 4u)) {
            char *marker = NULL;
            size_t marker_len = 0u;
            jev_err_t err;
            jev_err_init(&err);
            if (jev_store_read_job_file(sc->dir, sc->dir_len, "stop", 4u,
                                        JEV_JOBS_DRIVER_MARKER_LIMIT,
                                        &marker, &marker_len, &err)) {
                bool stopped = marker_len > 0u;
                free(marker);
                jev_err_free(&err);
                if (stopped) {
                    atomic_store_explicit(&sc->ctrl->cancel_flag, true, memory_order_seq_cst);
                    jev_worker_shared_request_stop(sc->worker);
                    break;
                }
            } else {
                jev_err_free(&err);
            }
        }
    }
    free(sc->dir);
    session_ctrl_unref(sc->ctrl);
    jev_worker_shared_unref(sc->worker);
    free(sc);
}

typedef struct sup_ctx {
    jev_strvec_t argv;
    char *cwd;
    size_t cwd_len;
    char *meta;
    size_t meta_len;
    session_ctrl_t *ctrl;
    jev_worker_shared_t *worker;
    jev_session_pid_cb spawned_cb;
    void *spawned_ctx;
    jev_session_pid_cb reaped_cb;
    void *reaped_ctx;
    uint64_t lifetime_ms;
    uint64_t ring_bytes;
    jev_fd_t stdin_r;
    jev_fd_t out_w;
    jev_fd_t err_w;
    atomic_uint_fast32_t spawned_pid;
    uint8_t _pad[4];
} sup_ctx_t;

static void session_note_output_cb(void *ctx) {
    jev_worker_shared_note_output((jev_worker_shared_t *)ctx);
}

static void session_on_spawn_cb(uint32_t pid, void *ctx) {
    sup_ctx_t *sc = (sup_ctx_t *)ctx;
    atomic_store_explicit(&sc->spawned_pid, (uint_fast32_t)pid, memory_order_seq_cst);
    if (sc->spawned_cb) {
        sc->spawned_cb(pid, sc->spawned_ctx);
    }
}

static void run_sup_body(sup_ctx_t *sc) {
    jev_supervise_t sup;
    jev_supervise_init(&sup, (const char *const *)sc->argv.items, sc->argv.len, sc->lifetime_ms);
    sup.arg_lens = sc->argv.lens;
    sup.timeout_max = JEV_PROC_JOB_TIMEOUT_MAX_MS;
    sup.stdin_file = sc->stdin_r;
    sup.log_out = sc->out_w;
    sup.log_err = sc->err_w;
    sup.rolling = true;
    sup.ring_bytes = sc->ring_bytes;
    sup.cwd = sc->cwd;
    sup.cwd_len = sc->cwd_len;
    sup.cancel_flag = &sc->ctrl->cancel_flag;
    sup.has_cancelled_as = true;
    sup.cancelled_as = 15; /* SIGTERM */
    sup.session = true;
    sup.on_output = session_note_output_cb;
    sup.on_output_ctx = sc->worker;
    sup.on_spawn = session_on_spawn_cb;
    sup.on_spawn_ctx = sc;

    jev_proc_raw_t raw;
    memset(&raw, 0, sizeof(raw));
    jev_err_t sup_err;
    jev_err_init(&sup_err);
    bool ok = jev_proc_supervise_bytes(&sup, &raw, &sup_err);
    jev_err_free(&sup_err);

    uint32_t pid = (uint32_t)atomic_load_explicit(&sc->spawned_pid, memory_order_seq_cst);
    if (pid > 0u && sc->reaped_cb) {
        sc->reaped_cb(pid, sc->reaped_ctx);
    }

    jev_err_t rec_err;
    jev_err_init(&rec_err);
    if (!jev_worker_shared_record_result(sc->worker, sc->meta, sc->meta_len, ok, &raw, &rec_err)) {
        jev_worker_shared_set_failure(sc->worker, &rec_err);
    }
    jev_err_free(&rec_err);
    jev_proc_raw_free(&raw);

    jev_strvec_free(&sc->argv);
    free(sc->cwd);
    free(sc->meta);
    session_ctrl_unref(sc->ctrl);
    jev_worker_shared_unref(sc->worker);
    free(sc);
}

typedef struct obs_ctx {
    char *dir;
    size_t dir_len;
    session_ctrl_t *ctrl;
    jev_worker_shared_t *worker;
    jev_session_ended_cb ended_cb;
    void *ended_ctx;
    jev_jobs_ring_t ring;
    uint64_t lifetime_ms;
    uint64_t ring_bytes;
    jev_lease_t lease;
    jev_fd_t out_r;
    jev_fd_t err_r;
#if defined(_WIN32)
    HANDLE sup_th;
#else
    pthread_t sup_th;
#endif
    bool has_sup;
    uint8_t _pad[7];
} obs_ctx_t;

static void session_obs_cancel_cb(void *ctx) {
    session_ctrl_t *ctrl = (session_ctrl_t *)ctx;
    atomic_store_explicit(&ctrl->cancel_flag, true, memory_order_seq_cst);
}

static void run_obs_body(obs_ctx_t *oc) {
    jev_jobs_cursor_t out_cur;
    jev_jobs_cursor_t err_cur;
    jev_jobs_cursor_init(&out_cur, oc->out_r, UINT64_C(0), true, oc->ring_bytes);
    jev_jobs_cursor_init(&err_cur, oc->err_r, UINT64_C(0), true, oc->ring_bytes);

    jev_err_t obs_err;
    jev_err_init(&obs_err);
    bool obs_ok = jev_jobs_observe_loop(oc->worker, oc->lifetime_ms,
                                        &out_cur, &err_cur, &oc->ring,
                                        true, NULL, 0u,
                                        session_obs_cancel_cb, oc->ctrl, &obs_err);
    jev_err_free(&obs_err);

    bool published = false;
    if (obs_ok) {
        published = true;
    } else {
        atomic_store_explicit(&oc->ctrl->cancel_flag, true, memory_order_seq_cst);
        published = false;
    }

    if (oc->has_sup) {
#if defined(_WIN32)
        (void)WaitForSingleObject(oc->sup_th, INFINITE);
        CloseHandle(oc->sup_th);
#else
        (void)pthread_join(oc->sup_th, NULL);
#endif
    }

    atomic_store_explicit(&oc->ctrl->sweep_done, true, memory_order_seq_cst);
    jev_lease_release(&oc->lease);

    for (size_t i = 0u; i < 2u; i += 1u) {
        mark_spool(oc->dir, oc->dir_len, WORKER_LOGS[i], strlen(WORKER_LOGS[i]),
                   UINT64_C(0), true);
    }

    if (oc->ended_cb) {
        oc->ended_cb(published, oc->ended_ctx);
    }

    jev_jobs_ring_free(&oc->ring);
    free(oc->dir);
    session_ctrl_unref(oc->ctrl);
    jev_worker_shared_unref(oc->worker);
    free(oc);
}

#if defined(_WIN32)
static DWORD WINAPI sweep_thread_win(LPVOID arg) {
    run_sweep_body((sweep_ctx_t *)arg);
    return 0;
}
static DWORD WINAPI sup_thread_win(LPVOID arg) {
    run_sup_body((sup_ctx_t *)arg);
    return 0;
}
static DWORD WINAPI obs_thread_win(LPVOID arg) {
    run_obs_body((obs_ctx_t *)arg);
    return 0;
}
#else
static void *sweep_thread_posix(void *arg) {
    run_sweep_body((sweep_ctx_t *)arg);
    return NULL;
}
static void *sup_thread_posix(void *arg) {
    run_sup_body((sup_ctx_t *)arg);
    return NULL;
}
static void *obs_thread_posix(void *arg) {
    run_obs_body((obs_ctx_t *)arg);
    return NULL;
}
#endif

static bool finish_not_started(const char *dir, size_t dir_len,
                               jev_session_child_t **out_child) {
    for (size_t i = 0u; i < 2u; i += 1u) {
        mark_spool(dir, dir_len, WORKER_LOGS[i], strlen(WORKER_LOGS[i]),
                   UINT64_C(0), true);
    }
    if (out_child) *out_child = NULL;
    return true;
}

bool jev_session_start(const char *dir, size_t dir_len,
                       const char *meta, size_t meta_len,
                       const char *const *argv, const size_t *arg_lens, size_t argc,
                       uint64_t lifetime_ms,
                       const char *cwd, size_t cwd_len,
                       bool pipe_stdin,
                       const jev_session_hooks_t *hooks,
                       jev_session_child_t **out_child,
                       jev_err_t *err) {
    if (out_child) *out_child = NULL;
    if (!out_child) {
        jev_err_set(err, 22, "native private job operation failed");
        return false;
    }

    uint8_t zero_hdr[16];
    make_header_bytes(UINT64_C(0), false, zero_hdr);
    for (size_t i = 0u; i < 2u; i += 1u) {
        jev_fd_t wf = JEV_INVALID_FD;
        if (!jev_store_open_spool(dir, dir_len, WORKER_LOGS[i], strlen(WORKER_LOGS[i]),
                                  true, &wf, err)) {
            return false;
        }
        (void)jev_fd_write_all(wf, zero_hdr, sizeof(zero_hdr), NULL);
        jev_fd_close(wf);
    }

    jev_fd_t stdin_r = JEV_INVALID_FD;
    jev_fd_t stdin_w = JEV_INVALID_FD;
    if (!jev_proc_create_pipe(&stdin_r, &stdin_w, err)) {
        return false;
    }

    if (!jev_proc_launchable()
        || !jev_jobs_reaches_worker(argv, arg_lens, argc)
        || lifetime_ms < UINT64_C(1)
        || lifetime_ms > JEV_PROC_JOB_TIMEOUT_MAX_MS) {
        jev_fd_close(stdin_r);
        jev_fd_close(stdin_w);
        return finish_not_started(dir, dir_len, out_child);
    }

    jev_lease_t lease = { .fd = JEV_INVALID_FD };
    jev_err_t tmp_err;
    jev_err_init(&tmp_err);
    bool held = jev_store_hold(dir, dir_len, &lease, &tmp_err);
    jev_err_free(&tmp_err);
    if (!held) {
        jev_fd_close(stdin_r);
        jev_fd_close(stdin_w);
        return finish_not_started(dir, dir_len, out_child);
    }

    jev_fd_t out_w = JEV_INVALID_FD;
    jev_fd_t err_w = JEV_INVALID_FD;
    jev_fd_t out_r = JEV_INVALID_FD;
    jev_fd_t err_r = JEV_INVALID_FD;
    jev_err_init(&tmp_err);
    bool spools_ok =
        jev_store_open_spool(dir, dir_len, "stdout.ring", 11u, true, &out_w, &tmp_err)
        && jev_store_open_spool(dir, dir_len, "stderr.ring", 11u, true, &err_w, &tmp_err)
        && jev_store_open_spool(dir, dir_len, "stdout.ring", 11u, false, &out_r, &tmp_err)
        && jev_store_open_spool(dir, dir_len, "stderr.ring", 11u, false, &err_r, &tmp_err);
    jev_err_free(&tmp_err);
    if (!spools_ok) {
        jev_fd_close(out_w);
        jev_fd_close(err_w);
        jev_fd_close(out_r);
        jev_fd_close(err_r);
        jev_lease_release(&lease);
        jev_fd_close(stdin_r);
        jev_fd_close(stdin_w);
        return finish_not_started(dir, dir_len, out_child);
    }

    jev_jobs_ring_t ring;
    jev_jobs_started_ring(dir, dir_len, meta, meta_len, &ring);
    size_t ring_lines_len = 0u;
    char *ring_lines = jev_jobs_ring_lines(&ring, &ring_lines_len);
    jev_err_init(&tmp_err);
    bool init_ok = jev_store_put(dir, dir_len, "events.jsonl", 12u,
                                 ring_lines, ring_lines_len, &tmp_err)
        && jev_store_put(dir, dir_len, "ready", 5u, "ready", 5u, &tmp_err);
    jev_err_free(&tmp_err);
    free(ring_lines);
    if (!init_ok) {
        jev_jobs_ring_free(&ring);
        jev_fd_close(out_w);
        jev_fd_close(err_w);
        jev_fd_close(out_r);
        jev_fd_close(err_r);
        jev_lease_release(&lease);
        jev_fd_close(stdin_r);
        jev_fd_close(stdin_w);
        return finish_not_started(dir, dir_len, out_child);
    }

    jev_fd_t input_fd = JEV_INVALID_FD;
    if (pipe_stdin) {
        input_fd = stdin_w;
    } else {
        jev_fd_close(stdin_w);
    }

    uint64_t ring_bytes = jev_jobs_meta_spool_limit(meta, meta_len);
    session_ctrl_t *ctrl = session_ctrl_new();
    jev_worker_shared_t *worker = jev_worker_shared_new(dir, dir_len);

    /* External stop-marker sweeper thread (detached). */
    sweep_ctx_t *sw = (sweep_ctx_t *)jev_xmalloc(sizeof(*sw));
    sw->dir = jev_xstrndup(dir, dir_len);
    sw->dir_len = dir_len;
    sw->ctrl = session_ctrl_ref(ctrl);
    sw->worker = jev_worker_shared_ref(worker);
#if defined(_WIN32)
    HANDLE sw_th = CreateThread(NULL, 0, sweep_thread_win, sw, 0, NULL);
    if (sw_th != NULL) {
        CloseHandle(sw_th);
    } else {
        free(sw->dir);
        session_ctrl_unref(sw->ctrl);
        jev_worker_shared_unref(sw->worker);
        free(sw);
    }
#else
    pthread_t sw_th;
    if (pthread_create(&sw_th, NULL, sweep_thread_posix, sw) == 0) {
        (void)pthread_detach(sw_th);
    } else {
        free(sw->dir);
        session_ctrl_unref(sw->ctrl);
        jev_worker_shared_unref(sw->worker);
        free(sw);
    }
#endif

    /* Supervisor thread (joined by observer thread). */
    sup_ctx_t *sup = (sup_ctx_t *)jev_xcalloc(1u, sizeof(*sup));
    jev_strvec_init(&sup->argv);
    for (size_t i = 0u; i < argc; i += 1u) {
        size_t alen = arg_lens ? arg_lens[i] : strlen(argv[i]);
        jev_strvec_push_n(&sup->argv, argv[i], alen);
    }
    sup->cwd = jev_xstrndup(cwd ? cwd : "", cwd ? cwd_len : 0u);
    sup->cwd_len = cwd ? cwd_len : 0u;
    sup->meta = jev_xstrndup(meta ? meta : "", meta ? meta_len : 0u);
    sup->meta_len = meta ? meta_len : 0u;
    sup->ctrl = session_ctrl_ref(ctrl);
    sup->worker = jev_worker_shared_ref(worker);
    sup->spawned_cb = hooks ? hooks->spawned : NULL;
    sup->spawned_ctx = hooks ? hooks->spawned_ctx : NULL;
    sup->reaped_cb = hooks ? hooks->reaped : NULL;
    sup->reaped_ctx = hooks ? hooks->reaped_ctx : NULL;
    sup->lifetime_ms = lifetime_ms;
    sup->ring_bytes = ring_bytes;
    sup->stdin_r = stdin_r;
    sup->out_w = out_w;
    sup->err_w = err_w;
    atomic_init(&sup->spawned_pid, 0u);

    obs_ctx_t *obs = (obs_ctx_t *)jev_xcalloc(1u, sizeof(*obs));
    obs->dir = jev_xstrndup(dir, dir_len);
    obs->dir_len = dir_len;
    obs->ctrl = session_ctrl_ref(ctrl);
    obs->worker = jev_worker_shared_ref(worker);
    obs->ended_cb = hooks ? hooks->ended : NULL;
    obs->ended_ctx = hooks ? hooks->ended_ctx : NULL;
    obs->ring = ring;
    obs->lifetime_ms = lifetime_ms;
    obs->ring_bytes = ring_bytes;
    obs->lease = lease;
    obs->out_r = out_r;
    obs->err_r = err_r;
    obs->has_sup = false;

#if defined(_WIN32)
    obs->sup_th = CreateThread(NULL, 0, sup_thread_win, sup, 0, NULL);
    obs->has_sup = (obs->sup_th != NULL);
#else
    obs->has_sup = (pthread_create(&obs->sup_th, NULL, sup_thread_posix, sup) == 0);
#endif
    if (!obs->has_sup) {
        jev_fd_close(sup->stdin_r);
        jev_fd_close(sup->out_w);
        jev_fd_close(sup->err_w);
        jev_strvec_free(&sup->argv);
        free(sup->cwd);
        free(sup->meta);
        session_ctrl_unref(sup->ctrl);
        jev_worker_shared_unref(sup->worker);
        free(sup);

        atomic_store_explicit(&ctrl->sweep_done, true, memory_order_seq_cst);
        jev_jobs_ring_free(&obs->ring);
        free(obs->dir);
        jev_lease_release(&obs->lease);
        jev_fd_close(obs->out_r);
        jev_fd_close(obs->err_r);
        session_ctrl_unref(obs->ctrl);
        jev_worker_shared_unref(obs->worker);
        free(obs);
        jev_fd_close(input_fd);
        session_ctrl_unref(ctrl);
        jev_worker_shared_unref(worker);
        return finish_not_started(dir, dir_len, out_child);
    }

    /* Observer thread (detached). */
#if defined(_WIN32)
    HANDLE obs_th = CreateThread(NULL, 0, obs_thread_win, obs, 0, NULL);
    if (obs_th != NULL) {
        CloseHandle(obs_th);
    } else {
        atomic_store_explicit(&ctrl->cancel_flag, true, memory_order_seq_cst);
        run_obs_body(obs);
    }
#else
    pthread_t obs_th;
    if (pthread_create(&obs_th, NULL, obs_thread_posix, obs) == 0) {
        (void)pthread_detach(obs_th);
    } else {
        atomic_store_explicit(&ctrl->cancel_flag, true, memory_order_seq_cst);
        run_obs_body(obs);
    }
#endif

    jev_session_child_t *child = (jev_session_child_t *)jev_xcalloc(1u, sizeof(*child));
    child->dir = jev_xstrndup(dir, dir_len);
    child->dir_len = dir_len;
    child->ctrl = ctrl;
    child->worker = worker;
    atomic_init(&child->refs, 1u);
    atomic_init(&child->input, (intptr_t)input_fd);

    *out_child = child;
    return true;
}

/* ---- Crash reaper (`<self> --RTS __session-reaper <dir>...`) ------------ */

static void saved_ring(const char *text, size_t len, jev_jobs_ring_t *out) {
    jev_jobs_ring_init(out);

    jev_strvec_t non_empty;
    jev_strvec_init(&non_empty);

    size_t start = 0u;
    for (size_t i = 0u; i <= len; i += 1u) {
        if (i == len || text[i] == '\n') {
            size_t llen = i - start;
            if (llen > 0u) {
                jev_strvec_push_n(&non_empty, text + start, llen);
            }
            start = i + 1u;
        }
    }

    uint32_t next = 1u;
    if (non_empty.len > 0u) {
        uint32_t last_seq = 0u;
        size_t last_idx = non_empty.len - 1u;
        if (jev_jobs_sequence(non_empty.items[last_idx], non_empty.lens[last_idx], &last_seq)) {
            next = last_seq + 1u;
        }
    }
    out->next = next;

    /* Reverse order (newest first), capped at JEV_JOBS_RING_SIZE. */
    size_t take = non_empty.len < JEV_JOBS_RING_SIZE ? non_empty.len : JEV_JOBS_RING_SIZE;
    for (size_t k = 0u; k < take; k += 1u) {
        size_t src_idx = non_empty.len - 1u - k;
        jev_strvec_push_n(&out->newest, non_empty.items[src_idx], non_empty.lens[src_idx]);
    }
    jev_strvec_free(&non_empty);
}

static bool parse_u64_strict(const char *s, size_t len, uint64_t *out) {
    if (!s || len == 0u || !out) return false;
    uint64_t v = UINT64_C(0);
    for (size_t i = 0u; i < len; i += 1u) {
        unsigned char ch = (unsigned char)s[i];
        if (ch < '0' || ch > '9') return false;
        uint64_t d = (uint64_t)(ch - '0');
        if (v > (UINT64_MAX - d) / UINT64_C(10)) return false;
        v = v * UINT64_C(10) + d;
    }
    *out = v;
    return true;
}

static uint64_t seen_offset(const jev_jobs_ring_t *ring,
                            const char *stream, size_t stream_len,
                            uint64_t count) {
    for (size_t i = 0u; i < ring->newest.len; i += 1u) {
        jev_json_t *ev = jev_jobs_document(ring->newest.items[i], ring->newest.lens[i]);
        const jev_json_t *kind = jev_json_field(ev, "type");
        const jev_json_t *data = jev_json_field(ev, "data");
        if (!kind || kind->kind != JEV_JSON_STR || !data) {
            jev_json_free(ev);
            continue;
        }
        if (kind->u.s.len != 14u || memcmp(kind->u.s.ptr, "process.output", 14u) != 0) {
            jev_json_free(ev);
            continue;
        }
        const jev_json_t *s = jev_json_field(data, "stream");
        if (!s || s->kind != JEV_JSON_STR
            || s->u.s.len != stream_len
            || memcmp(s->u.s.ptr, stream, stream_len) != 0) {
            jev_json_free(ev);
            continue;
        }
        const jev_json_t *off = jev_json_field(data, "offset");
        const jev_json_t *cnt = jev_json_field(data, "bytes");
        if (off && off->kind == JEV_JSON_NUM && cnt && cnt->kind == JEV_JSON_NUM) {
            uint64_t o = UINT64_C(0);
            uint64_t c = UINT64_C(0);
            if (parse_u64_strict(off->u.s.ptr, off->u.s.len, &o)
                && parse_u64_strict(cnt->u.s.ptr, cnt->u.s.len, &c)) {
                jev_json_free(ev);
                return (o <= UINT64_MAX - c) ? (o + c) : UINT64_MAX;
            }
        }
        jev_json_free(ev);
    }
    size_t expected = ring->next > 0u ? (size_t)(ring->next - 1u) : 0u;
    if (expected == ring->newest.len) {
        return UINT64_C(0);
    }
    return count;
}

static bool tail_ring(jev_fd_t fd, uint64_t ring,
                      uint8_t **out_bytes, size_t *out_len,
                      bool *out_cut, uint64_t *out_count, jev_err_t *err) {
    *out_bytes = NULL;
    *out_len = 0u;
    *out_cut = false;
    *out_count = UINT64_C(0);

    jev_spool_head_t h;
    if (!jev_spool_head_of(fd, &h, err)) {
        return false;
    }
    uint64_t count = h.count;
    uint64_t oldest = jev_spool_oldest_in(count, ring);
    uint64_t tail_start = jev_spool_minus(count, (uint64_t)JEV_PROC_TAIL);
    uint64_t start = oldest > tail_start ? oldest : tail_start;
    uint64_t len = jev_spool_minus(count, start);

    if (!jev_spool_ring_bytes_in(fd, start, len, ring, out_bytes, out_len, err)) {
        return false;
    }
    *out_cut = count > (uint64_t)JEV_PROC_TAIL;
    *out_count = count;
    return true;
}

static bool reap_one(const char *dir, size_t dir_len, jev_err_t *err) {
    jev_lease_t lease = { .fd = JEV_INVALID_FD };
    jev_err_t hold_err;
    jev_err_init(&hold_err);
    bool held = jev_store_hold(dir, dir_len, &lease, &hold_err);
    jev_err_free(&hold_err);
    if (!held) {
        return true;
    }

    char *existing_receipt = NULL;
    size_t existing_receipt_len = 0u;
    if (!jev_store_read_job_file(dir, dir_len, "receipt.json", 12u,
                                 JEV_JOBS_DRIVER_SPOOL_LIMIT,
                                 &existing_receipt, &existing_receipt_len, err)) {
        jev_lease_release(&lease);
        return false;
    }
    if (existing_receipt_len > 0u) {
        free(existing_receipt);
        jev_lease_release(&lease);
        return true;
    }
    free(existing_receipt);

    char *ready = NULL;
    size_t ready_len = 0u;
    if (!jev_store_read_job_file(dir, dir_len, "ready", 5u,
                                 JEV_JOBS_DRIVER_MARKER_LIMIT,
                                 &ready, &ready_len, err)) {
        jev_lease_release(&lease);
        return false;
    }
    if (ready_len == 0u) {
        free(ready);
        jev_lease_release(&lease);
        return true;
    }
    free(ready);

    char *meta = NULL;
    size_t meta_len = 0u;
    if (!jev_store_read_job_file(dir, dir_len, "meta.json", 9u,
                                 JEV_JOBS_META_LIMIT, &meta, &meta_len, err)) {
        jev_lease_release(&lease);
        return false;
    }

    char *events_text = NULL;
    size_t events_len = 0u;
    if (!jev_store_read_job_file(dir, dir_len, "events.jsonl", 12u,
                                 JEV_JOBS_DRIVER_SPOOL_LIMIT,
                                 &events_text, &events_len, err)) {
        free(meta);
        jev_lease_release(&lease);
        return false;
    }

    jev_jobs_ring_t ring;
    saved_ring(events_text, events_len, &ring);
    free(events_text);

    uint64_t ring_bytes = jev_jobs_meta_spool_limit(meta, meta_len);

    jev_fd_t out_f = JEV_INVALID_FD;
    jev_fd_t err_f = JEV_INVALID_FD;
    if (!jev_store_open_spool(dir, dir_len, "stdout.ring", 11u, false, &out_f, err)
        || !jev_store_open_spool(dir, dir_len, "stderr.ring", 11u, false, &err_f, err)) {
        jev_fd_close(out_f);
        jev_fd_close(err_f);
        jev_jobs_ring_free(&ring);
        free(meta);
        jev_lease_release(&lease);
        return false;
    }

    uint8_t *o_bytes = NULL;
    size_t o_len = 0u;
    bool o_cut = false;
    uint64_t o_count = UINT64_C(0);
    uint8_t *e_bytes = NULL;
    size_t e_len = 0u;
    bool e_cut = false;
    uint64_t e_count = UINT64_C(0);

    if (!tail_ring(out_f, ring_bytes, &o_bytes, &o_len, &o_cut, &o_count, err)
        || !tail_ring(err_f, ring_bytes, &e_bytes, &e_len, &e_cut, &e_count, err)) {
        free(o_bytes);
        free(e_bytes);
        jev_fd_close(out_f);
        jev_fd_close(err_f);
        jev_jobs_ring_free(&ring);
        free(meta);
        jev_lease_release(&lease);
        return false;
    }

    jev_jobs_cursor_t out_cur;
    jev_jobs_cursor_t err_cur;
    jev_jobs_cursor_init(&out_cur, out_f, seen_offset(&ring, "stdout", 6u, o_count),
                         true, ring_bytes);
    jev_jobs_cursor_init(&err_cur, err_f, seen_offset(&ring, "stderr", 6u, e_count),
                         true, ring_bytes);

    uint64_t ignored_count = UINT64_C(0);
    if (!jev_jobs_cursor_observe(&out_cur, &ring, "stdout", 6u, &ignored_count, err)
        || !jev_jobs_cursor_observe(&err_cur, &ring, "stderr", 6u, &ignored_count, err)) {
        jev_jobs_cursor_free(&out_cur);
        jev_jobs_cursor_free(&err_cur);
        free(o_bytes);
        free(e_bytes);
        jev_jobs_ring_free(&ring);
        free(meta);
        jev_lease_release(&lease);
        return false;
    }

    uint32_t flags = JEV_REPORT_CANCELLED
        | (o_cut ? JEV_REPORT_STDOUT_CUT : 0u)
        | (e_cut ? JEV_REPORT_STDERR_CUT : 0u);

    size_t o_txt_len = 0u;
    char *o_txt = jev_streams_text(o_bytes, o_len, &o_txt_len);
    size_t e_txt_len = 0u;
    char *e_txt = jev_streams_text(e_bytes, e_len, &e_txt_len);
    free(o_bytes);
    free(e_bytes);

    jev_report_raw_t rraw = {
        .stdout_text = o_txt,
        .stdout_len = o_txt_len,
        .stderr_text = e_txt,
        .stderr_len = e_txt_len,
        .code = 143,
        .flags = flags,
    };
    jev_report_t dec = jev_report_decode(rraw);
    size_t shown_len = 0u;
    char *shown = jev_report_show(&dec, &shown_len);
    jev_report_free(&dec);

    size_t receipt_len = 0u;
    char *receipt = jev_jobs_with_id(dir, dir_len, meta, meta_len,
                                     shown, shown_len, &receipt_len);
    free(shown);
    free(meta);

    if (!jev_store_put(dir, dir_len, "result.json", 11u, receipt, receipt_len, err)) {
        free(receipt);
        jev_jobs_cursor_free(&out_cur);
        jev_jobs_cursor_free(&err_cur);
        jev_jobs_ring_free(&ring);
        jev_lease_release(&lease);
        return false;
    }

    mark_spool(dir, dir_len, "stdout.ring", 11u, o_count, true);
    mark_spool(dir, dir_len, "stderr.ring", 11u, e_count, true);

    jev_jobs_cursor_close(&out_cur, &ring, "stdout", 6u);
    jev_jobs_cursor_close(&err_cur, &ring, "stderr", 6u);
    jev_jobs_ring_event(&ring, "job.finished", 12u, "{\"receiptAvailable\":true}", 25u);

    size_t lines_len = 0u;
    char *lines = jev_jobs_ring_lines(&ring, &lines_len);
    jev_jobs_ring_free(&ring);

    bool ok = jev_store_put(dir, dir_len, "events.jsonl", 12u, lines, lines_len, err)
        && jev_store_put(dir, dir_len, "receipt.json", 12u, receipt, receipt_len, err);
    free(lines);
    free(receipt);
    jev_lease_release(&lease);
    return ok;
}

int32_t jev_session_reaper_main(const char *const *dirs, const size_t *dir_lens, size_t count) {
    if (!dirs) return 0;
    for (size_t i = 0u; i < count; i += 1u) {
        const char *d = dirs[i] ? dirs[i] : "";
        size_t dlen = dir_lens ? dir_lens[i] : strlen(d);
        jev_err_t err;
        jev_err_init(&err);
        (void)reap_one(d, dlen, &err);
        jev_err_free(&err);
    }
    return 0;
}
