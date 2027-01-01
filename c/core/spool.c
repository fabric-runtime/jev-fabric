#include "jev_spool_core.h"
#include "jev_print.h"
#include "jev_streams.h"

#include <stdlib.h>

uint64_t jev_spool_minus(uint64_t a, uint64_t b) {
    return a > b ? (a - b) : UINT64_C(0);
}

jev_spool_head_t jev_spool_head(const uint8_t *bytes, size_t len) {
    jev_spool_head_t h = { 0u, false, { 0u } };
    if (!bytes || len < 16u) {
        return h;
    }
    uint64_t count =
        ((uint64_t)bytes[0]) |
        ((uint64_t)bytes[1] << 8u) |
        ((uint64_t)bytes[2] << 16u) |
        ((uint64_t)bytes[3] << 24u) |
        ((uint64_t)bytes[4] << 32u) |
        ((uint64_t)bytes[5] << 40u) |
        ((uint64_t)bytes[6] << 48u) |
        ((uint64_t)bytes[7] << 56u);
    h.count = count;
    h.closed = (bytes[8] & 1u) != 0u;
    return h;
}

uint64_t jev_spool_from(uint64_t offset, uint64_t oldest) {
    return offset > oldest ? offset : oldest;
}

uint64_t jev_spool_oldest_in(uint64_t count, uint64_t ring) {
    return jev_spool_minus(count, ring);
}

uint64_t jev_spool_oldest(uint64_t count) {
    return jev_spool_oldest_in(count, JEV_SPOOL_RING);
}

jev_spool_span_t jev_spool_span(uint64_t retained, uint64_t count, uint64_t offset, uint64_t max_bytes) {
    uint64_t start = jev_spool_from(offset, retained);
    uint64_t avail = jev_spool_minus(count, start);
    uint64_t length = max_bytes < avail ? max_bytes : avail;
    jev_spool_span_t sp;
    sp.start = start;
    sp.length = length;
    sp.omitted = jev_spool_minus(start, offset);
    return sp;
}

jev_spool_slices_t jev_spool_slices_in(uint64_t start, uint64_t length, uint64_t ring) {
    jev_spool_slices_t out = { { { 0u, 0u }, { 0u, 0u } }, 0u };
    if (ring == 0u) {
        out.items[0].at = JEV_SPOOL_HEAD_SIZE;
        out.items[0].length = 0u;
        out.count = 1u;
        return out;
    }
    uint64_t at = start % ring;
    uint64_t rem = jev_spool_minus(ring, at);
    uint64_t first = length < rem ? length : rem;
    uint64_t second = jev_spool_minus(length, first);
    out.items[0].at = at + JEV_SPOOL_HEAD_SIZE;
    out.items[0].length = first;
    if (second == 0u) {
        out.count = 1u;
    } else {
        out.items[1].at = JEV_SPOOL_HEAD_SIZE;
        out.items[1].length = second;
        out.count = 2u;
    }
    return out;
}

jev_spool_slices_t jev_spool_slices(uint64_t start, uint64_t length) {
    return jev_spool_slices_in(start, length, JEV_SPOOL_RING);
}

uint64_t jev_spool_overwritten_in(uint64_t start, uint64_t length, uint64_t after, uint64_t ring) {
    uint64_t lost = jev_spool_minus(jev_spool_oldest_in(after, ring), start);
    return length < lost ? length : lost;
}

uint64_t jev_spool_overwritten(uint64_t start, uint64_t length, uint64_t after) {
    return jev_spool_overwritten_in(start, length, after, JEV_SPOOL_RING);
}

static bool is_continuation(uint8_t b) {
    return b >= 128u && b < 192u;
}

static size_t announced(uint8_t b) {
    if (b < 192u) {
        return 0u;
    }
    if (b < 224u) {
        return 2u;
    }
    if (b < 240u) {
        return 3u;
    }
    if (b < 248u) {
        return 4u;
    }
    return 0u;
}

size_t jev_spool_held(const uint8_t *bytes, size_t len) {
    if (!bytes) return 0u;
    size_t continued = 0u;
    size_t i = len;
    size_t fuel = 4u;
    while (fuel > 0u && i > 0u) {
        i -= 1u;
        fuel -= 1u;
        uint8_t b = bytes[i];
        if (!is_continuation(b)) {
            size_t needed = announced(b);
            return needed > continued + 1u ? (continued + 1u) : 0u;
        }
        continued += 1u;
    }
    return 0u;
}

size_t jev_spool_kept_len(const uint8_t *bytes, size_t len, bool ended) {
    if (ended) {
        return len;
    }
    size_t h = jev_spool_held(bytes, len);
    return len > h ? (len - h) : 0u;
}

static const char B64_TABLE[65] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

void jev_spool_base64_encode_into(jev_buf_t *out, const uint8_t *bytes, size_t len) {
    if (len == 0u || !bytes) return;
    size_t groups = (len + 2u) / 3u;
    jev_buf_reserve(out, groups * 4u);
    size_t i = 0u;
    while (i < len) {
        uint32_t b0 = (uint32_t)bytes[i];
        uint32_t b1 = (i + 1u < len) ? (uint32_t)bytes[i + 1u] : 0u;
        uint32_t b2 = (i + 2u < len) ? (uint32_t)bytes[i + 2u] : 0u;
        uint32_t triple = (b0 << 16u) | (b1 << 8u) | b2;
        jev_buf_push(out, B64_TABLE[(triple >> 18u) & 0x3Fu]);
        jev_buf_push(out, B64_TABLE[(triple >> 12u) & 0x3Fu]);
        if (i + 1u < len) {
            jev_buf_push(out, B64_TABLE[(triple >> 6u) & 0x3Fu]);
        } else {
            jev_buf_push(out, '=');
        }
        if (i + 2u < len) {
            jev_buf_push(out, B64_TABLE[triple & 0x3Fu]);
        } else {
            jev_buf_push(out, '=');
        }
        i += 3u;
    }
}

char *jev_spool_base64_encode(const uint8_t *bytes, size_t len, size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_spool_base64_encode_into(&b, bytes, len);
    return jev_buf_take(&b, out_len);
}

void jev_spool_payload_into(jev_buf_t *out, const uint8_t *bytes, size_t len, bool encoded) {
    if (encoded) {
        jev_buf_t b64;
        jev_buf_init(&b64);
        jev_spool_base64_encode_into(&b64, bytes, len);
        jev_buf_append_c(out, "\"data\":");
        jev_print_quote_into(out, jev_buf_cstr(&b64), b64.len);
        jev_buf_free(&b64);
    } else {
        size_t text_len = 0u;
        char *txt = jev_streams_text(bytes, len, &text_len);
        jev_buf_append_c(out, "\"text\":");
        jev_print_quote_into(out, txt, text_len);
        free(txt);
    }
}

char *jev_spool_payload(const uint8_t *bytes, size_t len, bool encoded, size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_spool_payload_into(&b, bytes, len, encoded);
    return jev_buf_take(&b, out_len);
}

void jev_spool_record_into(jev_buf_t *out, const jev_spool_read_record_t *r, bool encoded) {
    jev_buf_append_c(out, "{\"id\":");
    jev_print_quote_into(out, r->id ? r->id : "", r->id_len);
    jev_buf_append_c(out, ",\"stream\":");
    jev_print_quote_into(out, r->stream ? r->stream : "", r->stream_len);
    jev_buf_append_c(out, ",\"offset\":");
    jev_buf_append_u64(out, r->start);
    jev_buf_append_c(out, ",\"bytes\":");
    jev_buf_append_u64(out, (uint64_t)r->bytes_len);
    jev_buf_append_c(out, ",\"omittedBytes\":");
    jev_buf_append_u64(out, r->omitted);
    jev_buf_push(out, ',');
    jev_spool_payload_into(out, r->bytes, r->bytes_len, encoded);
    jev_buf_append_c(out, ",\"next\":");
    jev_buf_append_u64(out, r->start + (uint64_t)r->bytes_len);
    jev_buf_append_c(out, ",\"eof\":");
    jev_buf_append_c(out, jev_print_bool(r->eof));
    jev_buf_append_c(out, ",\"state\":");
    jev_print_quote_into(out, r->state ? r->state : "", r->state_len);
    jev_buf_push(out, '}');
}

char *jev_spool_record(const jev_spool_read_record_t *r, bool encoded, size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_spool_record_into(&b, r, encoded);
    return jev_buf_take(&b, out_len);
}

bool jev_spool_ended(bool finished, uint64_t next, uint64_t count) {
    return finished && next >= count;
}

bool jev_spool_answer_now(bool expired, bool returned, bool eof) {
    return expired || returned || eof;
}

uint64_t jev_spool_interval(uint64_t elapsed_ms) {
    if (elapsed_ms < UINT64_C(100)) {
        return UINT64_C(1);
    }
    if (elapsed_ms < UINT64_C(1000)) {
        return UINT64_C(5);
    }
    return UINT64_C(20);
}
