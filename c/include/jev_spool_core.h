#ifndef JEV_SPOOL_CORE_H
#define JEV_SPOOL_CORE_H

#include "jev_base.h"

/* =========================================================================
 * Pure Spool Ring-Buffer & Read Policy (port of crates/jev-core/src/spool.rs)
 * ========================================================================= */

#define JEV_SPOOL_RING         UINT64_C(1048576)
#define JEV_SPOOL_RING_MAX     UINT64_C(16777216)
#define JEV_SPOOL_HEAD_SIZE    UINT64_C(16)
#define JEV_SPOOL_READ_DEFAULT UINT64_C(65536)
#define JEV_SPOOL_READ_MAX     UINT64_C(4194304)
#define JEV_SPOOL_WRITE_MAX    ((size_t)1048576u)

typedef struct jev_spool_head {
    uint64_t count;
    bool closed;
    uint8_t _pad[7];
} jev_spool_head_t;

typedef struct jev_spool_span {
    uint64_t start;
    uint64_t length;
    uint64_t omitted;
} jev_spool_span_t;

typedef struct jev_spool_slice {
    uint64_t at;
    uint64_t length;
} jev_spool_slice_t;

typedef struct jev_spool_slices {
    jev_spool_slice_t items[2];
    size_t count;
} jev_spool_slices_t;

typedef struct jev_spool_read_record {
    const char *id;
    size_t id_len;
    const char *stream;
    size_t stream_len;
    const uint8_t *bytes;
    size_t bytes_len;
    const char *state;
    size_t state_len;
    uint64_t start;
    uint64_t omitted;
    bool eof;
    uint8_t _pad[7];
} jev_spool_read_record_t;

uint64_t jev_spool_minus(uint64_t a, uint64_t b);
jev_spool_head_t jev_spool_head(const uint8_t *bytes, size_t len);
uint64_t jev_spool_from(uint64_t offset, uint64_t oldest);
uint64_t jev_spool_oldest_in(uint64_t count, uint64_t ring);
uint64_t jev_spool_oldest(uint64_t count);
jev_spool_span_t jev_spool_span(uint64_t retained, uint64_t count, uint64_t offset, uint64_t max_bytes);
jev_spool_slices_t jev_spool_slices_in(uint64_t start, uint64_t length, uint64_t ring);
jev_spool_slices_t jev_spool_slices(uint64_t start, uint64_t length);
uint64_t jev_spool_overwritten_in(uint64_t start, uint64_t length, uint64_t after, uint64_t ring);
uint64_t jev_spool_overwritten(uint64_t start, uint64_t length, uint64_t after);

size_t jev_spool_held(const uint8_t *bytes, size_t len);
size_t jev_spool_kept_len(const uint8_t *bytes, size_t len, bool ended);

void jev_spool_base64_encode_into(jev_buf_t *out, const uint8_t *bytes, size_t len);
char *jev_spool_base64_encode(const uint8_t *bytes, size_t len, size_t *out_len);

void jev_spool_payload_into(jev_buf_t *out, const uint8_t *bytes, size_t len, bool encoded);
char *jev_spool_payload(const uint8_t *bytes, size_t len, bool encoded, size_t *out_len);

void jev_spool_record_into(jev_buf_t *out, const jev_spool_read_record_t *r, bool encoded);
char *jev_spool_record(const jev_spool_read_record_t *r, bool encoded, size_t *out_len);

bool jev_spool_ended(bool finished, uint64_t next, uint64_t count);
bool jev_spool_answer_now(bool expired, bool returned, bool eof);
uint64_t jev_spool_interval(uint64_t elapsed_ms);

#endif /* JEV_SPOOL_CORE_H */
