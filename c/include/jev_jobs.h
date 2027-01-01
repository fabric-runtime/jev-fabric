#ifndef JEV_JOBS_H
#define JEV_JOBS_H

#include "jev_base.h"
#include "jev_jobs_core.h"
#include "jev_proc.h"
#include "jev_store.h"
#include "jev_streams.h"

/* =========================================================================
 * Durable Detached Jobs Driver (ISO C23)
 * Port of crates/jev-fabric/src/jobs.rs
 * All structs ordered largest-alignment-first for zero -Wpadded warnings.
 * ========================================================================= */

#define JEV_JOBS_DRIVER_SPOOL_LIMIT  ((size_t)1048576u)
#define JEV_JOBS_DRIVER_WINDOW       UINT64_C(2048)
#define JEV_JOBS_DRIVER_MARKER_LIMIT ((size_t)16u)
#define JEV_JOBS_DRIVER_MAX_JOBS     ((size_t)1024u)

typedef void (*jev_jobs_out_cb)(const char *line, size_t len, void *ctx);
typedef void (*jev_jobs_cancel_cb)(void *ctx);

/* Thread-safe doorbell used by supervisor/observer/feeder threads. */
typedef struct jev_bell jev_bell_t;

jev_bell_t *jev_bell_new(void);
void jev_bell_free(jev_bell_t *bell);
void jev_bell_ring(jev_bell_t *bell);
void jev_bell_clear(jev_bell_t *bell);
void jev_bell_rest(jev_bell_t *bell, bool has_ms, uint64_t ms);

/* Stream observation cursor over stdout/stderr spool files. */
typedef struct jev_jobs_cursor {
    jev_stream_decoder_t decoder;
    uint64_t offset;
    uint64_t ring_bytes;
    jev_fd_t file;
    bool rolling;
    uint8_t _pad[7];
} jev_jobs_cursor_t;

void jev_jobs_cursor_init(jev_jobs_cursor_t *c, jev_fd_t fd, uint64_t offset,
                          bool rolling, uint64_t ring_bytes);
void jev_jobs_cursor_free(jev_jobs_cursor_t *c);

bool jev_jobs_cursor_observe(jev_jobs_cursor_t *c, jev_jobs_ring_t *ring,
                             const char *stream, size_t stream_len,
                             uint64_t *out_count, jev_err_t *err);

/* Flushes decoder tail into ring, closes c->file, and frees decoder storage. */
void jev_jobs_cursor_close(jev_jobs_cursor_t *c, jev_jobs_ring_t *ring,
                           const char *stream, size_t stream_len);

/* Reference-counted shared worker coordination state (mirrors Arc<WorkerShared>). */
typedef struct jev_worker_shared jev_worker_shared_t;

jev_worker_shared_t *jev_worker_shared_new(const char *id, size_t id_len);
jev_worker_shared_t *jev_worker_shared_ref(jev_worker_shared_t *w);
void jev_worker_shared_unref(jev_worker_shared_t *w);
void jev_worker_shared_note_output(jev_worker_shared_t *w);
void jev_worker_shared_request_stop(jev_worker_shared_t *w);
void jev_worker_shared_set_failure(jev_worker_shared_t *w, const jev_err_t *err);
bool jev_worker_shared_record_result(jev_worker_shared_t *w,
                                     const char *meta, size_t meta_len,
                                     bool ok, const jev_proc_raw_t *raw,
                                     jev_err_t *err);

/* Observer loop shared by durable __job-worker and in-process serve session children.
 * Always closes/frees out_cur and err_cur before returning. */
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
                           jev_err_t *err);

/* Job status, inspection, listing, CLI command dispatch & worker entrypoint. */
bool jev_jobs_status_read(const char *id, size_t id_len,
                          char **out_text, size_t *out_len, jev_err_t *err);

bool jev_jobs_inspect_one(const char *id, size_t id_len, bool sessions,
                          jev_jobs_entry_t *out_entry);

void jev_jobs_inspect_all(const char *const *ids, const size_t *id_lens, size_t count,
                          bool sessions,
                          jev_jobs_entry_t **out_entries, size_t *out_count);

void jev_jobs_entries_free(jev_jobs_entry_t *entries, size_t count);

bool jev_jobs_list(jev_jobs_out_cb out_cb, void *out_ctx, jev_err_t *err);

bool jev_jobs_command(const char *const *args, const size_t *arg_lens, size_t argc,
                      jev_jobs_out_cb out_cb, void *out_ctx, jev_err_t *err);

int32_t jev_jobs_worker_main(const char *const *args, const size_t *arg_lens, size_t argc);

#endif /* JEV_JOBS_H */
