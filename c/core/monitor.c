#include "jev_monitor_core.h"
#include "jev_print.h"
#include "jev_text.h"
#include "jev_time_core.h"

#include <stdlib.h>
#include <string.h>

static bool bytes_contains(const char *haystack, size_t hlen, const char *needle, size_t nlen) {
    if (nlen == 0u) return true;
    if (!haystack || !needle || nlen > hlen) return false;
    size_t limit = hlen - nlen;
    for (size_t i = 0u; i <= limit; i++) {
        if (haystack[i] == needle[0] && memcmp(haystack + i, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

void jev_monitor_line_free(jev_monitor_line_t *l) {
    if (!l) return;
    free(l->text);
    l->text = NULL;
    l->text_len = 0u;
    l->clipped = false;
}

void jev_monitor_linevec_init(jev_monitor_linevec_t *v) {
    v->items = NULL;
    v->len = 0u;
    v->cap = 0u;
}

void jev_monitor_linevec_free(jev_monitor_linevec_t *v) {
    if (!v) return;
    for (size_t i = 0u; i < v->len; i++) {
        jev_monitor_line_free(&v->items[i]);
    }
    free(v->items);
    v->items = NULL;
    v->len = 0u;
    v->cap = 0u;
}

static void linevec_grow(jev_monitor_linevec_t *v) {
    if (v->len < v->cap) return;
    size_t next = v->cap > 0u ? v->cap * 2u : 8u;
    v->items = (jev_monitor_line_t *)jev_xrealloc(v->items, next * sizeof(jev_monitor_line_t));
    v->cap = next;
}

static void linevec_push_back(jev_monitor_linevec_t *v, jev_monitor_line_t line) {
    linevec_grow(v);
    v->items[v->len++] = line;
}

static void linevec_push_front(jev_monitor_linevec_t *v, jev_monitor_line_t line) {
    linevec_grow(v);
    if (v->len > 0u) {
        memmove(v->items + 1u, v->items, v->len * sizeof(jev_monitor_line_t));
    }
    v->items[0] = line;
    v->len++;
}

void jev_monitor_frame_init(jev_monitor_frame_t *f) {
    f->partial = NULL;
    f->partial_len = 0u;
    f->clipped = false;
    for (size_t i = 0u; i < sizeof(f->_pad); i++) {
        f->_pad[i] = 0u;
    }
}

void jev_monitor_frame_free(jev_monitor_frame_t *f) {
    if (!f) return;
    free(f->partial);
    f->partial = NULL;
    f->partial_len = 0u;
    f->clipped = false;
}

static jev_monitor_frame_t frame_clone(const jev_monitor_frame_t *f) {
    jev_monitor_frame_t copy;
    jev_monitor_frame_init(&copy);
    if (f && f->partial && f->partial_len > 0u) {
        copy.partial = jev_xstrndup(f->partial, f->partial_len);
        copy.partial_len = f->partial_len;
    }
    if (f) {
        copy.clipped = f->clipped;
    }
    return copy;
}

void jev_monitor_pending_init(jev_monitor_pending_t *p) {
    jev_monitor_linevec_init(&p->lines);
    p->omitted = 0u;
    p->clipped = 0u;
}

void jev_monitor_pending_free(jev_monitor_pending_t *p) {
    if (!p) return;
    jev_monitor_linevec_free(&p->lines);
    p->omitted = 0u;
    p->clipped = 0u;
}

void jev_monitor_channel_init(jev_monitor_channel_t *c) {
    jev_monitor_frame_init(&c->frame);
    jev_monitor_pending_init(&c->pending);
    c->previous = NULL;
    c->previous_len = 0u;
    c->emitted = 0u;
    c->batches = 0u;
    c->from = 0u;
    c->to = 0u;
}

void jev_monitor_channel_free(jev_monitor_channel_t *c) {
    if (!c) return;
    jev_monitor_frame_free(&c->frame);
    jev_monitor_pending_free(&c->pending);
    free(c->previous);
    c->previous = NULL;
    c->previous_len = 0u;
    c->emitted = 0u;
    c->batches = 0u;
    c->from = 0u;
    c->to = 0u;
}

void jev_monitor_model_init(jev_monitor_model_t *m) {
    jev_monitor_channel_init(&m->out);
    jev_monitor_channel_init(&m->err);
    m->losses = 0u;
    m->last = 0u;
    m->finished = false;
    m->_pad[0] = m->_pad[1] = m->_pad[2] = 0u;
}

void jev_monitor_model_free(jev_monitor_model_t *m) {
    if (!m) return;
    jev_monitor_channel_free(&m->out);
    jev_monitor_channel_free(&m->err);
    m->losses = 0u;
    m->last = 0u;
    m->finished = false;
}

void jev_monitor_reading_free(jev_monitor_reading_t *r) {
    if (!r) return;
    free(r->kind);
    r->kind = NULL;
    r->kind_len = 0u;
    jev_json_free(r->data);
    r->data = NULL;
    r->sequence = 0u;
}

jev_monitor_line_t jev_monitor_bounded(const char *text, size_t text_len, bool clipped,
                                       const char *addition, size_t addition_len, size_t max_cps) {
    jev_monitor_line_t out = { NULL, 0u, false, { 0u } };
    const char *tptr = text ? text : "";
    size_t tlen = text ? text_len : 0u;
    const char *aptr = addition ? addition : "";
    size_t alen = addition ? addition_len : 0u;

    if (clipped) {
        out.text = jev_xstrndup(tptr, tlen);
        out.text_len = tlen;
        out.clipped = true;
        return out;
    }

    size_t have = jev_text_cp_length(tptr, tlen);
    size_t add_cps = jev_text_cp_length(aptr, alen);
    if (have + add_cps <= max_cps) {
        jev_buf_t b;
        jev_buf_init_cap(&b, tlen + alen);
        jev_buf_append(&b, tptr, tlen);
        jev_buf_append(&b, aptr, alen);
        out.text = jev_buf_take(&b, &out.text_len);
        out.clipped = false;
    } else {
        size_t avail = max_cps > have ? (max_cps - have) : 0u;
        size_t take_bytes = jev_text_cp_take_bytes(aptr, alen, avail);
        jev_buf_t b;
        jev_buf_init_cap(&b, tlen + take_bytes);
        jev_buf_append(&b, tptr, tlen);
        jev_buf_append(&b, aptr, take_bytes);
        out.text = jev_buf_take(&b, &out.text_len);
        out.clipped = true;
    }
    return out;
}

void jev_monitor_frame_chunk(const jev_monitor_frame_t *frame, const char *text, size_t text_len,
                             bool loss, size_t max_cps,
                             jev_monitor_frame_t *out_frame, jev_monitor_linevec_t *out_lines) {
    jev_monitor_frame_t current;
    if (loss || !frame) {
        jev_monitor_frame_init(&current);
    } else {
        current = frame_clone(frame);
    }
    jev_monitor_linevec_init(out_lines);
    jev_monitor_frame_init(out_frame);

    const char *src = text ? text : "";
    size_t slen = text ? text_len : 0u;
    size_t seg_start = 0u;

    for (size_t i = 0u; i <= slen; i++) {
        if (i == slen || src[i] == '\n') {
            const char *part = src + seg_start;
            size_t part_len = i - seg_start;
            jev_monitor_line_t line = jev_monitor_bounded(
                current.partial ? current.partial : "",
                current.partial_len,
                current.clipped,
                part,
                part_len,
                max_cps);
            jev_monitor_frame_free(&current);
            if (i == slen) {
                out_frame->partial = line.text;
                out_frame->partial_len = line.text_len;
                out_frame->clipped = line.clipped;
                return;
            }
            linevec_push_back(out_lines, line);
            jev_monitor_frame_init(&current);
            seg_start = i + 1u;
        }
    }
}

void jev_monitor_line_json_into(jev_buf_t *out, const jev_monitor_line_t *l) {
    jev_buf_append_c(out, "{\"text\":");
    jev_print_quote_into(out, l->text ? l->text : "", l->text_len);
    jev_buf_append_c(out, ",\"clipped\":");
    jev_buf_append_c(out, jev_print_bool(l->clipped));
    jev_buf_push(out, '}');
}

char *jev_monitor_line_json(const jev_monitor_line_t *l, size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_monitor_line_json_into(&b, l);
    return jev_buf_take(&b, out_len);
}

void jev_monitor_batch_json_into(jev_buf_t *out, const char *stream, size_t stream_len,
                                 uint32_t from, uint32_t to, size_t omitted, size_t clipped,
                                 const jev_monitor_line_t *lines, size_t line_count) {
    jev_buf_append_c(out, "{\"type\":\"monitor.batch\",\"stream\":");
    jev_print_quote_into(out, stream ? stream : "", stream_len);
    jev_buf_append_c(out, ",\"first\":");
    jev_buf_append_u64(out, (uint64_t)from);
    jev_buf_append_c(out, ",\"last\":");
    jev_buf_append_u64(out, (uint64_t)to);
    jev_buf_append_c(out, ",\"omitted\":");
    jev_buf_append_u64(out, (uint64_t)omitted);
    jev_buf_append_c(out, ",\"clipped\":");
    jev_buf_append_u64(out, (uint64_t)clipped);
    jev_buf_append_c(out, ",\"lines\":[");
    for (size_t i = 0u; i < line_count; i++) {
        if (i > 0u) jev_buf_push(out, ',');
        jev_monitor_line_json_into(out, &lines[i]);
    }
    jev_buf_append_c(out, "]}");
}

char *jev_monitor_batch_json(const char *stream, size_t stream_len,
                             uint32_t from, uint32_t to, size_t omitted, size_t clipped,
                             const jev_monitor_line_t *lines, size_t line_count,
                             size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_monitor_batch_json_into(&b, stream, stream_len, from, to, omitted, clipped, lines, line_count);
    return jev_buf_take(&b, out_len);
}

void jev_monitor_loss_json_into(jev_buf_t *out, const char *stream, size_t stream_len,
                                const char *reason, size_t reason_len, uint64_t count) {
    jev_buf_append_c(out, "{\"type\":\"monitor.loss\",\"stream\":");
    jev_print_quote_into(out, stream ? stream : "", stream_len);
    jev_buf_append_c(out, ",\"reason\":");
    jev_print_quote_into(out, reason ? reason : "", reason_len);
    jev_buf_append_c(out, ",\"count\":");
    jev_buf_append_u64(out, count);
    jev_buf_push(out, '}');
}

char *jev_monitor_loss_json(const char *stream, size_t stream_len,
                            const char *reason, size_t reason_len, uint64_t count,
                            size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_monitor_loss_json_into(&b, stream, stream_len, reason, reason_len, count);
    return jev_buf_take(&b, out_len);
}

void jev_monitor_end_json_into(jev_buf_t *out, const char *reason, size_t reason_len,
                               bool terminal, size_t lines, size_t batches,
                               size_t losses, uint64_t elapsed_ms) {
    jev_buf_append_c(out, "{\"type\":\"monitor.end\",\"reason\":");
    jev_print_quote_into(out, reason ? reason : "", reason_len);
    jev_buf_append_c(out, ",\"terminal\":");
    jev_buf_append_c(out, jev_print_bool(terminal));
    jev_buf_append_c(out, ",\"lines\":");
    jev_buf_append_u64(out, (uint64_t)lines);
    jev_buf_append_c(out, ",\"batches\":");
    jev_buf_append_u64(out, (uint64_t)batches);
    jev_buf_append_c(out, ",\"losses\":");
    jev_buf_append_u64(out, (uint64_t)losses);
    jev_buf_append_c(out, ",\"elapsedMs\":");
    jev_buf_append_u64(out, elapsed_ms);
    jev_buf_append_c(out, ",\"outputLimitReached\":");
    jev_buf_append_c(out, jev_print_bool(lines >= JEV_MONITOR_TOTAL_MAX));
    jev_buf_append_c(out, ",\"note\":\"matched lines are observations, not semantic completion\"}");
}

char *jev_monitor_end_json(const char *reason, size_t reason_len,
                           bool terminal, size_t lines, size_t batches,
                           size_t losses, uint64_t elapsed_ms, size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_monitor_end_json_into(&b, reason, reason_len, terminal, lines, batches, losses, elapsed_ms);
    return jev_buf_take(&b, out_len);
}

bool jev_monitor_limited_match(const char *text, size_t text_len,
                               const char *literal, size_t literal_len,
                               const char *previous, size_t previous_len,
                               bool allowed, char **out, size_t *out_len) {
    if (!allowed) return false;
    jev_str_t trimmed = jev_text_trim(text ? text : "", text ? text_len : 0u);
    if (trimmed.len == 0u) return false;
    if (!bytes_contains(trimmed.ptr, trimmed.len, literal ? literal : "", literal ? literal_len : 0u)) {
        return false;
    }
    jev_str_t prev = jev_str_make(previous ? previous : "", previous ? previous_len : 0u);
    if (jev_str_eq(trimmed, prev)) return false;
    if (out) {
        *out = jev_str_dup(trimmed);
    }
    if (out_len) {
        *out_len = trimmed.len;
    }
    return true;
}

void jev_monitor_flush(const char *stream, size_t stream_len,
                       jev_monitor_channel_t *c, jev_strvec_t *outs) {
    if (c->pending.lines.len == 0u) return;

    size_t n = c->pending.lines.len;
    jev_monitor_line_t *ordered = (jev_monitor_line_t *)jev_xmalloc(n * sizeof(jev_monitor_line_t));
    for (size_t i = 0u; i < n; i++) {
        ordered[i] = c->pending.lines.items[n - 1u - i];
    }

    size_t rec_len = 0u;
    char *rec = jev_monitor_batch_json(
        stream, stream_len,
        c->from, c->to,
        c->pending.omitted, c->pending.clipped,
        ordered, n, &rec_len);
    free(ordered);

    jev_monitor_pending_free(&c->pending);
    jev_monitor_pending_init(&c->pending);
    c->from = 0u;
    c->to = 0u;
    c->batches += 1u;
    jev_strvec_push_take(outs, rec, rec_len);
}

void jev_monitor_push(const char *stream, size_t stream_len,
                      jev_monitor_channel_t *c, jev_monitor_line_t line,
                      uint32_t sequence, const char *literal, size_t literal_len,
                      size_t batch, jev_strvec_t *outs) {
    char *kept = NULL;
    size_t kept_len = 0u;
    bool matched = jev_monitor_limited_match(
        line.text, line.text_len,
        literal, literal_len,
        c->previous, c->previous_len,
        c->emitted < JEV_MONITOR_TOTAL_MAX,
        &kept, &kept_len);
    bool was_clipped = line.clipped;
    jev_monitor_line_free(&line);
    if (!matched) {
        return;
    }

    jev_monitor_line_t stored = { NULL, 0u, was_clipped, { 0u } };
    stored.text = jev_xstrndup(kept, kept_len);
    stored.text_len = kept_len;
    linevec_push_front(&c->pending.lines, stored);

    if (was_clipped) {
        c->pending.clipped += 1u;
    }
    free(c->previous);
    c->previous = kept;
    c->previous_len = kept_len;

    if (c->from == 0u) {
        c->from = sequence;
    }
    c->to = sequence;
    c->emitted += 1u;

    if (c->pending.lines.len >= batch) {
        jev_monitor_flush(stream, stream_len, c, outs);
    }
}

void jev_monitor_feed(const char *stream, size_t stream_len,
                      jev_monitor_channel_t *c, const char *text, size_t text_len,
                      uint32_t sequence, const char *literal, size_t literal_len,
                      size_t batch, bool loss, jev_strvec_t *outs) {
    jev_monitor_frame_t next_frame;
    jev_monitor_linevec_t lines;
    jev_monitor_frame_chunk(&c->frame, text, text_len, loss, JEV_MONITOR_LINE_MAX, &next_frame, &lines);
    jev_monitor_frame_free(&c->frame);
    c->frame = next_frame;

    for (size_t i = 0u; i < lines.len; i++) {
        jev_monitor_line_t l = lines.items[i];
        lines.items[i].text = NULL;
        lines.items[i].text_len = 0u;
        jev_monitor_push(stream, stream_len, c, l, sequence, literal, literal_len, batch, outs);
    }
    jev_monitor_linevec_free(&lines);
}

static uint32_t number_field(const jev_json_t *record, const char *key) {
    const jev_json_t *f = jev_json_field(record, key);
    if (f && f->kind == JEV_JSON_NUM) {
        uint32_t v = 0u;
        if (jev_time_read_u32(f->u.s.ptr, f->u.s.len, &v)) {
            return v;
        }
    }
    return 0u;
}

static jev_str_t text_field(const jev_json_t *record, const char *key) {
    const jev_json_t *f = jev_json_field(record, key);
    jev_str_t s = jev_str_make("", 0u);
    if (f && jev_json_text(f, &s)) {
        return s;
    }
    return jev_str_make("", 0u);
}

bool jev_monitor_read_event(const char *line, size_t line_len, jev_monitor_reading_t *out) {
    jev_json_t *val = NULL;
    jev_err_t err;
    jev_err_init(&err);
    if (!jev_codec_read(line, line_len, &val, &err)) {
        jev_err_free(&err);
        return false;
    }
    uint32_t seq = number_field(val, "sequence");
    jev_str_t kind = text_field(val, "type");
    const jev_json_t *data_ref = jev_json_field(val, "data");
    jev_json_t *data_copy = data_ref ? jev_json_clone(data_ref) : jev_json_null();

    out->kind = jev_str_dup(kind);
    out->kind_len = kind.len;
    out->data = data_copy;
    out->sequence = seq;
    out->_pad[0] = out->_pad[1] = out->_pad[2] = out->_pad[3] = 0u;
    jev_json_free(val);
    return true;
}

static void output_channel(bool is_err, jev_monitor_model_t *m,
                           const char *text, size_t text_len,
                           uint32_t omitted, const char *literal, size_t literal_len,
                           size_t batch, jev_strvec_t *outs) {
    bool lossy = omitted != 0u;
    const char *stream = is_err ? "stderr" : "stdout";
    size_t stream_len = 6u;
    jev_monitor_channel_t *ch = is_err ? &m->err : &m->out;

    if (lossy) {
        m->losses += 1u;
        size_t l_len = 0u;
        char *l_rec = jev_monitor_loss_json(
            stream, stream_len, "omitted-bytes", 13u, (uint64_t)omitted, &l_len);
        jev_strvec_push_take(outs, l_rec, l_len);
    }
    jev_monitor_feed(stream, stream_len, ch, text, text_len, m->last, literal, literal_len, batch, lossy, outs);
}

static void dispatch_event(jev_monitor_model_t *m, jev_str_t kind, const jev_json_t *data,
                           const char *literal, size_t literal_len,
                           size_t batch, jev_strvec_t *outs) {
    if (jev_str_eq_c(kind, "process.output")) {
        jev_str_t stream = text_field(data, "stream");
        jev_str_t text = text_field(data, "text");
        uint32_t omitted = number_field(data, "omittedBytes");
        if (jev_str_eq_c(stream, "stderr")) {
            output_channel(true, m, text.ptr, text.len, omitted, literal, literal_len, batch, outs);
        } else if (jev_str_eq_c(stream, "stdout")) {
            output_channel(false, m, text.ptr, text.len, omitted, literal, literal_len, batch, outs);
        }
    } else if (jev_str_eq_c(kind, "job.finished")) {
        m->finished = true;
    } else if (jev_str_eq_c(kind, "process.spool_limit")) {
        jev_str_t stream = text_field(data, "stream");
        m->losses += 1u;
        size_t l_len = 0u;
        char *l_rec = jev_monitor_loss_json(
            stream.ptr, stream.len, "spool-limit", 11u, UINT64_C(0), &l_len);
        jev_strvec_push_take(outs, l_rec, l_len);
    }
}

void jev_monitor_consume_line(const char *line, size_t line_len,
                              jev_monitor_model_t *m, const char *literal, size_t literal_len,
                              size_t batch, jev_strvec_t *outs) {
    if (!line || line_len == 0u) return;

    jev_monitor_reading_t r;
    if (!jev_monitor_read_event(line, line_len, &r)) {
        m->losses += 1u;
        size_t l_len = 0u;
        char *l_rec = jev_monitor_loss_json("*", 1u, "invalid-event", 13u, UINT64_C(0), &l_len);
        jev_strvec_push_take(outs, l_rec, l_len);
        return;
    }

    if (r.sequence <= m->last) {
        jev_monitor_reading_free(&r);
        return;
    }

    uint32_t expected = m->last + 1u;
    bool gap = r.sequence > expected;
    m->last = r.sequence;
    if (gap) {
        jev_monitor_frame_free(&m->out.frame);
        jev_monitor_frame_init(&m->out.frame);
        jev_monitor_frame_free(&m->err.frame);
        jev_monitor_frame_init(&m->err.frame);
        m->losses += 1u;
        size_t l_len = 0u;
        char *l_rec = jev_monitor_loss_json(
            "*", 1u, "replay-eviction", 15u, (uint64_t)(r.sequence - expected), &l_len);
        jev_strvec_push_take(outs, l_rec, l_len);
    }

    dispatch_event(m, jev_str_make(r.kind, r.kind_len), r.data, literal, literal_len, batch, outs);
    jev_monitor_reading_free(&r);
}

void jev_monitor_consume(const char *const *lines, const size_t *lens, size_t count,
                         jev_monitor_model_t *m, const char *literal, size_t literal_len,
                         size_t batch, jev_strvec_t *outs) {
    if (!lines) return;
    for (size_t i = 0u; i < count; i++) {
        const char *l = lines[i];
        size_t llen = lens ? lens[i] : (l ? strlen(l) : 0u);
        jev_monitor_consume_line(l, llen, m, literal, literal_len, batch, outs);
    }
}

static void drain_channel(const char *stream, size_t stream_len,
                          jev_monitor_channel_t *c, const char *literal, size_t literal_len,
                          size_t batch, bool terminal, jev_strvec_t *outs) {
    jev_monitor_frame_t frame = c->frame;
    jev_monitor_frame_init(&c->frame);

    if (terminal && frame.partial && frame.partial_len > 0u) {
        uint32_t to = c->to;
        jev_monitor_line_t line = { frame.partial, frame.partial_len, frame.clipped, { 0u } };
        jev_monitor_push(stream, stream_len, c, line, to, literal, literal_len, batch, outs);
        jev_monitor_flush(stream, stream_len, c, outs);
    } else {
        jev_monitor_frame_free(&frame);
        jev_monitor_flush(stream, stream_len, c, outs);
    }
}

void jev_monitor_drain(jev_monitor_model_t *m, const char *literal, size_t literal_len,
                       bool terminal, jev_strvec_t *outs) {
    drain_channel("stdout", 6u, &m->out, literal, literal_len, JEV_MONITOR_BATCH_MAX, terminal, outs);
    drain_channel("stderr", 6u, &m->err, literal, literal_len, JEV_MONITOR_BATCH_MAX, terminal, outs);
}

jev_monitor_summary_t jev_monitor_summarize(const jev_monitor_model_t *m) {
    jev_monitor_summary_t s;
    s.lines = m->out.emitted + m->err.emitted;
    s.batches = m->out.batches + m->err.batches;
    s.finished = m->finished;
    for (size_t i = 0u; i < sizeof(s._pad); i++) {
        s._pad[i] = 0u;
    }
    return s;
}

bool jev_monitor_validate(const char *ms, size_t ms_len,
                          const char *literal, size_t literal_len, uint32_t *out_ms) {
    uint32_t raw = 0u;
    if (!jev_time_read_u32(ms, ms_len, &raw)) return false;
    if (raw < 1u || raw > JEV_MONITOR_DURATION_MAX) return false;
    if (!literal || literal_len == 0u) return false;
    if (jev_text_cp_length(literal, literal_len) > JEV_MONITOR_LITERAL_MAX) return false;
    if (out_ms) *out_ms = raw;
    return true;
}

uint32_t jev_monitor_fuel(uint32_t duration) {
    return duration / 25u + 64u;
}

const char *jev_monitor_stop_reason_str(jev_monitor_stop_reason_t reason) {
    switch (reason) {
        case JEV_MONITOR_STOP_FINISHED:     return "finished";
        case JEV_MONITOR_STOP_OUTPUT_LIMIT: return "output-limit";
        case JEV_MONITOR_STOP_DEADLINE:     return "deadline";
    }
    return "deadline";
}

jev_monitor_decision_t jev_monitor_decide(const jev_monitor_summary_t *s,
                                          const char *receipt, size_t receipt_len,
                                          uint64_t elapsed_ms, uint64_t duration_ms) {
    jev_monitor_decision_t d = { JEV_MONITOR_STOP_FINISHED, false, false, { 0u, 0u } };
    if (s->finished || (receipt && receipt_len > 0u)) {
        d.should_stop = true;
        d.reason = JEV_MONITOR_STOP_FINISHED;
        d.terminal = true;
    } else if (s->lines >= JEV_MONITOR_TOTAL_MAX) {
        d.should_stop = true;
        d.reason = JEV_MONITOR_STOP_OUTPUT_LIMIT;
        d.terminal = false;
    } else if (elapsed_ms >= duration_ms) {
        d.should_stop = true;
        d.reason = JEV_MONITOR_STOP_DEADLINE;
        d.terminal = false;
    }
    return d;
}
