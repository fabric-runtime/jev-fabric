#ifndef JEV_SPOOL_H
#define JEV_SPOOL_H

#include "jev_base.h"
#include "jev_spool_core.h"
#include "jev_store.h"

/* =========================================================================
 * Spool Stream Read & Interactive Queue Write Driver (ISO C23)
 * Port of crates/jev-fabric/src/spool.rs
 * All structs ordered largest-alignment-first for zero -Wpadded warnings.
 * ========================================================================= */

typedef struct jev_spool_status {
    char *state;
    size_t state_len;
    bool terminal;
    uint8_t _pad[7];
} jev_spool_status_t;

void jev_spool_status_free(jev_spool_status_t *s);

/* Low-level positional & rolling-ring byte reads. */
bool jev_spool_read_at(jev_fd_t fd, uint64_t offset, size_t length,
                       uint8_t **out_bytes, size_t *out_len, jev_err_t *err);

bool jev_spool_head_of(jev_fd_t fd, jev_spool_head_t *out, jev_err_t *err);

bool jev_spool_ring_bytes(jev_fd_t fd, uint64_t start, uint64_t length,
                          uint8_t **out_bytes, size_t *out_len, jev_err_t *err);

bool jev_spool_ring_bytes_in(jev_fd_t fd, uint64_t start, uint64_t length, uint64_t ring,
                             uint8_t **out_bytes, size_t *out_len, jev_err_t *err);

/* Job stream status, bounded long-poll read, and interactive pipe queue write. */
bool jev_spool_status(const char *id, size_t id_len,
                      jev_spool_status_t *out, jev_err_t *err);

bool jev_spool_read(const char *id, size_t id_len,
                    const char *stream, size_t stream_len,
                    uint64_t offset, uint64_t max_bytes, uint64_t wait_ms,
                    bool encoded,
                    char **out_json, size_t *out_len, jev_err_t *err);

bool jev_spool_queue_write(const char *dir, size_t dir_len,
                           const char *text, size_t text_len,
                           bool close_after,
                           char **out_json, size_t *out_len, jev_err_t *err);

#endif /* JEV_SPOOL_H */
