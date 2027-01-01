#ifndef JEV_STREAMS_H
#define JEV_STREAMS_H

#include "jev_base.h"

/* =========================================================================
 * Incremental Replacement-Decoding UTF-8 (port of crates/jev-core/src/streams.rs)
 * ========================================================================= */

#define JEV_STREAMS_REPLACEMENT UINT32_C(0xFFFD)

typedef struct jev_stream_decoder {
    jev_buf_t text;
    uint32_t code;
    uint32_t minimum;
    uint8_t need;
    uint8_t _pad[7];
} jev_stream_decoder_t;

bool jev_streams_scalar(uint32_t code);

void jev_stream_decoder_init(jev_stream_decoder_t *d);
void jev_stream_decoder_free(jev_stream_decoder_t *d);
void jev_stream_decoder_step(jev_stream_decoder_t *d, uint8_t b);
void jev_stream_decoder_feed(jev_stream_decoder_t *d, const uint8_t *bytes, size_t len);
char *jev_stream_decoder_take(jev_stream_decoder_t *d, size_t *out_len);
char *jev_stream_decoder_finish(jev_stream_decoder_t *d, size_t *out_len);

void jev_streams_text_into(jev_buf_t *out, const uint8_t *bytes, size_t len);
char *jev_streams_text(const uint8_t *bytes, size_t len, size_t *out_len);

#endif /* JEV_STREAMS_H */
