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

#include "jev_spool.h"
#include "jev_jobs_core.h"
#include "jev_sys.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Spool Stream Read & Interactive Queue Write Driver (ISO C23)
 * Port of crates/jev-fabric/src/spool.rs
 * ========================================================================= */

typedef struct spool_seen {
    uint8_t *bytes;
    size_t bytes_len;
    uint64_t start;
    uint64_t omitted;
    bool ended;
    uint8_t _pad[7];
} spool_seen_t;

void jev_spool_status_free(jev_spool_status_t *s) {
    if (!s) return;
    free(s->state);
    s->state = NULL;
    s->state_len = 0u;
    s->terminal = false;
}

bool jev_spool_read_at(jev_fd_t fd, uint64_t offset, size_t length,
                       uint8_t **out_bytes, size_t *out_len, jev_err_t *err) {
    if (out_bytes) *out_bytes = NULL;
    if (out_len) *out_len = 0u;
    if (!out_bytes || !out_len) {
        jev_err_set(err, 22, "native file operation failed");
        return false;
    }
    if (length == 0u) {
        return true;
    }
    uint8_t *buf = (uint8_t *)jev_xmalloc(length);
    size_t got = 0u;
    if (!jev_fd_read_at(fd, offset, buf, length, &got, err)) {
        free(buf);
        return false;
    }
    if (got == 0u) {
        free(buf);
        *out_bytes = NULL;
        *out_len = 0u;
        return true;
    }
    *out_bytes = buf;
    *out_len = got;
    return true;
}

bool jev_spool_head_of(jev_fd_t fd, jev_spool_head_t *out, jev_err_t *err) {
    if (!out) {
        jev_err_set(err, 22, "native file operation failed");
        return false;
    }
    uint8_t raw[16];
    memset(raw, 0, sizeof(raw));
    size_t got = 0u;
    if (!jev_fd_read_at(fd, UINT64_C(0), raw, (size_t)JEV_SPOOL_HEAD_SIZE, &got, err)) {
        return false;
    }
    *out = jev_spool_head(raw, got);
    return true;
}

bool jev_spool_ring_bytes_in(jev_fd_t fd, uint64_t start, uint64_t length, uint64_t ring,
                             uint8_t **out_bytes, size_t *out_len, jev_err_t *err) {
    if (out_bytes) *out_bytes = NULL;
    if (out_len) *out_len = 0u;
    if (!out_bytes || !out_len) {
        jev_err_set(err, 22, "native file operation failed");
        return false;
    }
    if (length == UINT64_C(0)) {
        return true;
    }
    size_t alloc_len = (size_t)length;
    uint8_t *buf = (uint8_t *)jev_xmalloc(alloc_len);
    size_t used = 0u;
    jev_spool_slices_t slices = jev_spool_slices_in(start, length, ring);
    for (size_t i = 0u; i < slices.count; i += 1u) {
        size_t want = (size_t)slices.items[i].length;
        if (want == 0u) {
            continue;
        }
        size_t got = 0u;
        if (!jev_fd_read_at(fd, slices.items[i].at, buf + used, want, &got, err)) {
            free(buf);
            return false;
        }
        used += got;
    }
    if (used == 0u) {
        free(buf);
        *out_bytes = NULL;
        *out_len = 0u;
        return true;
    }
    *out_bytes = buf;
    *out_len = used;
    return true;
}

bool jev_spool_ring_bytes(jev_fd_t fd, uint64_t start, uint64_t length,
                          uint8_t **out_bytes, size_t *out_len, jev_err_t *err) {
    return jev_spool_ring_bytes_in(fd, start, length, JEV_SPOOL_RING, out_bytes, out_len, err);
}

static bool rolling_look(jev_fd_t fd, uint64_t offset, uint64_t max_bytes, uint64_t ring,
                         spool_seen_t *out, jev_err_t *err) {
    memset(out, 0, sizeof(*out));
    jev_spool_head_t first;
    if (!jev_spool_head_of(fd, &first, err)) {
        return false;
    }
    jev_spool_span_t span = jev_spool_span(
        jev_spool_oldest_in(first.count, ring), first.count, offset, max_bytes);

    uint8_t *bytes = NULL;
    size_t bytes_len = 0u;
    if (!jev_spool_ring_bytes_in(fd, span.start, span.length, ring, &bytes, &bytes_len, err)) {
        return false;
    }
    jev_spool_head_t after;
    if (!jev_spool_head_of(fd, &after, err)) {
        free(bytes);
        return false;
    }
    uint64_t length = (uint64_t)bytes_len;
    uint64_t lost = jev_spool_overwritten_in(span.start, length, after.count, ring);
    size_t lost_sz = lost < (uint64_t)bytes_len ? (size_t)lost : bytes_len;
    if (lost_sz > 0u) {
        size_t rem = bytes_len - lost_sz;
        if (rem > 0u) {
            memmove(bytes, bytes + lost_sz, rem);
        }
        bytes_len = rem;
    }
    out->start = span.start + lost;
    out->omitted = span.omitted + lost;
    out->bytes = bytes;
    out->bytes_len = bytes_len;
    out->ended = jev_spool_ended(after.closed, span.start + length, after.count);
    return true;
}

static bool plain_look(jev_fd_t fd, uint64_t offset, uint64_t max_bytes, bool finished,
                       spool_seen_t *out, jev_err_t *err) {
    memset(out, 0, sizeof(*out));
    uint64_t file_len = 0u;
    if (!jev_fd_size(fd, &file_len, err)) {
        return false;
    }
    uint64_t count = file_len < JEV_SPOOL_RING ? file_len : JEV_SPOOL_RING;
    jev_spool_span_t span = jev_spool_span(UINT64_C(0), count, offset, max_bytes);

    uint8_t *bytes = NULL;
    size_t bytes_len = 0u;
    if (span.length > UINT64_C(0)) {
        if (!jev_spool_read_at(fd, span.start, (size_t)span.length, &bytes, &bytes_len, err)) {
            return false;
        }
    }
    uint64_t end_pos = span.start + (uint64_t)bytes_len;
    out->start = span.start;
    out->omitted = UINT64_C(0);
    out->bytes = bytes;
    out->bytes_len = bytes_len;
    out->ended = jev_spool_ended(finished, end_pos, count);
    return true;
}

bool jev_spool_status(const char *id, size_t id_len,
                      jev_spool_status_t *out, jev_err_t *err) {
    if (!out) {
        jev_err_set(err, 22, "native private job operation failed");
        return false;
    }
    memset(out, 0, sizeof(*out));

    char *receipt = NULL;
    size_t receipt_len = 0u;
    if (!jev_store_read_job_file(id, id_len, "receipt.json", 12u,
                                 JEV_JOBS_SPOOL_LIMIT, &receipt, &receipt_len, err)) {
        return false;
    }
    if (receipt_len > 0u) {
        size_t state_len = 0u;
        char *state = jev_jobs_receipt_state(receipt, receipt_len, &state_len);
        free(receipt);
        out->state = state;
        out->state_len = state_len;
        out->terminal = true;
        return true;
    }
    free(receipt);

    char *ready = NULL;
    size_t ready_len = 0u;
    if (!jev_store_read_job_file(id, id_len, "ready", 5u, 16u, &ready, &ready_len, err)) {
        return false;
    }
    if (ready_len == 0u) {
        free(ready);
        out->state = jev_xstrndup("starting", 8u);
        out->state_len = 8u;
        out->terminal = false;
        return true;
    }
    free(ready);

    bool alive = false;
    if (!jev_store_probe_lease(id, id_len, &alive, err)) {
        return false;
    }
    if (alive) {
        out->state = jev_xstrndup("running", 7u);
        out->state_len = 7u;
        out->terminal = false;
    } else {
        out->state = jev_xstrndup("failed", 6u);
        out->state_len = 6u;
        out->terminal = true;
    }
    return true;
}

static bool open_stream(const char *id, size_t id_len,
                        const char *stream, size_t stream_len,
                        jev_fd_t *out_fd, bool *out_rolling, jev_err_t *err) {
    *out_fd = JEV_INVALID_FD;
    *out_rolling = false;

    jev_buf_t name;
    jev_buf_init(&name);
    jev_buf_append(&name, stream ? stream : "", stream ? stream_len : 0u);
    jev_buf_append_c(&name, ".ring");

    jev_err_t tmp_err;
    jev_err_init(&tmp_err);
    if (jev_store_open_spool(id, id_len, jev_buf_cstr(&name), name.len, false, out_fd, &tmp_err)) {
        jev_err_free(&tmp_err);
        jev_buf_free(&name);
        *out_rolling = true;
        return true;
    }
    jev_err_free(&tmp_err);

    jev_buf_clear(&name);
    jev_buf_append(&name, stream ? stream : "", stream ? stream_len : 0u);
    jev_buf_append_c(&name, ".bin");

    jev_err_init(&tmp_err);
    if (jev_store_open_spool(id, id_len, jev_buf_cstr(&name), name.len, false, out_fd, &tmp_err)) {
        jev_err_free(&tmp_err);
        jev_buf_free(&name);
        *out_rolling = false;
        return true;
    }
    jev_err_free(&tmp_err);
    jev_buf_free(&name);

    jev_err_set(err, 22, "job has no output to read yet");
    return false;
}

bool jev_spool_read(const char *id, size_t id_len,
                    const char *stream, size_t stream_len,
                    uint64_t offset, uint64_t max_bytes, uint64_t wait_ms,
                    bool encoded,
                    char **out_json, size_t *out_len, jev_err_t *err) {
    if (out_json) *out_json = NULL;
    if (out_len) *out_len = 0u;
    if (!out_json) {
        jev_err_set(err, 22, "native private job operation failed");
        return false;
    }
    if (!jev_store_attempt(false, err)) {
        return false;
    }

    char *meta = NULL;
    size_t meta_len = 0u;
    if (!jev_store_read_job_file(id, id_len, "meta.json", 9u,
                                 JEV_JOBS_META_LIMIT, &meta, &meta_len, err)) {
        return false;
    }

    size_t public_id_len = 0u;
    char *public_id = jev_jobs_public_id(id, id_len, meta, meta_len, &public_id_len);
    uint64_t ring_limit = jev_jobs_meta_spool_limit(meta, meta_len);
    free(meta);

    jev_fd_t fd = JEV_INVALID_FD;
    bool rolling = false;
    if (!open_stream(id, id_len, stream, stream_len, &fd, &rolling, err)) {
        free(public_id);
        return false;
    }

    uint64_t started = jev_sys_now_ms();
    uint64_t fuel = (wait_ms <= UINT64_MAX - UINT64_C(2))
        ? (wait_ms + UINT64_C(2))
        : UINT64_MAX;
    spool_seen_t answer;
    memset(&answer, 0, sizeof(answer));

    for (;;) {
        bool finished = false;
        if (!rolling) {
            jev_spool_status_t st;
            jev_err_t st_err;
            jev_err_init(&st_err);
            if (jev_spool_status(id, id_len, &st, &st_err)) {
                finished = st.terminal;
                jev_spool_status_free(&st);
            }
            jev_err_free(&st_err);
        }

        spool_seen_t look;
        bool ok = rolling
            ? rolling_look(fd, offset, max_bytes, ring_limit, &look, err)
            : plain_look(fd, offset, max_bytes, finished, &look, err);
        if (!ok) {
            jev_fd_close(fd);
            free(public_id);
            return false;
        }

        size_t kept_len = jev_spool_kept_len(look.bytes, look.bytes_len, look.ended);
        uint64_t now = jev_sys_now_ms();
        uint64_t elapsed = now >= started ? (now - started) : UINT64_C(0);
        if (jev_spool_answer_now(elapsed >= wait_ms || fuel == UINT64_C(0),
                                 kept_len > 0u, look.ended)) {
            look.bytes_len = kept_len;
            answer = look;
            break;
        }
        free(look.bytes);
        fuel -= UINT64_C(1);
        jev_sys_sleep_ms(jev_spool_interval(elapsed));
    }

    jev_fd_close(fd);

    jev_spool_status_t stated;
    if (!jev_spool_status(id, id_len, &stated, err)) {
        free(answer.bytes);
        free(public_id);
        return false;
    }

    bool eof = answer.ended || (stated.terminal && answer.bytes_len == 0u);
    jev_spool_read_record_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.id = public_id;
    rec.id_len = public_id_len;
    rec.stream = stream;
    rec.stream_len = stream_len;
    rec.bytes = answer.bytes;
    rec.bytes_len = answer.bytes_len;
    rec.state = stated.state;
    rec.state_len = stated.state_len;
    rec.start = answer.start;
    rec.omitted = answer.omitted;
    rec.eof = eof;

    *out_json = jev_spool_record(&rec, encoded, out_len);
    jev_spool_status_free(&stated);
    free(answer.bytes);
    free(public_id);
    return true;
}

bool jev_spool_queue_write(const char *dir, size_t dir_len,
                           const char *text, size_t text_len,
                           bool close_after,
                           char **out_json, size_t *out_len, jev_err_t *err) {
    if (out_json) *out_json = NULL;
    if (out_len) *out_len = 0u;
    if (!out_json) {
        jev_err_set(err, 22, "native private job operation failed");
        return false;
    }
    if (!jev_store_attempt(true, err)) {
        return false;
    }

    char *meta = NULL;
    size_t meta_len = 0u;
    if (!jev_store_read_job_file(dir, dir_len, "meta.json", 9u,
                                 JEV_JOBS_META_LIMIT, &meta, &meta_len, err)) {
        return false;
    }

    if (!jev_jobs_meta_interactive(meta, meta_len)) {
        free(meta);
        jev_err_set(err, 22, "job was not started with --input pipe");
        return false;
    }

    jev_spool_status_t stated;
    if (!jev_spool_status(dir, dir_len, &stated, err)) {
        free(meta);
        return false;
    }

    size_t id_len = 0u;
    char *id = jev_jobs_public_id(dir, dir_len, meta, meta_len, &id_len);
    free(meta);

    if (stated.terminal) {
        jev_spool_status_free(&stated);
        if (close_after) {
            *out_json = jev_jobs_write_json(id, id_len, 0u, true, out_len);
            free(id);
            return true;
        }
        free(id);
        jev_err_set(err, 1, "job has finished");
        return false;
    }
    jev_spool_status_free(&stated);

    jev_err_t enq_err;
    jev_err_init(&enq_err);
    size_t queued = 0u;
    if (jev_store_enqueue(dir, dir_len, text, text_len, close_after,
                          JEV_JOBS_QUEUE_MAX, &queued, &enq_err)) {
        jev_err_free(&enq_err);
        *out_json = jev_jobs_write_json(id, id_len, close_after ? 0u : text_len,
                                        close_after, out_len);
        free(id);
        return true;
    }

#if defined(_WIN32)
    const int32_t k_epipe = 32;
    const int32_t k_enospc = 28;
#else
    const int32_t k_epipe = (int32_t)EPIPE;
    const int32_t k_enospc = (int32_t)ENOSPC;
#endif

    if (enq_err.code == k_epipe) {
        jev_err_free(&enq_err);
        if (close_after) {
            *out_json = jev_jobs_write_json(id, id_len, 0u, true, out_len);
            free(id);
            return true;
        }
        free(id);
        jev_err_set(err, 1, "job input is closed");
        return false;
    }
    if (enq_err.code == k_enospc) {
        jev_err_free(&enq_err);
        free(id);
        jev_err_set(err, 1,
                    "job input queue is full: 1 MiB is waiting for the child to read it");
        return false;
    }
    free(id);
    if (err) {
        jev_err_move(err, &enq_err);
    } else {
        jev_err_free(&enq_err);
    }
    return false;
}
