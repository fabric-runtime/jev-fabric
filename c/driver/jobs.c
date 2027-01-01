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

#include "jev_jobs.h"
#include "jev_codec.h"
#include "jev_print.h"
#include "jev_report.h"
#include "jev_spool.h"
#include "jev_sys.h"
#include "jev_text.h"
#include "jev_time.h"
#include "jev_time_core.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#endif

/* =========================================================================
 * Durable Detached Jobs Driver (ISO C23)
 * Port of crates/jev-fabric/src/jobs.rs
 * ========================================================================= */

#define JOBS_TICK_MS UINT64_C(25)

/* ---- Cross-platform Bell (doorbell) ------------------------------------- */

struct jev_bell {
#if defined(_WIN32)
    CRITICAL_SECTION mu;
    CONDITION_VARIABLE cv;
#else
    pthread_mutex_t mu;
    pthread_cond_t cv;
#endif
    size_t signaled;
};

jev_bell_t *jev_bell_new(void) {
    jev_bell_t *b = (jev_bell_t *)jev_xcalloc(1u, sizeof(*b));
#if defined(_WIN32)
    InitializeCriticalSection(&b->mu);
    InitializeConditionVariable(&b->cv);
#else
    (void)pthread_mutex_init(&b->mu, NULL);
#if defined(__linux__)
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr) == 0) {
        (void)pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
        (void)pthread_cond_init(&b->cv, &attr);
        (void)pthread_condattr_destroy(&attr);
    } else {
        (void)pthread_cond_init(&b->cv, NULL);
    }
#else
    (void)pthread_cond_init(&b->cv, NULL);
#endif
#endif
    b->signaled = 0u;
    return b;
}

void jev_bell_free(jev_bell_t *bell) {
    if (!bell) return;
#if defined(_WIN32)
    DeleteCriticalSection(&bell->mu);
#else
    (void)pthread_cond_destroy(&bell->cv);
    (void)pthread_mutex_destroy(&bell->mu);
#endif
    free(bell);
}

void jev_bell_ring(jev_bell_t *bell) {
    if (!bell) return;
#if defined(_WIN32)
    EnterCriticalSection(&bell->mu);
    bell->signaled = 1u;
    WakeAllConditionVariable(&bell->cv);
    LeaveCriticalSection(&bell->mu);
#else
    (void)pthread_mutex_lock(&bell->mu);
    bell->signaled = 1u;
    (void)pthread_cond_broadcast(&bell->cv);
    (void)pthread_mutex_unlock(&bell->mu);
#endif
}

void jev_bell_clear(jev_bell_t *bell) {
    if (!bell) return;
#if defined(_WIN32)
    EnterCriticalSection(&bell->mu);
    bell->signaled = 0u;
    LeaveCriticalSection(&bell->mu);
#else
    (void)pthread_mutex_lock(&bell->mu);
    bell->signaled = 0u;
    (void)pthread_mutex_unlock(&bell->mu);
#endif
}

void jev_bell_rest(jev_bell_t *bell, bool has_ms, uint64_t ms) {
    if (!bell) return;
#if defined(_WIN32)
    EnterCriticalSection(&bell->mu);
    if (bell->signaled != 0u) {
        LeaveCriticalSection(&bell->mu);
        return;
    }
    if (!has_ms) {
        while (bell->signaled == 0u) {
            (void)SleepConditionVariableCS(&bell->cv, &bell->mu, INFINITE);
        }
    } else {
        uint64_t start = jev_sys_now_ms();
        uint64_t deadline = (ms <= UINT64_MAX - start) ? (start + ms) : UINT64_MAX;
        while (bell->signaled == 0u) {
            uint64_t now = jev_sys_now_ms();
            if (now >= deadline) {
                break;
            }
            uint64_t rem = deadline - now;
            DWORD wait_ms = rem > UINT64_C(60000) ? (DWORD)60000u : (DWORD)rem;
            BOOL ok = SleepConditionVariableCS(&bell->cv, &bell->mu, wait_ms);
            if (!ok && GetLastError() == ERROR_TIMEOUT) {
                if (jev_sys_now_ms() >= deadline) {
                    break;
                }
            }
        }
    }
    LeaveCriticalSection(&bell->mu);
#else
    (void)pthread_mutex_lock(&bell->mu);
    if (bell->signaled != 0u) {
        (void)pthread_mutex_unlock(&bell->mu);
        return;
    }
    if (!has_ms) {
        while (bell->signaled == 0u) {
            (void)pthread_cond_wait(&bell->cv, &bell->mu);
        }
    } else {
        uint64_t start = jev_sys_now_ms();
        uint64_t deadline = (ms <= UINT64_MAX - start) ? (start + ms) : UINT64_MAX;
        while (bell->signaled == 0u) {
            uint64_t now = jev_sys_now_ms();
            if (now >= deadline) {
                break;
            }
            uint64_t rem = deadline - now;
#if defined(__APPLE__)
            struct timespec rel;
            rel.tv_sec = (time_t)(rem / UINT64_C(1000));
            rel.tv_nsec = (long)((rem % UINT64_C(1000)) * UINT64_C(1000000));
            int rc = pthread_cond_timedwait_relative_np(&bell->cv, &bell->mu, &rel);
            if (rc == ETIMEDOUT) {
                break;
            }
#else
            struct timespec ts;
#if defined(__linux__)
            (void)clock_gettime(CLOCK_MONOTONIC, &ts);
#else
            (void)clock_gettime(CLOCK_REALTIME, &ts);
#endif
            ts.tv_sec += (time_t)(rem / UINT64_C(1000));
            ts.tv_nsec += (long)((rem % UINT64_C(1000)) * UINT64_C(1000000));
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec += 1;
                ts.tv_nsec -= 1000000000L;
            }
            int rc = pthread_cond_timedwait(&bell->cv, &bell->mu, &ts);
            if (rc == ETIMEDOUT) {
                break;
            }
#endif
        }
    }
    (void)pthread_mutex_unlock(&bell->mu);
#endif
}

/* ---- Cursor ------------------------------------------------------------- */

void jev_jobs_cursor_init(jev_jobs_cursor_t *c, jev_fd_t fd, uint64_t offset,
                          bool rolling, uint64_t ring_bytes) {
    if (!c) return;
    jev_stream_decoder_init(&c->decoder);
    c->offset = offset;
    if (ring_bytes < JEV_SPOOL_RING) {
        c->ring_bytes = JEV_SPOOL_RING;
    } else if (ring_bytes > JEV_SPOOL_RING_MAX) {
        c->ring_bytes = JEV_SPOOL_RING_MAX;
    } else {
        c->ring_bytes = ring_bytes;
    }
    c->file = fd;
    c->rolling = rolling;
    memset(c->_pad, 0, sizeof(c->_pad));
}

void jev_jobs_cursor_free(jev_jobs_cursor_t *c) {
    if (!c) return;
    jev_fd_close(c->file);
    c->file = JEV_INVALID_FD;
    jev_stream_decoder_free(&c->decoder);
}

static void output_event(jev_jobs_ring_t *ring,
                         const char *stream, size_t stream_len,
                         uint64_t offset, uint64_t count, uint64_t omitted,
                         const char *text, size_t text_len,
                         bool changed) {
    if (!changed) return;
    jev_buf_t data;
    jev_buf_init(&data);
    jev_buf_append_c(&data, "{\"stream\":");
    jev_print_quote_into(&data, stream ? stream : "", stream ? stream_len : 0u);
    jev_buf_append_c(&data, ",\"offset\":");
    jev_buf_append_u64(&data, offset);
    jev_buf_append_c(&data, ",\"bytes\":");
    jev_buf_append_u64(&data, count);
    jev_buf_append_c(&data, ",\"omittedBytes\":");
    jev_buf_append_u64(&data, omitted);
    jev_buf_append_c(&data, ",\"text\":");
    jev_print_quote_into(&data, text ? text : "", text ? text_len : 0u);
    jev_buf_push(&data, '}');

    jev_jobs_ring_event(ring, "process.output", 14u, jev_buf_cstr(&data), data.len);
    jev_buf_free(&data);
}

static void limit_reached(jev_jobs_ring_t *ring,
                          const char *stream, size_t stream_len,
                          bool reached) {
    if (!reached) return;
    jev_buf_t data;
    jev_buf_init(&data);
    jev_buf_append_c(&data, "{\"stream\":");
    jev_print_quote_into(&data, stream ? stream : "", stream ? stream_len : 0u);
    jev_buf_append_c(&data, ",\"limitBytes\":1048576,\"mayBeTruncated\":true}");
    jev_jobs_ring_event(ring, "process.spool_limit", 19u, jev_buf_cstr(&data), data.len);
    jev_buf_free(&data);
}

bool jev_jobs_cursor_observe(jev_jobs_cursor_t *c, jev_jobs_ring_t *ring,
                             const char *stream, size_t stream_len,
                             uint64_t *out_count, jev_err_t *err) {
    if (out_count) *out_count = UINT64_C(0);
    if (!c || !ring) {
        jev_err_set(err, 22, "native private job operation failed");
        return false;
    }

    uint64_t start = UINT64_C(0);
    uint64_t omitted = UINT64_C(0);
    uint8_t *bytes = NULL;
    size_t bytes_len = 0u;
    size_t slice_off = 0u;

    if (c->rolling) {
        jev_spool_head_t h;
        if (!jev_spool_head_of(c->file, &h, err)) {
            return false;
        }
        uint64_t win = jev_spool_minus(h.count, JEV_JOBS_DRIVER_WINDOW);
        uint64_t raw_start = win > c->offset ? win : c->offset;
        uint64_t want = jev_spool_minus(h.count, raw_start);
        if (!jev_spool_ring_bytes_in(c->file, raw_start, want, c->ring_bytes,
                                     &bytes, &bytes_len, err)) {
            return false;
        }
        jev_spool_head_t after;
        if (!jev_spool_head_of(c->file, &after, err)) {
            free(bytes);
            return false;
        }
        uint64_t lost = jev_spool_overwritten_in(
            raw_start, (uint64_t)bytes_len, after.count, c->ring_bytes);
        slice_off = lost < (uint64_t)bytes_len ? (size_t)lost : bytes_len;
        start = raw_start + lost;
        omitted = jev_spool_minus(raw_start, c->offset) + lost;
    } else {
        uint64_t size = UINT64_C(0);
        if (!jev_fd_size(c->file, &size, err)) {
            return false;
        }
        uint64_t capped = size < JEV_SPOOL_RING ? size : JEV_SPOOL_RING;
        uint64_t win = jev_spool_minus(capped, JEV_JOBS_DRIVER_WINDOW);
        start = win > c->offset ? win : c->offset;
        if (!jev_spool_read_at(c->file, start, (size_t)JEV_JOBS_DRIVER_WINDOW,
                               &bytes, &bytes_len, err)) {
            return false;
        }
        omitted = jev_spool_minus(start, c->offset);
    }

    const uint8_t *slice = bytes ? (bytes + slice_off) : NULL;
    size_t slice_len = bytes_len - slice_off;

    if (omitted != UINT64_C(0)) {
        jev_stream_decoder_free(&c->decoder);
        jev_stream_decoder_init(&c->decoder);
    }
    jev_stream_decoder_feed(&c->decoder, slice, slice_len);
    free(bytes);

    size_t text_len = 0u;
    char *text = jev_stream_decoder_take(&c->decoder, &text_len);
    uint64_t count = (uint64_t)slice_len;
    c->offset = start + count;

    bool any = count != UINT64_C(0);
    output_event(ring, stream, stream_len, start, count, omitted, text, text_len, any);
    free(text);

    bool reached = any && !c->rolling && (start + count >= JEV_SPOOL_RING);
    limit_reached(ring, stream, stream_len, reached);
    if (out_count) *out_count = count;
    return true;
}

void jev_jobs_cursor_close(jev_jobs_cursor_t *c, jev_jobs_ring_t *ring,
                           const char *stream, size_t stream_len) {
    if (!c) return;
    uint64_t offset = c->offset;
    size_t text_len = 0u;
    char *text = jev_stream_decoder_finish(&c->decoder, &text_len);
    bool changed = text_len > 0u;
    if (ring) {
        output_event(ring, stream, stream_len, offset, UINT64_C(0), UINT64_C(0),
                     text, text_len, changed);
    }
    free(text);
    jev_jobs_cursor_free(c);
}

/* ---- WorkerShared ------------------------------------------------------- */

struct jev_worker_shared {
#if defined(_WIN32)
    CRITICAL_SECTION mu;
#else
    pthread_mutex_t mu;
#endif
    char *id;
    size_t id_len;
    char *result;
    size_t result_len;
    jev_err_t failure;
    jev_bell_t *observer;
    jev_bell_t *feeder;
    atomic_size_t refs;
    atomic_uint_fast64_t written;
    atomic_uint_fast64_t seen;
    atomic_bool stop_requested;
    uint8_t _pad[7];
};

static void ws_lock(jev_worker_shared_t *w) {
#if defined(_WIN32)
    EnterCriticalSection(&w->mu);
#else
    (void)pthread_mutex_lock(&w->mu);
#endif
}

static void ws_unlock(jev_worker_shared_t *w) {
#if defined(_WIN32)
    LeaveCriticalSection(&w->mu);
#else
    (void)pthread_mutex_unlock(&w->mu);
#endif
}

jev_worker_shared_t *jev_worker_shared_new(const char *id, size_t id_len) {
    jev_worker_shared_t *w = (jev_worker_shared_t *)jev_xcalloc(1u, sizeof(*w));
#if defined(_WIN32)
    InitializeCriticalSection(&w->mu);
#else
    (void)pthread_mutex_init(&w->mu, NULL);
#endif
    w->id = jev_xstrndup(id ? id : "", id ? id_len : 0u);
    w->id_len = id ? id_len : 0u;
    w->result = NULL;
    w->result_len = 0u;
    jev_err_init(&w->failure);
    w->observer = jev_bell_new();
    w->feeder = jev_bell_new();
    atomic_init(&w->refs, 1u);
    atomic_init(&w->written, UINT64_C(0));
    atomic_init(&w->seen, UINT64_C(0));
    atomic_init(&w->stop_requested, false);
    return w;
}

jev_worker_shared_t *jev_worker_shared_ref(jev_worker_shared_t *w) {
    if (!w) return NULL;
    atomic_fetch_add_explicit(&w->refs, 1u, memory_order_relaxed);
    return w;
}

void jev_worker_shared_unref(jev_worker_shared_t *w) {
    if (!w) return;
    if (atomic_fetch_sub_explicit(&w->refs, 1u, memory_order_acq_rel) == 1u) {
        free(w->id);
        free(w->result);
        jev_err_free(&w->failure);
        jev_bell_free(w->observer);
        jev_bell_free(w->feeder);
#if defined(_WIN32)
        DeleteCriticalSection(&w->mu);
#else
        (void)pthread_mutex_destroy(&w->mu);
#endif
        free(w);
    }
}

void jev_worker_shared_note_output(jev_worker_shared_t *w) {
    if (!w) return;
    atomic_fetch_add_explicit(&w->written, UINT64_C(1), memory_order_seq_cst);
    jev_bell_ring(w->observer);
}

void jev_worker_shared_request_stop(jev_worker_shared_t *w) {
    if (!w) return;
    atomic_store_explicit(&w->stop_requested, true, memory_order_seq_cst);
    jev_bell_ring(w->observer);
}

void jev_worker_shared_set_failure(jev_worker_shared_t *w, const jev_err_t *err) {
    if (!w || !err) return;
    ws_lock(w);
    jev_err_clone(&w->failure, err);
    ws_unlock(w);
    jev_bell_ring(w->observer);
    jev_bell_ring(w->feeder);
}

bool jev_worker_shared_record_result(jev_worker_shared_t *w,
                                     const char *meta, size_t meta_len,
                                     bool ok, const jev_proc_raw_t *raw,
                                     jev_err_t *err) {
    if (!w) {
        jev_err_set(err, 22, "native private job operation failed");
        return false;
    }

    char *text = NULL;
    size_t text_len = 0u;

    if (ok && raw) {
        size_t out_len = 0u;
        char *out_txt = jev_streams_text(raw->stdout_bytes, raw->stdout_len, &out_len);
        size_t err_len = 0u;
        char *err_txt = jev_streams_text(raw->stderr_bytes, raw->stderr_len, &err_len);

        jev_report_raw_t rraw = {
            .stdout_text = out_txt,
            .stdout_len = out_len,
            .stderr_text = err_txt,
            .stderr_len = err_len,
            .code = raw->code,
            .flags = raw->flags,
        };
        jev_report_t dec = jev_report_decode(rraw);
        size_t shown_len = 0u;
        char *shown = jev_report_show(&dec, &shown_len);
        jev_report_free(&dec);

        text = jev_jobs_with_id(w->id, w->id_len, meta, meta_len,
                                shown, shown_len, &text_len);
        free(shown);
    } else {
        char *stopped = NULL;
        size_t stopped_len = 0u;
        if (!jev_store_read_job_file(w->id, w->id_len, "stop", 4u,
                                     JEV_JOBS_DRIVER_MARKER_LIMIT,
                                     &stopped, &stopped_len, err)) {
            return false;
        }
        bool was_stopped = stopped_len > 0u;
        free(stopped);

        if (!was_stopped) {
            text = jev_jobs_failed(w->id, w->id_len, meta, meta_len,
                                   "command launch failed", 21u, &text_len);
        } else {
            jev_report_t dec = jev_report_decode_copy(
                143, JEV_REPORT_CANCELLED, "", 0u, "", 0u);
            size_t shown_len = 0u;
            char *shown = jev_report_show(&dec, &shown_len);
            jev_report_free(&dec);

            text = jev_jobs_with_id(w->id, w->id_len, meta, meta_len,
                                    shown, shown_len, &text_len);
            free(shown);
        }
    }

    if (!jev_store_put(w->id, w->id_len, "result.json", 11u, text, text_len, err)) {
        free(text);
        return false;
    }

    ws_lock(w);
    free(w->result);
    w->result = text;
    w->result_len = text_len;
    ws_unlock(w);

    jev_bell_ring(w->observer);
    jev_bell_ring(w->feeder);
    return true;
}

static bool ws_has_result(jev_worker_shared_t *w) {
    ws_lock(w);
    bool has = (w->result != NULL);
    ws_unlock(w);
    return has;
}

static bool ws_clone_result(jev_worker_shared_t *w, char **out_text, size_t *out_len) {
    *out_text = NULL;
    *out_len = 0u;
    ws_lock(w);
    bool has = (w->result != NULL);
    if (has) {
        *out_text = jev_xstrndup(w->result, w->result_len);
        *out_len = w->result_len;
    }
    ws_unlock(w);
    return has;
}

static bool ws_clone_failure(jev_worker_shared_t *w, jev_err_t *out_err) {
    ws_lock(w);
    bool has = w->failure.has_err;
    if (has && out_err) {
        jev_err_clone(out_err, &w->failure);
    }
    ws_unlock(w);
    return has;
}

/* ---- Observer loop ------------------------------------------------------ */

static void rest_aligned(jev_bell_t *bell, bool has_ms, uint64_t ms) {
    uint64_t begin = jev_sys_now_ms();
    jev_bell_rest(bell, has_ms, ms);
    uint64_t now = jev_sys_now_ms();
    uint64_t waited = now >= begin ? (now - begin) : UINT64_C(0);
    uint64_t ticks = (waited + JEV_JOBS_TICK_MS - UINT64_C(1)) / JEV_JOBS_TICK_MS;
    if (ticks < UINT64_C(1)) {
        ticks = UINT64_C(1);
    }
    uint64_t target = ticks * JEV_JOBS_TICK_MS;
    if (target > waited && (!has_ms || waited < ms)) {
        jev_sys_sleep_ms(target - waited);
    }
}

bool jev_jobs_observe_loop(jev_worker_shared_t *w,
                           uint64_t timeout_ms,
                           jev_jobs_cursor_t *out_cur,
                           jev_jobs_cursor_t *err_cur,
                           jev_jobs_ring_t *ring,
                           bool announced,
                           const char *parent_pid,
                           size_t parent_pid_len,
                           jev_jobs_cancel_cb on_cancel,
                           void *on_cancel_ctx,
                           jev_err_t *err) {
    jev_jobs_pending_t pending = jev_jobs_first_pending();
    uint32_t fuel = jev_jobs_control_fuel(timeout_ms);

    for (;;) {
        if (fuel == 0u) {
            if (pending.unsaved) {
                size_t l_len = 0u;
                char *ls = jev_jobs_ring_lines(ring, &l_len);
                (void)jev_store_put(w->id, w->id_len, "events.jsonl", 12u, ls, l_len, NULL);
                free(ls);
            }
            if (on_cancel) on_cancel(on_cancel_ctx);
            jev_jobs_cursor_close(out_cur, ring, "stdout", 6u);
            jev_jobs_cursor_close(err_cur, ring, "stderr", 6u);
            jev_err_set(err, 1, "job controller fuel exhausted");
            return false;
        }
        fuel -= 1u;

        jev_bell_clear(w->observer);
        if (ws_clone_failure(w, err)) {
            jev_jobs_cursor_free(out_cur);
            jev_jobs_cursor_free(err_cur);
            return false;
        }

        if (!announced) {
            char *stopped = NULL;
            size_t stopped_len = 0u;
            if (!jev_store_read_job_file(w->id, w->id_len, "stop", 4u,
                                         JEV_JOBS_DRIVER_MARKER_LIMIT,
                                         &stopped, &stopped_len, err)) {
                jev_jobs_cursor_free(out_cur);
                jev_jobs_cursor_free(err_cur);
                return false;
            }
            if (stopped_len > 0u) {
                if (on_cancel) on_cancel(on_cancel_ctx);
            }
            free(stopped);

            if (parent_pid != NULL) {
                size_t cur_ppid_len = 0u;
                char *cur_ppid = jev_store_parent_pid(&cur_ppid_len);
                bool same = (cur_ppid_len == parent_pid_len)
                    && (memcmp(cur_ppid, parent_pid, parent_pid_len) == 0);
                free(cur_ppid);
                if (!same && on_cancel) {
                    on_cancel(on_cancel_ctx);
                }
            }
        } else if (atomic_load_explicit(&w->stop_requested, memory_order_seq_cst)) {
            if (on_cancel) on_cancel(on_cancel_ctx);
        }

        char *receipt = NULL;
        size_t receipt_len = 0u;
        bool has_receipt = ws_clone_result(w, &receipt, &receipt_len);

        uint64_t out_count = UINT64_C(0);
        uint64_t err_count = UINT64_C(0);
        uint64_t cur_written = atomic_load_explicit(&w->written, memory_order_seq_cst);
        if (has_receipt || atomic_load_explicit(&w->seen, memory_order_seq_cst) != cur_written) {
            atomic_store_explicit(&w->seen, cur_written, memory_order_seq_cst);
            if (!jev_jobs_cursor_observe(out_cur, ring, "stdout", 6u, &out_count, err)
                || !jev_jobs_cursor_observe(err_cur, ring, "stderr", 6u, &err_count, err)) {
                free(receipt);
                jev_jobs_cursor_free(out_cur);
                jev_jobs_cursor_free(err_cur);
                return false;
            }
        }

        bool done = has_receipt;
        bool changed = (out_count != UINT64_C(0)) || (err_count != UINT64_C(0));
        bool finished = done && !changed;
        bool due = jev_jobs_save_due(pending, changed, finished);
        if (due) {
            size_t l_len = 0u;
            char *ls = jev_jobs_ring_lines(ring, &l_len);
            bool ok = jev_store_put(w->id, w->id_len, "events.jsonl", 12u, ls, l_len, err);
            free(ls);
            if (!ok) {
                free(receipt);
                jev_jobs_cursor_free(out_cur);
                jev_jobs_cursor_free(err_cur);
                return false;
            }
        }
        pending = jev_jobs_after_tick(pending, changed, due);

        if (finished) {
            jev_jobs_cursor_close(out_cur, ring, "stdout", 6u);
            jev_jobs_cursor_close(err_cur, ring, "stderr", 6u);
            jev_jobs_ring_event(ring, "job.finished", 12u,
                                "{\"receiptAvailable\":true}", 25u);
            size_t l_len = 0u;
            char *ls = jev_jobs_ring_lines(ring, &l_len);
            bool ok = jev_store_put(w->id, w->id_len, "events.jsonl", 12u, ls, l_len, err);
            free(ls);
            if (ok) {
                ok = jev_store_put(w->id, w->id_len, "receipt.json", 12u,
                                   receipt, receipt_len, err);
            }
            free(receipt);
            return ok;
        }
        free(receipt);

        if (!done) {
            uint64_t rest_ms = UINT64_C(0);
            bool has_ms = jev_jobs_rest_for(pending, announced, &rest_ms);
            rest_aligned(w->observer, has_ms, rest_ms);
        }
    }
}

/* ---- Worker threads (__job-worker) -------------------------------------- */

typedef struct feeder_ctx {
    jev_worker_shared_t *w;
    uint64_t until_ms;
    jev_fd_t writer;
} feeder_ctx_t;

static void run_feeder_body(feeder_ctx_t *fc) {
    jev_worker_shared_t *w = fc->w;
    uint64_t until_ms = fc->until_ms;
    jev_fd_t writer = fc->writer;
    free(fc);

    uint64_t delay_ms = UINT64_C(1);
    for (;;) {
        jev_bell_clear(w->feeder);
        if (jev_sys_now_ms() >= until_ms) {
            jev_fd_close(writer);
            jev_worker_shared_unref(w);
            return;
        }
        if (ws_has_result(w)) {
            jev_fd_close(writer);
            size_t ignored = 0u;
            (void)jev_store_enqueue(w->id, w->id_len, "", 0u, true,
                                    JEV_JOBS_QUEUE_MAX, &ignored, NULL);
            jev_worker_shared_unref(w);
            return;
        }

        bool moved = false;
        uint8_t *raw = NULL;
        size_t raw_len = 0u;
        jev_err_t deq_err;
        jev_err_init(&deq_err);
        if (jev_store_dequeue(w->id, w->id_len, JEV_JOBS_QUEUE_MAX, &raw, &raw_len, &deq_err)) {
            jev_jobs_queue_t q = jev_jobs_taken_bytes(raw, raw_len);
            free(raw);
            moved = (q.len > 0u) || q.closed;
            if (q.len > 0u && !jev_fd_write_all(writer, q.bytes, q.len, NULL)) {
                jev_jobs_queue_free(&q);
                jev_fd_close(writer);
                size_t ignored = 0u;
                (void)jev_store_enqueue(w->id, w->id_len, "", 0u, true,
                                        JEV_JOBS_QUEUE_MAX, &ignored, NULL);
                jev_err_free(&deq_err);
                jev_worker_shared_unref(w);
                return;
            }
            bool closed = q.closed;
            jev_jobs_queue_free(&q);
            if (closed) {
                jev_fd_close(writer);
                jev_err_free(&deq_err);
                jev_worker_shared_unref(w);
                return;
            }
        }
        jev_err_free(&deq_err);

        if (moved) {
            delay_ms = UINT64_C(1);
        } else {
            delay_ms *= UINT64_C(2);
            if (delay_ms > UINT64_C(100)) {
                delay_ms = UINT64_C(100);
            }
        }
        jev_bell_rest(w->feeder, true, delay_ms);
    }
}

typedef struct work_ctx {
    jev_worker_shared_t *w;
    jev_strvec_t argv;
    char *cwd;
    size_t cwd_len;
    char *meta;
    size_t meta_len;
    uint64_t timeout_ms;
    jev_fd_t stdin_r;
    jev_fd_t out_w;
    jev_fd_t err_w;
    bool inherit_stdin;
    bool rolling;
    uint8_t _pad[6];
} work_ctx_t;

static void worker_note_output_cb(void *ctx) {
    jev_worker_shared_note_output((jev_worker_shared_t *)ctx);
}

static void run_work_body(work_ctx_t *wc) {
    jev_supervise_t sup;
    jev_supervise_init(&sup, (const char *const *)wc->argv.items, wc->argv.len, wc->timeout_ms);
    sup.arg_lens = wc->argv.lens;
    sup.timeout_max = JEV_PROC_JOB_TIMEOUT_MAX_MS;
    sup.inherit_stdin = wc->inherit_stdin;
    sup.stdin_file = wc->stdin_r;
    sup.log_out = wc->out_w;
    sup.log_err = wc->err_w;
    sup.rolling = wc->rolling;
    sup.cwd = wc->cwd;
    sup.cwd_len = wc->cwd_len;
    sup.on_output = worker_note_output_cb;
    sup.on_output_ctx = wc->w;

    jev_proc_raw_t raw;
    memset(&raw, 0, sizeof(raw));
    jev_err_t sup_err;
    jev_err_init(&sup_err);
    bool ok = jev_proc_supervise_bytes(&sup, &raw, &sup_err);
    jev_err_free(&sup_err);

    jev_err_t rec_err;
    jev_err_init(&rec_err);
    if (!jev_worker_shared_record_result(wc->w, wc->meta, wc->meta_len, ok, &raw, &rec_err)) {
        jev_worker_shared_set_failure(wc->w, &rec_err);
    }
    jev_err_free(&rec_err);
    jev_proc_raw_free(&raw);

    jev_worker_shared_unref(wc->w);
    jev_strvec_free(&wc->argv);
    free(wc->cwd);
    free(wc->meta);
    free(wc);
}

#if defined(_WIN32)
static DWORD WINAPI feeder_thread_win(LPVOID arg) {
    run_feeder_body((feeder_ctx_t *)arg);
    return 0;
}
static DWORD WINAPI work_thread_win(LPVOID arg) {
    run_work_body((work_ctx_t *)arg);
    return 0;
}
#else
static void *feeder_thread_posix(void *arg) {
    run_feeder_body((feeder_ctx_t *)arg);
    return NULL;
}
static void *work_thread_posix(void *arg) {
    run_work_body((work_ctx_t *)arg);
    return NULL;
}
#endif

static void worker_cancel_scope_cb(void *ctx) {
    (void)ctx;
    jev_proc_cancel_scope();
}

static bool worker_run(const char *id, size_t id_len,
                       const char *mode, size_t mode_len,
                       const char *cwd, size_t cwd_len,
                       const char *const *argv, const size_t *arg_lens, size_t argc,
                       uint64_t timeout_ms, jev_err_t *err) {
    if (!jev_store_claim(id, id_len, err)) {
        return false;
    }

    char *ready = NULL;
    size_t ready_len = 0u;
    if (!jev_store_read_job_file(id, id_len, "ready", 5u,
                                 JEV_JOBS_DRIVER_MARKER_LIMIT, &ready, &ready_len, err)) {
        return false;
    }
    char *receipt = NULL;
    size_t receipt_len = 0u;
    if (!jev_store_read_job_file(id, id_len, "receipt.json", 12u,
                                 JEV_JOBS_DRIVER_SPOOL_LIMIT, &receipt, &receipt_len, err)) {
        free(ready);
        return false;
    }
    char *meta = NULL;
    size_t meta_len = 0u;
    if (!jev_store_read_job_file(id, id_len, "meta.json", 9u,
                                 JEV_JOBS_META_LIMIT, &meta, &meta_len, err)) {
        free(ready);
        free(receipt);
        return false;
    }
    bool already = (ready_len > 0u) || (receipt_len > 0u);
    free(ready);
    free(receipt);
    if (already) {
        free(meta);
        jev_err_set(err, 1, "job already started or terminal");
        return false;
    }

    jev_str_t m = jev_str_make(mode, mode_len);
    bool rolling = false;
    bool mode_pipe = false;
    bool mode_session = false;
    bool mode_session_null = false;
    if (jev_str_eq_c(m, "batch")) {
        rolling = false;
    } else if (jev_str_eq_c(m, "pipe")) {
        rolling = true;
        mode_pipe = true;
    } else if (jev_str_eq_c(m, "session")) {
        rolling = true;
        mode_session = true;
    } else if (jev_str_eq_c(m, "session-null")) {
        rolling = true;
        mode_session_null = true;
    } else {
        free(meta);
        jev_err_set(err, 2, "unknown job worker mode");
        return false;
    }

    const char *out_name = rolling ? "stdout.ring" : "stdout.bin";
    const char *err_name = rolling ? "stderr.ring" : "stderr.bin";
    size_t out_name_len = strlen(out_name);
    size_t err_name_len = strlen(err_name);

    jev_fd_t out_w = JEV_INVALID_FD;
    jev_fd_t err_w = JEV_INVALID_FD;
    jev_fd_t out_r = JEV_INVALID_FD;
    jev_fd_t err_r = JEV_INVALID_FD;
    if (!jev_store_open_spool(id, id_len, out_name, out_name_len, true, &out_w, err)
        || !jev_store_open_spool(id, id_len, err_name, err_name_len, true, &err_w, err)
        || !jev_store_open_spool(id, id_len, out_name, out_name_len, false, &out_r, err)
        || !jev_store_open_spool(id, id_len, err_name, err_name_len, false, &err_r, err)) {
        jev_fd_close(out_w);
        jev_fd_close(err_w);
        jev_fd_close(out_r);
        jev_fd_close(err_r);
        free(meta);
        return false;
    }

    jev_fd_t stdin_r = JEV_INVALID_FD;
    jev_fd_t pipe_w = JEV_INVALID_FD;
    if (mode_pipe) {
        if (!jev_proc_create_pipe(&stdin_r, &pipe_w, err)) {
            jev_fd_close(out_w);
            jev_fd_close(err_w);
            jev_fd_close(out_r);
            jev_fd_close(err_r);
            free(meta);
            return false;
        }
    } else if (mode_session_null) {
        jev_fd_t tmp_w = JEV_INVALID_FD;
        if (!jev_proc_create_pipe(&stdin_r, &tmp_w, err)) {
            jev_fd_close(out_w);
            jev_fd_close(err_w);
            jev_fd_close(out_r);
            jev_fd_close(err_r);
            free(meta);
            return false;
        }
        jev_fd_close(tmp_w);
    }

    bool inherit_stdin = mode_session;
    char *parent = NULL;
    size_t parent_len = 0u;
    if (mode_session || mode_session_null) {
        parent = jev_store_parent_pid(&parent_len);
    }

    jev_jobs_ring_t ring;
    jev_jobs_started_ring(id, id_len, meta, meta_len, &ring);
    size_t ring_lines_len = 0u;
    char *ring_lines = jev_jobs_ring_lines(&ring, &ring_lines_len);
    bool put_ok = jev_store_put(id, id_len, "events.jsonl", 12u,
                                ring_lines, ring_lines_len, err)
        && jev_store_put(id, id_len, "ready", 5u, "ready", 5u, err);
    free(ring_lines);
    if (!put_ok) {
        jev_jobs_ring_free(&ring);
        free(parent);
        jev_fd_close(stdin_r);
        jev_fd_close(pipe_w);
        jev_fd_close(out_w);
        jev_fd_close(err_w);
        jev_fd_close(out_r);
        jev_fd_close(err_r);
        free(meta);
        return false;
    }

    jev_worker_shared_t *w = jev_worker_shared_new(id, id_len);

    bool has_feeder = false;
#if defined(_WIN32)
    HANDLE feeder_th = NULL;
    HANDLE work_th = NULL;
#else
    pthread_t feeder_th;
    pthread_t work_th;
#endif

    if (jev_fd_valid(pipe_w)) {
        feeder_ctx_t *fc = (feeder_ctx_t *)jev_xmalloc(sizeof(*fc));
        fc->w = jev_worker_shared_ref(w);
        uint64_t fuel_ms = (uint64_t)jev_jobs_control_fuel(timeout_ms) * JEV_JOBS_TICK_MS;
        uint64_t now = jev_sys_now_ms();
        fc->until_ms = (fuel_ms <= UINT64_MAX - now) ? (now + fuel_ms) : UINT64_MAX;
        fc->writer = pipe_w;
#if defined(_WIN32)
        feeder_th = CreateThread(NULL, 0, feeder_thread_win, fc, 0, NULL);
        if (feeder_th != NULL) {
            has_feeder = true;
        } else {
            jev_fd_close(pipe_w);
            jev_worker_shared_unref(fc->w);
            free(fc);
        }
#else
        if (pthread_create(&feeder_th, NULL, feeder_thread_posix, fc) == 0) {
            has_feeder = true;
        } else {
            jev_fd_close(pipe_w);
            jev_worker_shared_unref(fc->w);
            free(fc);
        }
#endif
    }

    work_ctx_t *wc = (work_ctx_t *)jev_xcalloc(1u, sizeof(*wc));
    wc->w = jev_worker_shared_ref(w);
    jev_strvec_init(&wc->argv);
    for (size_t i = 0u; i < argc; i += 1u) {
        size_t alen = arg_lens ? arg_lens[i] : strlen(argv[i]);
        jev_strvec_push_n(&wc->argv, argv[i], alen);
    }
    wc->cwd = jev_xstrndup(cwd ? cwd : "", cwd ? cwd_len : 0u);
    wc->cwd_len = cwd ? cwd_len : 0u;
    wc->meta = meta;
    wc->meta_len = meta_len;
    wc->timeout_ms = timeout_ms;
    wc->stdin_r = stdin_r;
    wc->out_w = out_w;
    wc->err_w = err_w;
    wc->inherit_stdin = inherit_stdin;
    wc->rolling = rolling;

    bool has_work = false;
#if defined(_WIN32)
    work_th = CreateThread(NULL, 0, work_thread_win, wc, 0, NULL);
    has_work = (work_th != NULL);
#else
    has_work = (pthread_create(&work_th, NULL, work_thread_posix, wc) == 0);
#endif
    if (!has_work) {
        jev_fd_close(wc->stdin_r);
        jev_fd_close(wc->out_w);
        jev_fd_close(wc->err_w);
        jev_worker_shared_unref(wc->w);
        jev_strvec_free(&wc->argv);
        free(wc->cwd);
        free(wc->meta);
        free(wc);
        jev_fd_close(out_r);
        jev_fd_close(err_r);
        jev_jobs_ring_free(&ring);
        free(parent);
        if (has_feeder) {
            jev_err_t dummy_err;
            jev_err_init(&dummy_err);
            jev_err_set(&dummy_err, 1, "thread creation failed");
            jev_worker_shared_set_failure(w, &dummy_err);
            jev_err_free(&dummy_err);
#if defined(_WIN32)
            (void)WaitForSingleObject(feeder_th, INFINITE);
            CloseHandle(feeder_th);
#else
            (void)pthread_join(feeder_th, NULL);
#endif
        }
        jev_worker_shared_unref(w);
        jev_err_set(err, 1, "native worker launch failed");
        return false;
    }

    jev_jobs_cursor_t out_cur;
    jev_jobs_cursor_t err_cur;
    jev_jobs_cursor_init(&out_cur, out_r, UINT64_C(0), rolling, JEV_SPOOL_RING);
    jev_jobs_cursor_init(&err_cur, err_r, UINT64_C(0), rolling, JEV_SPOOL_RING);

    bool obs_res = jev_jobs_observe_loop(w, timeout_ms, &out_cur, &err_cur, &ring,
                                         false, parent, parent_len,
                                         worker_cancel_scope_cb, NULL, err);

#if defined(_WIN32)
    (void)WaitForSingleObject(work_th, INFINITE);
    CloseHandle(work_th);
    if (has_feeder) {
        (void)WaitForSingleObject(feeder_th, INFINITE);
        CloseHandle(feeder_th);
    }
#else
    (void)pthread_join(work_th, NULL);
    if (has_feeder) {
        (void)pthread_join(feeder_th, NULL);
    }
#endif

    jev_jobs_ring_free(&ring);
    free(parent);
    jev_worker_shared_unref(w);
    return obs_res;
}

/* ---- Status, recovery, wait, stop --------------------------------------- */

static bool recover(const char *id, size_t id_len,
                    char *receipt, size_t receipt_len,
                    char **out_text, size_t *out_len, jev_err_t *err) {
    if (receipt_len > 0u) {
        *out_text = receipt;
        *out_len = receipt_len;
        return true;
    }
    free(receipt);

    char *meta = NULL;
    size_t meta_len = 0u;
    if (!jev_store_read_job_file(id, id_len, "meta.json", 9u,
                                 JEV_JOBS_META_LIMIT, &meta, &meta_len, err)) {
        return false;
    }
    size_t failed_len = 0u;
    char *failed = jev_jobs_failed(id, id_len, meta, meta_len,
                                   "worker exited without a terminal receipt", 40u,
                                   &failed_len);
    free(meta);

    if (!jev_store_put(id, id_len, "receipt.json", 12u, failed, failed_len, err)) {
        free(failed);
        return false;
    }
    *out_text = failed;
    *out_len = failed_len;
    return true;
}

bool jev_jobs_status_read(const char *id, size_t id_len,
                          char **out_text, size_t *out_len, jev_err_t *err) {
    if (out_text) *out_text = NULL;
    if (out_len) *out_len = 0u;
    if (!out_text || !out_len) {
        jev_err_set(err, 22, "native private job operation failed");
        return false;
    }

    char *current = NULL;
    size_t current_len = 0u;
    if (!jev_store_read_job_file(id, id_len, "receipt.json", 12u,
                                 JEV_JOBS_DRIVER_SPOOL_LIMIT, &current, &current_len, err)) {
        return false;
    }
    if (current_len > 0u) {
        *out_text = current;
        *out_len = current_len;
        return true;
    }
    free(current);

    bool locked = false;
    if (!jev_store_probe_lease(id, id_len, &locked, err)) {
        return false;
    }
    if (locked) {
        *out_text = jev_xstrndup("", 0u);
        *out_len = 0u;
        return true;
    }

    char *again = NULL;
    size_t again_len = 0u;
    if (!jev_store_read_job_file(id, id_len, "receipt.json", 12u,
                                 JEV_JOBS_DRIVER_SPOOL_LIMIT, &again, &again_len, err)) {
        return false;
    }
    return recover(id, id_len, again, again_len, out_text, out_len, err);
}

static bool settled_read(const char *id, size_t id_len,
                         char **out_text, size_t *out_len, jev_err_t *err) {
    *out_text = NULL;
    *out_len = 0u;

    char *current = NULL;
    size_t current_len = 0u;
    if (!jev_store_read_job_file(id, id_len, "receipt.json", 12u,
                                 JEV_JOBS_DRIVER_SPOOL_LIMIT, &current, &current_len, err)) {
        return false;
    }
    if (current_len > 0u) {
        *out_text = current;
        *out_len = current_len;
        return true;
    }
    free(current);

    char *ready = NULL;
    size_t ready_len = 0u;
    if (!jev_store_read_job_file(id, id_len, "ready", 5u,
                                 JEV_JOBS_DRIVER_MARKER_LIMIT, &ready, &ready_len, err)) {
        return false;
    }
    bool is_ready = ready_len > 0u;
    free(ready);
    if (!is_ready) {
        *out_text = jev_xstrndup("", 0u);
        *out_len = 0u;
        return true;
    }

    bool locked = false;
    if (!jev_store_probe_lease(id, id_len, &locked, err)) {
        return false;
    }
    if (locked) {
        *out_text = jev_xstrndup("", 0u);
        *out_len = 0u;
        return true;
    }

    char *again = NULL;
    size_t again_len = 0u;
    if (!jev_store_read_job_file(id, id_len, "receipt.json", 12u,
                                 JEV_JOBS_DRIVER_SPOOL_LIMIT, &again, &again_len, err)) {
        return false;
    }
    return recover(id, id_len, again, again_len, out_text, out_len, err);
}

static bool show_running(const char *id, size_t id_len,
                         jev_jobs_out_cb out_cb, void *out_ctx, jev_err_t *err) {
    char *meta = NULL;
    size_t meta_len = 0u;
    if (!jev_store_read_job_file(id, id_len, "meta.json", 9u,
                                 JEV_JOBS_META_LIMIT, &meta, &meta_len, err)) {
        return false;
    }
    size_t run_len = 0u;
    char *run = jev_jobs_running(id, id_len, meta, meta_len, &run_len);
    free(meta);
    if (out_cb) {
        out_cb(run, run_len, out_ctx);
    }
    free(run);
    return true;
}

typedef bool (*poll_look_fn)(void *ctx, char **out_text, size_t *out_len, jev_err_t *err);

static bool poll_until(uint64_t fuel_ticks,
                       char *initial_text, size_t initial_len,
                       poll_look_fn look, void *ctx,
                       char **out_text, size_t *out_len, jev_err_t *err) {
    uint64_t start = jev_sys_now_ms();
    uint64_t dur = fuel_ticks * JEV_JOBS_TICK_MS;
    uint64_t ceiling = (dur <= UINT64_MAX - start) ? (start + dur) : UINT64_MAX;

    char *text = initial_text;
    size_t text_len = initial_len;
    size_t n = 0u;

    while (text_len == 0u) {
        uint64_t now = jev_sys_now_ms();
        if (now >= ceiling) {
            free(text);
            *out_text = jev_xstrndup("", 0u);
            *out_len = 0u;
            return true;
        }
        uint64_t delay = jev_jobs_poll_delay(n);
        uint64_t rem = ceiling - now;
        if (delay > rem) {
            delay = rem;
        }
        jev_sys_sleep_ms(delay);
        free(text);
        text = NULL;
        text_len = 0u;
        if (!look(ctx, &text, &text_len, err)) {
            return false;
        }
        n += 1u;
    }
    *out_text = text;
    *out_len = text_len;
    return true;
}

typedef struct id_slice {
    const char *id;
    size_t id_len;
} id_slice_t;

static bool look_status_read(void *ctx, char **out_text, size_t *out_len, jev_err_t *err) {
    const id_slice_t *s = (const id_slice_t *)ctx;
    return jev_jobs_status_read(s->id, s->id_len, out_text, out_len, err);
}

static bool look_ready_marker(void *ctx, char **out_text, size_t *out_len, jev_err_t *err) {
    const id_slice_t *s = (const id_slice_t *)ctx;
    return jev_store_read_job_file(s->id, s->id_len, "ready", 5u,
                                   JEV_JOBS_DRIVER_MARKER_LIMIT, out_text, out_len, err);
}

static bool wait_for(uint64_t fuel_ticks, const char *id, size_t id_len,
                     jev_jobs_out_cb out_cb, void *out_ctx, jev_err_t *err) {
    char *initial = NULL;
    size_t initial_len = 0u;
    if (!jev_jobs_status_read(id, id_len, &initial, &initial_len, err)) {
        return false;
    }
    id_slice_t slice = { .id = id, .id_len = id_len };
    char *text = NULL;
    size_t text_len = 0u;
    if (!poll_until(fuel_ticks, initial, initial_len, look_status_read, &slice,
                    &text, &text_len, err)) {
        return false;
    }
    if (text_len > 0u) {
        if (out_cb) {
            out_cb(text, text_len, out_ctx);
        }
        free(text);
        return true;
    }
    free(text);
    return show_running(id, id_len, out_cb, out_ctx, err);
}

static bool within(const char *raw, size_t raw_len, uint64_t max_ms,
                   uint64_t *out_ms, jev_err_t *err) {
    uint32_t v = 0u;
    if (!jev_time_read_u32(raw, raw_len, &v) || (uint64_t)v < UINT64_C(1) || (uint64_t)v > max_ms) {
        jev_err_setf(err, 2, "timeout must be 1..%llu milliseconds",
                     (unsigned long long)max_ms);
        return false;
    }
    *out_ms = (uint64_t)v;
    return true;
}

static bool start_checked(const char *ms, size_t ms_len,
                          const char *label, size_t label_len,
                          const char *cwd, size_t cwd_len,
                          const char *mode, size_t mode_len,
                          const char *const *argv, const size_t *arg_lens, size_t argc,
                          jev_jobs_out_cb out_cb, void *out_ctx, jev_err_t *err) {
    uint64_t limit = UINT64_C(0);
    if (!within(ms, ms_len, JEV_PROC_JOB_TIMEOUT_MAX_MS, &limit, err)) {
        return false;
    }
    char *chosen = NULL;
    size_t chosen_len = 0u;
    if (!jev_jobs_optional_label(label, label_len, &chosen, &chosen_len, err)) {
        return false;
    }
    if (cwd_len > 0u) {
        jev_err_t dir_err;
        jev_err_init(&dir_err);
        bool dir_ok = jev_store_directory(cwd, cwd_len, &dir_err);
        jev_err_free(&dir_err);
        if (!dir_ok) {
            free(chosen);
            jev_err_set(err, 2, "cwd must be an existing directory");
            return false;
        }
    }

    char *self_bin = NULL;
    size_t self_bin_len = 0u;
    if (!jev_store_self_path(&self_bin, &self_bin_len, err)) {
        free(chosen);
        return false;
    }

    char *id = NULL;
    size_t id_len = 0u;
    if (!jev_store_make(JEV_JOBS_DRIVER_MAX_JOBS, &id, &id_len, err)) {
        free(self_bin);
        free(chosen);
        return false;
    }

    size_t clock_len = 0u;
    char *clock = jev_store_clock_ms(&clock_len);
    bool is_pipe = (mode_len == 4u && memcmp(mode, "pipe", 4u) == 0);
    size_t meta_len = 0u;
    char *meta = jev_jobs_meta(chosen, chosen_len, clock, clock_len,
                               "durable", 7u, is_pipe, &meta_len);
    free(clock);
    free(chosen);

    if (!jev_store_put(id, id_len, "meta.json", 9u, meta, meta_len, err)) {
        free(meta);
        free(id);
        free(self_bin);
        return false;
    }

    char limit_buf[32];
    int limit_n = snprintf(limit_buf, sizeof(limit_buf), "%llu", (unsigned long long)limit);
    size_t limit_len = limit_n > 0 ? (size_t)limit_n : 0u;

    jev_strvec_t worker_argv;
    jev_strvec_init(&worker_argv);
    jev_strvec_push_n(&worker_argv, self_bin, self_bin_len);
    jev_strvec_push_n(&worker_argv, "--RTS", 5u);
    jev_strvec_push_n(&worker_argv, "__job-worker", 12u);
    jev_strvec_push_n(&worker_argv, id, id_len);
    jev_strvec_push_n(&worker_argv, limit_buf, limit_len);
    jev_strvec_push_n(&worker_argv, mode ? mode : "", mode ? mode_len : 0u);
    jev_strvec_push_n(&worker_argv, cwd ? cwd : "", cwd ? cwd_len : 0u);
    for (size_t i = 0u; i < argc; i += 1u) {
        size_t alen = arg_lens ? arg_lens[i] : strlen(argv[i]);
        jev_strvec_push_n(&worker_argv, argv[i], alen);
    }
    free(self_bin);

    jev_err_t spawn_err;
    jev_err_init(&spawn_err);
    bool spawned = jev_store_spawn_detached((const char *const *)worker_argv.items,
                                            worker_argv.lens, worker_argv.len, &spawn_err);
    jev_err_free(&spawn_err);
    jev_strvec_free(&worker_argv);

    if (!spawned) {
        size_t flen = 0u;
        char *failed = jev_jobs_failed(id, id_len, meta, meta_len,
                                       "worker launch failed", 20u, &flen);
        (void)jev_store_put(id, id_len, "receipt.json", 12u, failed, flen, NULL);
        free(failed);
        free(meta);
        free(id);
        jev_err_set(err, 1, "native worker launch failed");
        return false;
    }
    free(meta);

    id_slice_t slice = { .id = id, .id_len = id_len };
    char *ready = NULL;
    size_t ready_len = 0u;
    bool polled = poll_until(UINT64_C(200), jev_xstrndup("", 0u), 0u,
                             look_ready_marker, &slice, &ready, &ready_len, err);
    if (!polled) {
        free(id);
        return false;
    }
    if (ready_len > 0u) {
        free(ready);
        jev_buf_t out_json;
        jev_buf_init(&out_json);
        jev_buf_append_c(&out_json, "{\"id\":");
        jev_print_quote_into(&out_json, id, id_len);
        jev_buf_push(&out_json, '}');
        if (out_cb) {
            out_cb(jev_buf_cstr(&out_json), out_json.len, out_ctx);
        }
        jev_buf_free(&out_json);
        free(id);
        return true;
    }
    free(ready);
    (void)jev_store_put(id, id_len, "stop", 4u, "stop", 4u, NULL);
    free(id);
    jev_err_set(err, 1, "native job did not become ready");
    return false;
}

/* ---- events, follow, list, write, read ---------------------------------- */

static void split_lines(const char *text, size_t len,
                        const char ***out_ptrs, size_t **out_lens, size_t *out_count) {
    size_t n = 1u;
    for (size_t i = 0u; i < len; i += 1u) {
        if (text[i] == '\n') {
            n += 1u;
        }
    }
    const char **ptrs = (const char **)jev_xmalloc(n * sizeof(const char *));
    size_t *lens = (size_t *)jev_xmalloc(n * sizeof(size_t));

    size_t idx = 0u;
    size_t start = 0u;
    for (size_t i = 0u; i < len; i += 1u) {
        if (text[i] == '\n') {
            ptrs[idx] = text + start;
            lens[idx] = i - start;
            idx += 1u;
            start = i + 1u;
        }
    }
    ptrs[idx] = text ? (text + start) : "";
    lens[idx] = len - start;
    idx += 1u;

    *out_ptrs = ptrs;
    *out_lens = lens;
    *out_count = idx;
}

static bool events_cmd(const char *id, size_t id_len, uint32_t after,
                       jev_jobs_out_cb out_cb, void *out_ctx, jev_err_t *err) {
    char *text = NULL;
    size_t text_len = 0u;
    if (!jev_store_read_job_file(id, id_len, "events.jsonl", 12u,
                                 JEV_JOBS_DRIVER_SPOOL_LIMIT, &text, &text_len, err)) {
        return false;
    }
    const char **ptrs = NULL;
    size_t *lens = NULL;
    size_t count = 0u;
    split_lines(text, text_len, &ptrs, &lens, &count);

    for (size_t i = 0u; i < count; i += 1u) {
        uint32_t seq = 0u;
        if (jev_jobs_sequence(ptrs[i], lens[i], &seq) && seq > after) {
            if (out_cb) {
                out_cb(ptrs[i], lens[i], out_ctx);
            }
        }
    }
    free(ptrs);
    free(lens);
    free(text);
    return true;
}

static bool parse_cursor(const char *raw, size_t raw_len, uint32_t *out, jev_err_t *err) {
    if (!jev_time_read_u32(raw, raw_len, out)) {
        jev_err_set(err, 2, "after-sequence must be a U32");
        return false;
    }
    return true;
}

static bool events_ready(const char *id, size_t id_len, uint32_t after,
                         bool *out_ready, jev_err_t *err) {
    *out_ready = false;
    char *receipt = NULL;
    size_t receipt_len = 0u;
    if (!settled_read(id, id_len, &receipt, &receipt_len, err)) {
        return false;
    }
    bool has_receipt = receipt_len > 0u;
    free(receipt);

    char *text = NULL;
    size_t text_len = 0u;
    if (!jev_store_read_job_file(id, id_len, "events.jsonl", 12u,
                                 JEV_JOBS_DRIVER_SPOOL_LIMIT, &text, &text_len, err)) {
        return false;
    }
    const char **ptrs = NULL;
    size_t *lens = NULL;
    size_t count = 0u;
    split_lines(text, text_len, &ptrs, &lens, &count);
    bool has_pending = jev_jobs_pending_events(ptrs, lens, count, after);
    free(ptrs);
    free(lens);
    free(text);

    *out_ready = has_receipt || has_pending;
    return true;
}

static bool events_wait(const char *id, size_t id_len, uint32_t after, uint64_t ms,
                        jev_jobs_out_cb out_cb, void *out_ctx, jev_err_t *err) {
    bool found = false;
    if (!events_ready(id, id_len, after, &found, err)) {
        return false;
    }
    uint64_t fuel = (ms + UINT64_C(24)) / UINT64_C(25);
    while (!found && fuel > UINT64_C(0)) {
        jev_sys_sleep_ms(JOBS_TICK_MS);
        if (!events_ready(id, id_len, after, &found, err)) {
            return false;
        }
        fuel -= UINT64_C(1);
    }
    return events_cmd(id, id_len, after, out_cb, out_ctx, err);
}

static bool follow_cmd(const char *id, size_t id_len, uint32_t after, uint64_t ms,
                       jev_jobs_out_cb out_cb, void *out_ctx, jev_err_t *err) {
    uint64_t started = jev_sys_now_ms();
    uint32_t cursor = after;
    uint64_t fuel = jev_jobs_follow_fuel(ms);

    for (;;) {
        char *receipt = NULL;
        size_t receipt_len = 0u;
        if (!settled_read(id, id_len, &receipt, &receipt_len, err)) {
            return false;
        }
        char *text = NULL;
        size_t text_len = 0u;
        if (!jev_store_read_job_file(id, id_len, "events.jsonl", 12u,
                                     JEV_JOBS_DRIVER_SPOOL_LIMIT, &text, &text_len, err)) {
            free(receipt);
            return false;
        }
        const char **ptrs = NULL;
        size_t *lens = NULL;
        size_t count = 0u;
        split_lines(text, text_len, &ptrs, &lens, &count);

        jev_strvec_t outs;
        jev_strvec_init(&outs);
        cursor = jev_jobs_follow(ptrs, lens, count, cursor, &outs);
        free(ptrs);
        free(lens);
        free(text);

        if (out_cb) {
            for (size_t i = 0u; i < outs.len; i += 1u) {
                out_cb(outs.items[i], outs.lens[i], out_ctx);
            }
        }
        jev_strvec_free(&outs);

        uint64_t now = jev_sys_now_ms();
        uint64_t elapsed = now >= started ? (now - started) : UINT64_C(0);
        bool expired = elapsed >= ms;
        jev_jobs_follow_decision_t dec = jev_jobs_follow_decision(receipt_len > 0u, expired);

        if (dec == JEV_JOBS_FOLLOW_FINISHED) {
            size_t end_len = 0u;
            char *end = jev_jobs_end_json("finished", 8u, cursor,
                                          receipt, receipt_len, &end_len);
            free(receipt);
            if (out_cb) {
                out_cb(end, end_len, out_ctx);
            }
            free(end);
            return true;
        }
        free(receipt);

        if (dec == JEV_JOBS_FOLLOW_EXPIRED || fuel == UINT64_C(0)) {
            char *meta = NULL;
            size_t meta_len = 0u;
            if (!jev_store_read_job_file(id, id_len, "meta.json", 9u,
                                         JEV_JOBS_META_LIMIT, &meta, &meta_len, err)) {
                return false;
            }
            size_t run_len = 0u;
            char *run = jev_jobs_running(id, id_len, meta, meta_len, &run_len);
            free(meta);
            size_t end_len = 0u;
            char *end = jev_jobs_end_json("timeout", 7u, cursor, run, run_len, &end_len);
            free(run);
            if (out_cb) {
                out_cb(end, end_len, out_ctx);
            }
            free(end);
            return true;
        }
        fuel -= UINT64_C(1);
        jev_sys_sleep_ms(JOBS_TICK_MS);
    }
}

bool jev_jobs_inspect_one(const char *id, size_t id_len, bool sessions,
                          jev_jobs_entry_t *out_entry) {
    if (!out_entry) return false;
    memset(out_entry, 0, sizeof(*out_entry));

    jev_err_t e1, e2, e3;
    jev_err_init(&e1);
    jev_err_init(&e2);
    jev_err_init(&e3);

    char *meta = NULL;
    size_t meta_len = 0u;
    bool meta_ok = jev_store_read_job_file(id, id_len, "meta.json", 9u,
                                           JEV_JOBS_META_LIMIT, &meta, &meta_len, &e1);
    char *receipt = NULL;
    size_t receipt_len = 0u;
    bool receipt_ok = jev_store_read_job_file(id, id_len, "receipt.json", 12u,
                                              JEV_JOBS_DRIVER_SPOOL_LIMIT,
                                              &receipt, &receipt_len, &e2);
    char *ready = NULL;
    size_t ready_len = 0u;
    bool ready_ok = jev_store_read_job_file(id, id_len, "ready", 5u,
                                            JEV_JOBS_DRIVER_MARKER_LIMIT,
                                            &ready, &ready_len, &e3);
    jev_err_free(&e1);
    jev_err_free(&e2);
    jev_err_free(&e3);

    jev_jobs_probe_t probe = jev_jobs_classify(
        id, id_len,
        meta_ok, meta, meta_len,
        receipt_ok, receipt, receipt_len,
        ready_ok, ready, ready_len,
        sessions);
    free(meta);
    free(receipt);
    free(ready);

    if (probe.kind == JEV_JOBS_PROBE_SKIP) {
        jev_jobs_probe_free(&probe);
        return false;
    }
    if (probe.kind == JEV_JOBS_PROBE_KNOWN) {
        *out_entry = probe.entry;
        memset(&probe.entry, 0, sizeof(probe.entry));
        jev_jobs_probe_free(&probe);
        return true;
    }

    /* JEV_JOBS_PROBE_LEASE */
    bool alive = false;
    jev_err_t lease_err;
    jev_err_init(&lease_err);
    bool probed = jev_store_probe_lease(id, id_len, &alive, &lease_err);
    jev_err_free(&lease_err);
    if (!probed) {
        jev_jobs_probe_free(&probe);
        return false;
    }
    if (alive) {
        *out_entry = jev_jobs_unsettled(id, id_len, probe.lease_meta, probe.lease_meta_len,
                                        "running", 7u, "", 0u);
        jev_jobs_probe_free(&probe);
        return true;
    }

    char *again = NULL;
    size_t again_len = 0u;
    jev_err_t again_err;
    jev_err_init(&again_err);
    bool again_ok = jev_store_read_job_file(id, id_len, "receipt.json", 12u,
                                            JEV_JOBS_DRIVER_SPOOL_LIMIT,
                                            &again, &again_len, &again_err);
    jev_err_free(&again_err);

    bool has_entry = jev_jobs_dead(id, id_len, probe.lease_meta, probe.lease_meta_len,
                                   again_ok, again, again_len, out_entry);
    free(again);
    jev_jobs_probe_free(&probe);
    return has_entry;
}

void jev_jobs_inspect_all(const char *const *ids, const size_t *id_lens, size_t count,
                          bool sessions,
                          jev_jobs_entry_t **out_entries, size_t *out_count) {
    if (out_entries) *out_entries = NULL;
    if (out_count) *out_count = 0u;
    if (!out_entries || !out_count || !ids || count == 0u) {
        return;
    }

    jev_jobs_entry_t *arr = (jev_jobs_entry_t *)jev_xcalloc(count, sizeof(jev_jobs_entry_t));
    size_t used = 0u;
    for (size_t i = 0u; i < count; i += 1u) {
        const char *id = ids[i] ? ids[i] : "";
        size_t id_len = id_lens ? id_lens[i] : strlen(id);
        jev_jobs_entry_t entry;
        if (jev_jobs_inspect_one(id, id_len, sessions, &entry)) {
            arr[used] = entry;
            used += 1u;
        }
    }
    if (used == 0u) {
        free(arr);
        return;
    }
    *out_entries = arr;
    *out_count = used;
}

void jev_jobs_entries_free(jev_jobs_entry_t *entries, size_t count) {
    if (!entries) return;
    for (size_t i = 0u; i < count; i += 1u) {
        jev_jobs_entry_free(&entries[i]);
    }
    free(entries);
}

bool jev_jobs_list(jev_jobs_out_cb out_cb, void *out_ctx, jev_err_t *err) {
    jev_strvec_t ids;
    jev_strvec_init(&ids);
    bool truncated = false;
    if (!jev_store_list_ids(JEV_JOBS_DRIVER_MAX_JOBS, &ids, &truncated, err)) {
        jev_strvec_free(&ids);
        return false;
    }

    jev_jobs_entry_t *entries = NULL;
    size_t count = 0u;
    jev_jobs_inspect_all((const char *const *)ids.items, ids.lens, ids.len,
                         false, &entries, &count);
    jev_strvec_free(&ids);

    size_t json_len = 0u;
    char *json = jev_jobs_list_json(entries, count, truncated, &json_len);
    jev_jobs_entries_free(entries, count);

    if (out_cb) {
        out_cb(json, json_len, out_ctx);
    }
    free(json);
    return true;
}

static bool write_checked(const char *id, size_t id_len,
                          const char *text, size_t text_len,
                          jev_jobs_out_cb out_cb, void *out_ctx, jev_err_t *err) {
    if (jev_text_cp_length(text, text_len) > JEV_SPOOL_WRITE_MAX) {
        jev_err_set(err, 2, "write takes at most 1048576 characters");
        return false;
    }
    char *rec = NULL;
    size_t rec_len = 0u;
    if (!jev_spool_queue_write(id, id_len, text, text_len, false, &rec, &rec_len, err)) {
        return false;
    }
    if (out_cb) {
        out_cb(rec, rec_len, out_ctx);
    }
    free(rec);
    return true;
}

static bool write_stdin(const char *id, size_t id_len,
                        jev_jobs_out_cb out_cb, void *out_ctx, jev_err_t *err) {
    const size_t max_bytes = (JEV_SPOOL_WRITE_MAX * 4u) + 1u;
    jev_buf_t raw;
    jev_buf_init(&raw);
    uint8_t chunk[65536];

    while (raw.len < max_bytes) {
        size_t rem = max_bytes - raw.len;
        size_t want = rem < sizeof(chunk) ? rem : sizeof(chunk);
#if defined(_WIN32)
        HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
        if (h == NULL || h == INVALID_HANDLE_VALUE) {
            break;
        }
        DWORD got = 0;
        if (!ReadFile(h, chunk, (DWORD)want, &got, NULL) || got == 0) {
            break;
        }
        jev_buf_append(&raw, chunk, (size_t)got);
#else
        ssize_t got = read(STDIN_FILENO, chunk, want);
        if (got < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (got == 0) {
            break;
        }
        jev_buf_append(&raw, chunk, (size_t)got);
#endif
    }

    jev_buf_t decoded;
    jev_buf_init(&decoded);
    bool ok = jev_codec_decode_utf8_with_limit(
        (const uint8_t *)jev_buf_cstr(&raw), raw.len,
        JEV_SPOOL_WRITE_MAX * 4u, &decoded, err);
    jev_buf_free(&raw);
    if (!ok) {
        jev_buf_free(&decoded);
        return false;
    }

    ok = write_checked(id, id_len, jev_buf_cstr(&decoded), decoded.len, out_cb, out_ctx, err);
    jev_buf_free(&decoded);
    return ok;
}

static size_t arg_len_at(const char *const *args, const size_t *lens, size_t i) {
    if (!args || !args[i]) return 0u;
    return lens ? lens[i] : strlen(args[i]);
}

bool jev_jobs_command(const char *const *args, const size_t *arg_lens, size_t argc,
                      jev_jobs_out_cb out_cb, void *out_ctx, jev_err_t *err) {
    const char *verb_ptr = (argc > 0u && args && args[0]) ? args[0] : "";
    size_t verb_len = (argc > 0u && args && args[0]) ? arg_len_at(args, arg_lens, 0u) : 0u;
    jev_str_t verb = jev_str_make(verb_ptr, verb_len);

    if (jev_str_eq_c(verb, "start") && argc >= 3u) {
        return start_checked(args[1], arg_len_at(args, arg_lens, 1u),
                             "", 0u, "", 0u, "batch", 5u,
                             args + 2u, arg_lens ? (arg_lens + 2u) : NULL, argc - 2u,
                             out_cb, out_ctx, err);
    }
    if (jev_str_eq_c(verb, "__start") && argc >= 6u) {
        return start_checked(args[1], arg_len_at(args, arg_lens, 1u),
                             args[2], arg_len_at(args, arg_lens, 2u),
                             args[3], arg_len_at(args, arg_lens, 3u),
                             args[4], arg_len_at(args, arg_lens, 4u),
                             args + 5u, arg_lens ? (arg_lens + 5u) : NULL, argc - 5u,
                             out_cb, out_ctx, err);
    }
    if (jev_str_eq_c(verb, "__job-worker") && argc >= 6u) {
        uint64_t limit = UINT64_C(0);
        if (!within(args[2], arg_len_at(args, arg_lens, 2u),
                    JEV_PROC_JOB_TIMEOUT_MAX_MS, &limit, err)) {
            return false;
        }
        return worker_run(args[1], arg_len_at(args, arg_lens, 1u),
                          args[3], arg_len_at(args, arg_lens, 3u),
                          args[4], arg_len_at(args, arg_lens, 4u),
                          args + 5u, arg_lens ? (arg_lens + 5u) : NULL, argc - 5u,
                          limit, err);
    }
    if (jev_str_eq_c(verb, "status") && argc == 2u) {
        if (!jev_store_attempt(true, err)) {
            return false;
        }
        const char *id = args[1];
        size_t id_len = arg_len_at(args, arg_lens, 1u);
        char *text = NULL;
        size_t text_len = 0u;
        if (!jev_jobs_status_read(id, id_len, &text, &text_len, err)) {
            return false;
        }
        if (text_len == 0u) {
            free(text);
            return show_running(id, id_len, out_cb, out_ctx, err);
        }
        if (out_cb) {
            out_cb(text, text_len, out_ctx);
        }
        free(text);
        return true;
    }
    if (jev_str_eq_c(verb, "wait") && argc == 3u) {
        uint64_t limit = UINT64_C(0);
        if (!within(args[2], arg_len_at(args, arg_lens, 2u),
                    JEV_DRIVER_MAX_TIMEOUT, &limit, err)) {
            return false;
        }
        if (!jev_store_attempt(true, err)) {
            return false;
        }
        return wait_for((limit + UINT64_C(24)) / UINT64_C(25),
                        args[1], arg_len_at(args, arg_lens, 1u),
                        out_cb, out_ctx, err);
    }
    if (jev_str_eq_c(verb, "stop") && argc == 2u) {
        if (!jev_store_attempt(true, err)) {
            return false;
        }
        const char *id = args[1];
        size_t id_len = arg_len_at(args, arg_lens, 1u);
        char *text = NULL;
        size_t text_len = 0u;
        if (!jev_jobs_status_read(id, id_len, &text, &text_len, err)) {
            return false;
        }
        if (text_len > 0u) {
            if (out_cb) {
                out_cb(text, text_len, out_ctx);
            }
            free(text);
            return true;
        }
        free(text);
        if (!jev_store_put(id, id_len, "stop", 4u, "stop", 4u, err)) {
            return false;
        }
        return wait_for(UINT64_C(80), id, id_len, out_cb, out_ctx, err);
    }
    if (jev_str_eq_c(verb, "events") && argc == 2u) {
        if (!jev_store_attempt(false, err)) {
            return false;
        }
        return events_cmd(args[1], arg_len_at(args, arg_lens, 1u), 0u, out_cb, out_ctx, err);
    }
    if (jev_str_eq_c(verb, "events") && argc == 3u) {
        if (!jev_store_attempt(false, err)) {
            return false;
        }
        uint32_t after = 0u;
        if (!parse_cursor(args[2], arg_len_at(args, arg_lens, 2u), &after, err)) {
            return false;
        }
        return events_cmd(args[1], arg_len_at(args, arg_lens, 1u), after, out_cb, out_ctx, err);
    }
    if (jev_str_eq_c(verb, "events") && argc == 4u) {
        uint64_t limit = UINT64_C(0);
        if (!within(args[3], arg_len_at(args, arg_lens, 3u), UINT64_C(300000), &limit, err)) {
            return false;
        }
        uint32_t after = 0u;
        if (!parse_cursor(args[2], arg_len_at(args, arg_lens, 2u), &after, err)) {
            return false;
        }
        if (!jev_store_attempt(false, err)) {
            return false;
        }
        return events_wait(args[1], arg_len_at(args, arg_lens, 1u), after, limit,
                           out_cb, out_ctx, err);
    }
    if (jev_str_eq_c(verb, "follow") && (argc == 3u || argc == 4u)) {
        uint64_t limit = UINT64_C(0);
        if (!within(args[1], arg_len_at(args, arg_lens, 1u),
                    JEV_DRIVER_MAX_TIMEOUT, &limit, err)) {
            return false;
        }
        uint32_t after = 0u;
        if (argc == 4u) {
            if (!parse_cursor(args[3], arg_len_at(args, arg_lens, 3u), &after, err)) {
                return false;
            }
        }
        if (!jev_store_attempt(false, err)) {
            return false;
        }
        return follow_cmd(args[2], arg_len_at(args, arg_lens, 2u), after, limit,
                          out_cb, out_ctx, err);
    }
    if (jev_str_eq_c(verb, "list") && argc == 1u) {
        if (!jev_store_attempt(false, err)) {
            return false;
        }
        return jev_jobs_list(out_cb, out_ctx, err);
    }
    if (jev_str_eq_c(verb, "write") && argc == 3u) {
        jev_str_t a2 = jev_str_make(args[2], arg_len_at(args, arg_lens, 2u));
        if (jev_str_eq_c(a2, "--stdin")) {
            return write_stdin(args[1], arg_len_at(args, arg_lens, 1u), out_cb, out_ctx, err);
        }
    }
    if (jev_str_eq_c(verb, "write") && argc >= 3u) {
        jev_str_t a2 = jev_str_make(args[2], arg_len_at(args, arg_lens, 2u));
        if (jev_str_eq_c(a2, "--")) {
            jev_buf_t joined;
            jev_buf_init(&joined);
            for (size_t i = 3u; i < argc; i += 1u) {
                if (i > 3u) {
                    jev_buf_push(&joined, ' ');
                }
                jev_buf_append(&joined, args[i] ? args[i] : "",
                               arg_len_at(args, arg_lens, i));
            }
            bool ok = write_checked(args[1], arg_len_at(args, arg_lens, 1u),
                                    jev_buf_cstr(&joined), joined.len,
                                    out_cb, out_ctx, err);
            jev_buf_free(&joined);
            return ok;
        }
    }
    if (jev_str_eq_c(verb, "close-input") && argc == 2u) {
        char *rec = NULL;
        size_t rec_len = 0u;
        if (!jev_spool_queue_write(args[1], arg_len_at(args, arg_lens, 1u),
                                   "", 0u, true, &rec, &rec_len, err)) {
            return false;
        }
        if (out_cb) {
            out_cb(rec, rec_len, out_ctx);
        }
        free(rec);
        return true;
    }
    if (jev_str_eq_c(verb, "read")) {
        jev_jobs_read_plan_t plan;
        memset(&plan, 0, sizeof(plan));
        if (!jev_jobs_read_plan(argc > 1u ? (args + 1u) : NULL,
                                (argc > 1u && arg_lens) ? (arg_lens + 1u) : NULL,
                                argc > 1u ? (argc - 1u) : 0u,
                                &plan, err)) {
            return false;
        }
        char *rec = NULL;
        size_t rec_len = 0u;
        bool ok = jev_spool_read(plan.id, plan.id_len, plan.stream, plan.stream_len,
                                 plan.offset, plan.max_bytes, plan.wait_ms,
                                 plan.base64, &rec, &rec_len, err);
        jev_jobs_read_plan_free(&plan);
        if (!ok) {
            return false;
        }
        if (out_cb) {
            out_cb(rec, rec_len, out_ctx);
        }
        free(rec);
        return true;
    }

    jev_err_set(err, 2, JEV_JOBS_USAGE);
    return false;
}

static void worker_stdout_cb(const char *line, size_t len, void *ctx) {
    (void)ctx;
    if (line && len > 0u) {
        (void)fwrite(line, 1u, len, stdout);
    }
    (void)fputc('\n', stdout);
}

int32_t jev_jobs_worker_main(const char *const *args, const size_t *arg_lens, size_t argc) {
    jev_proc_install_signal_scope();
    jev_err_t err;
    jev_err_init(&err);
    if (jev_jobs_command(args, arg_lens, argc, worker_stdout_cb, NULL, &err)) {
        jev_err_free(&err);
        return 0;
    }
    jev_died_t d = jev_died_of(&err);
    jev_err_free(&err);
    if (d.stderr_text) {
        (void)fwrite(d.stderr_text, 1u, strlen(d.stderr_text), stderr);
    }
    int32_t code = d.exit_code;
    jev_died_free(&d);
    return code;
}
