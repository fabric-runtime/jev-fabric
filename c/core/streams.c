#include "jev_streams.h"

static void push_replacement(jev_buf_t *out) {
    static const uint8_t rep[3] = { 0xEFu, 0xBFu, 0xBDu };
    jev_buf_append(out, rep, 3u);
}

static void push_utf8_scalar(jev_buf_t *out, uint32_t cp) {
    uint8_t buf[4];
    if (cp < 0x80u) {
        buf[0] = (uint8_t)cp;
        jev_buf_append(out, buf, 1u);
    } else if (cp < 0x800u) {
        buf[0] = (uint8_t)(0xC0u | (cp >> 6u));
        buf[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
        jev_buf_append(out, buf, 2u);
    } else if (cp < 0x10000u) {
        buf[0] = (uint8_t)(0xE0u | (cp >> 12u));
        buf[1] = (uint8_t)(0x80u | ((cp >> 6u) & 0x3Fu));
        buf[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
        jev_buf_append(out, buf, 3u);
    } else if (cp <= 0x10FFFFu) {
        buf[0] = (uint8_t)(0xF0u | (cp >> 18u));
        buf[1] = (uint8_t)(0x80u | ((cp >> 12u) & 0x3Fu));
        buf[2] = (uint8_t)(0x80u | ((cp >> 6u) & 0x3Fu));
        buf[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
        jev_buf_append(out, buf, 4u);
    } else {
        push_replacement(out);
    }
}

bool jev_streams_scalar(uint32_t code) {
    return code <= 0x10FFFFu && !(code >= 0xD800u && code <= 0xDFFFu);
}

void jev_stream_decoder_init(jev_stream_decoder_t *d) {
    jev_buf_init(&d->text);
    d->code = 0u;
    d->minimum = 0u;
    d->need = 0u;
    for (size_t i = 0u; i < sizeof(d->_pad); i++) {
        d->_pad[i] = 0u;
    }
}

void jev_stream_decoder_free(jev_stream_decoder_t *d) {
    if (!d) return;
    jev_buf_free(&d->text);
    d->code = 0u;
    d->minimum = 0u;
    d->need = 0u;
}

static void decoder_begin(jev_stream_decoder_t *d, uint8_t b) {
    if (b < 128u) {
        jev_buf_push(&d->text, (char)b);
    } else if (b >= 194u && b <= 244u) {
        if (b < 224u) {
            d->need = 1u;
            d->code = (uint32_t)(b % 32u);
            d->minimum = 128u;
        } else if (b < 240u) {
            d->need = 2u;
            d->code = (uint32_t)(b % 16u);
            d->minimum = 2048u;
        } else {
            d->need = 3u;
            d->code = (uint32_t)(b % 8u);
            d->minimum = 65536u;
        }
    } else {
        push_replacement(&d->text);
    }
}

void jev_stream_decoder_step(jev_stream_decoder_t *d, uint8_t b) {
    if (d->need == 0u) {
        decoder_begin(d, b);
    } else if (b < 128u || b > 191u) {
        d->need = 0u;
        d->code = 0u;
        d->minimum = 0u;
        push_replacement(&d->text);
        decoder_begin(d, b);
    } else {
        d->code = d->code * 64u + (uint32_t)(b - 128u);
        d->need -= 1u;
        if (d->need == 0u) {
            if (d->code >= d->minimum && jev_streams_scalar(d->code)) {
                push_utf8_scalar(&d->text, d->code);
            } else {
                push_replacement(&d->text);
            }
            d->code = 0u;
            d->minimum = 0u;
        }
    }
}

void jev_stream_decoder_feed(jev_stream_decoder_t *d, const uint8_t *bytes, size_t len) {
    if (!bytes) return;
    for (size_t i = 0u; i < len; i++) {
        jev_stream_decoder_step(d, bytes[i]);
    }
}

char *jev_stream_decoder_take(jev_stream_decoder_t *d, size_t *out_len) {
    return jev_buf_take(&d->text, out_len);
}

char *jev_stream_decoder_finish(jev_stream_decoder_t *d, size_t *out_len) {
    if (d->need != 0u) {
        push_replacement(&d->text);
        d->need = 0u;
        d->code = 0u;
        d->minimum = 0u;
    }
    return jev_buf_take(&d->text, out_len);
}

void jev_streams_text_into(jev_buf_t *out, const uint8_t *bytes, size_t len) {
    jev_stream_decoder_t d;
    jev_stream_decoder_init(&d);
    jev_stream_decoder_feed(&d, bytes, len);
    if (d.need != 0u) {
        push_replacement(&d.text);
        d.need = 0u;
    }
    if (d.text.len > 0u) {
        jev_buf_append(out, d.text.data, d.text.len);
    }
    jev_stream_decoder_free(&d);
}

char *jev_streams_text(const uint8_t *bytes, size_t len, size_t *out_len) {
    jev_stream_decoder_t d;
    jev_stream_decoder_init(&d);
    jev_stream_decoder_feed(&d, bytes, len);
    return jev_stream_decoder_finish(&d, out_len);
}
