#include "jev_jobs_core.h"
#include "jev_print.h"
#include "jev_spool_core.h"
#include "jev_text.h"
#include "jev_time_core.h"

#include <stdlib.h>
#include <string.h>

static const char READ_USAGE[] =
    "usage: read [--wait-ms N] [--base64] <id> <stdout|stderr> [offset] [max]";

bool jev_jobs_printable(uint32_t code) {
    return code >= 32u
        && code != 127u
        && (code < 128u || code > 159u)
        && code != 8232u
        && code != 8233u;
}

bool jev_jobs_label_checked(const char *text, size_t len,
                            char **out, size_t *out_len, jev_err_t *err) {
    if (!text) {
        jev_err_set(err, 2, JEV_JOBS_LABEL_ERROR);
        return false;
    }
    size_t count = 0u;
    size_t i = 0u;
    while (i < len) {
        uint32_t cp = 0u;
        size_t w = jev_text_utf8_next((const uint8_t *)text + i, len - i, &cp);
        if (w == 0u || !jev_jobs_printable(cp)) {
            jev_err_set(err, 2, JEV_JOBS_LABEL_ERROR);
            return false;
        }
        i += w;
        count += 1u;
    }
    if (count >= 1u && count <= JEV_JOBS_LABEL_MAX) {
        if (out) *out = jev_xstrndup(text, len);
        if (out_len) *out_len = len;
        return true;
    }
    jev_err_set(err, 2, JEV_JOBS_LABEL_ERROR);
    return false;
}

bool jev_jobs_optional_label(const char *text, size_t len,
                             char **out, size_t *out_len, jev_err_t *err) {
    if (!text || len == 0u) {
        if (out) *out = jev_xstrndup("", 0u);
        if (out_len) *out_len = 0u;
        return true;
    }
    return jev_jobs_label_checked(text, len, out, out_len, err);
}

void jev_jobs_label_field_into(jev_buf_t *out, const char *label, size_t len) {
    if (!label || len == 0u) return;
    jev_buf_append_c(out, ",\"label\":");
    jev_print_quote_into(out, label, len);
}

void jev_jobs_meta_with_spool_into(jev_buf_t *out,
                                   const char *label, size_t label_len,
                                   const char *started, size_t started_len,
                                   const char *lifetime, size_t lifetime_len,
                                   bool interactive, uint64_t spool_bytes) {
    jev_buf_append_c(out, "{\"schemaVersion\":1,\"startedAt\":");
    if (started && started_len > 0u) {
        jev_buf_append(out, started, started_len);
    }
    jev_jobs_label_field_into(out, label, label_len);
    jev_buf_append_c(out, ",\"lifetime\":");
    jev_print_quote_into(out, lifetime ? lifetime : "", lifetime ? lifetime_len : 0u);
    if (interactive) {
        jev_buf_append_c(out, ",\"input\":\"pipe\"");
    }
    if (spool_bytes != (uint64_t)JEV_JOBS_SPOOL_LIMIT) {
        jev_buf_append_c(out, ",\"spoolLimitBytes\":");
        jev_buf_append_u64(out, spool_bytes);
    }
    jev_buf_push(out, '}');
}

void jev_jobs_meta_into(jev_buf_t *out,
                        const char *label, size_t label_len,
                        const char *started, size_t started_len,
                        const char *lifetime, size_t lifetime_len,
                        bool interactive) {
    jev_jobs_meta_with_spool_into(
        out, label, label_len, started, started_len, lifetime, lifetime_len,
        interactive, (uint64_t)JEV_JOBS_SPOOL_LIMIT);
}

char *jev_jobs_meta(const char *label, size_t label_len,
                    const char *started, size_t started_len,
                    const char *lifetime, size_t lifetime_len,
                    bool interactive, size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_jobs_meta_into(&b, label, label_len, started, started_len, lifetime, lifetime_len, interactive);
    return jev_buf_take(&b, out_len);
}

char *jev_jobs_meta_with_spool(const char *label, size_t label_len,
                               const char *started, size_t started_len,
                               const char *lifetime, size_t lifetime_len,
                               bool interactive, uint64_t spool_bytes, size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_jobs_meta_with_spool_into(
        &b, label, label_len, started, started_len, lifetime, lifetime_len, interactive, spool_bytes);
    return jev_buf_take(&b, out_len);
}

jev_json_t *jev_jobs_document(const char *text, size_t len) {
    if (!text || len == 0u) return jev_json_null();
    jev_json_t *doc = NULL;
    jev_err_t err;
    jev_err_init(&err);
    if (!jev_codec_read(text, len, &doc, &err)) {
        jev_err_free(&err);
        return jev_json_null();
    }
    return doc;
}

static jev_str_t text_of(const jev_json_t *found) {
    jev_str_t s = jev_str_make("", 0u);
    if (found && jev_json_text(found, &s)) {
        return s;
    }
    return jev_str_make("", 0u);
}

static jev_str_t number_of(const jev_json_t *found) {
    if (found && found->kind == JEV_JSON_NUM) {
        return jev_str_make(found->u.s.ptr, found->u.s.len);
    }
    return jev_str_make("", 0u);
}

static jev_str_t state_of(const jev_json_t *found) {
    jev_str_t s = jev_str_make("", 0u);
    if (found && jev_json_text(found, &s)) {
        return s;
    }
    return jev_str_c("failed");
}

static jev_str_t exit_of(const jev_json_t *found) {
    if (found && found->kind == JEV_JSON_NUM) {
        return jev_str_make(found->u.s.ptr, found->u.s.len);
    }
    return jev_str_c("null");
}

uint64_t jev_jobs_meta_spool_limit(const char *m, size_t len) {
    jev_json_t *doc = jev_jobs_document(m, len);
    const jev_json_t *f = jev_json_field(doc, "spoolLimitBytes");
    uint64_t res = JEV_SPOOL_RING;
    if (f && f->kind == JEV_JSON_NUM) {
        uint64_t n = 0u;
        if (jev_time_read_nat(f->u.s.ptr, f->u.s.len, &n) &&
            n >= JEV_SPOOL_RING && n <= JEV_SPOOL_RING_MAX) {
            res = n;
        }
    }
    jev_json_free(doc);
    return res;
}

char *jev_jobs_meta_label(const char *m, size_t len, size_t *out_len) {
    jev_json_t *doc = jev_jobs_document(m, len);
    jev_str_t s = text_of(jev_json_field(doc, "label"));
    char *res = jev_str_dup(s);
    if (out_len) *out_len = s.len;
    jev_json_free(doc);
    return res;
}

const char *jev_jobs_meta_lifetime(const char *m, size_t len) {
    jev_json_t *doc = jev_jobs_document(m, len);
    jev_str_t s = text_of(jev_json_field(doc, "lifetime"));
    bool sess = jev_str_eq_c(s, "session");
    jev_json_free(doc);
    return sess ? "session" : "durable";
}

bool jev_jobs_is_session(const char *m, size_t len) {
    return strcmp(jev_jobs_meta_lifetime(m, len), "session") == 0;
}

bool jev_jobs_meta_interactive(const char *m, size_t len) {
    jev_json_t *doc = jev_jobs_document(m, len);
    jev_str_t s = text_of(jev_json_field(doc, "input"));
    bool pipe = jev_str_eq_c(s, "pipe");
    jev_json_free(doc);
    return pipe;
}

void jev_jobs_public_id_into(jev_buf_t *out, const char *id, size_t id_len,
                             const char *m, size_t m_len) {
    if (jev_jobs_is_session(m, m_len)) {
        jev_buf_append_c(out, "s-");
    }
    if (id && id_len > 0u) {
        jev_buf_append(out, id, id_len);
    }
}

char *jev_jobs_public_id(const char *id, size_t id_len,
                         const char *m, size_t m_len, size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_jobs_public_id_into(&b, id, id_len, m, m_len);
    return jev_buf_take(&b, out_len);
}

void jev_jobs_identity_into(jev_buf_t *out, const char *id, size_t id_len,
                            const char *m, size_t m_len) {
    jev_buf_t pub;
    jev_buf_init(&pub);
    jev_jobs_public_id_into(&pub, id, id_len, m, m_len);

    size_t lbl_len = 0u;
    char *lbl = jev_jobs_meta_label(m, m_len, &lbl_len);
    const char *life = jev_jobs_meta_lifetime(m, m_len);

    jev_buf_append_c(out, "\"id\":");
    jev_print_quote_into(out, jev_buf_cstr(&pub), pub.len);
    jev_jobs_label_field_into(out, lbl, lbl_len);
    jev_buf_append_c(out, ",\"lifetime\":");
    jev_print_quote_into(out, life, strlen(life));

    free(lbl);
    jev_buf_free(&pub);
}

void jev_jobs_with_id_into(jev_buf_t *out, const char *id, size_t id_len,
                           const char *m, size_t m_len,
                           const char *receipt, size_t receipt_len) {
    if (!receipt || receipt_len == 0u) {
        jev_buf_append_c(out, "{}");
        return;
    }
    uint32_t cp = 0u;
    size_t step = jev_text_utf8_next((const uint8_t *)receipt, receipt_len, &cp);
    if (step == 0u) step = 1u;

    jev_buf_push(out, '{');
    jev_jobs_identity_into(out, id, id_len, m, m_len);
    jev_buf_append_c(out, ",\"spoolLimitBytes\":");
    jev_buf_append_u64(out, jev_jobs_meta_spool_limit(m, m_len));
    jev_buf_push(out, ',');
    if (receipt_len > step) {
        jev_buf_append(out, receipt + step, receipt_len - step);
    }
}

char *jev_jobs_with_id(const char *id, size_t id_len,
                       const char *m, size_t m_len,
                       const char *receipt, size_t receipt_len, size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_jobs_with_id_into(&b, id, id_len, m, m_len, receipt, receipt_len);
    return jev_buf_take(&b, out_len);
}

char *jev_jobs_failed(const char *id, size_t id_len,
                      const char *m, size_t m_len,
                      const char *message, size_t message_len, size_t *out_len) {
    jev_buf_t inner;
    jev_buf_init(&inner);
    jev_buf_append_c(&inner, "{\"schemaVersion\":1,\"state\":\"failed\",\"exitCode\":null,\"error\":");
    jev_print_quote_into(&inner, message ? message : "", message ? message_len : 0u);
    jev_buf_push(&inner, '}');

    char *res = jev_jobs_with_id(id, id_len, m, m_len, jev_buf_cstr(&inner), inner.len, out_len);
    jev_buf_free(&inner);
    return res;
}

char *jev_jobs_running(const char *id, size_t id_len,
                       const char *m, size_t m_len, size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_buf_append_c(&b, "{\"schemaVersion\":1,");
    jev_jobs_identity_into(&b, id, id_len, m, m_len);
    jev_buf_append_c(&b, ",\"state\":\"running\",\"spoolLimitBytes\":");
    jev_buf_append_u64(&b, jev_jobs_meta_spool_limit(m, m_len));
    jev_buf_push(&b, '}');
    return jev_buf_take(&b, out_len);
}

char *jev_jobs_receipt_state(const char *receipt, size_t receipt_len, size_t *out_len) {
    jev_json_t *doc = jev_jobs_document(receipt, receipt_len);
    jev_str_t st = state_of(jev_json_field(doc, "state"));
    char *res = jev_str_dup(st);
    if (out_len) *out_len = st.len;
    jev_json_free(doc);
    return res;
}

/* ---- Listing & classification -------------------------------------------- */

void jev_jobs_entry_free(jev_jobs_entry_t *e) {
    if (!e) return;
    free(e->id);
    free(e->state);
    free(e->label);
    free(e->started);
    free(e->exit_code);
    memset(e, 0, sizeof(*e));
}

void jev_jobs_probe_free(jev_jobs_probe_t *p) {
    if (!p) return;
    jev_jobs_entry_free(&p->entry);
    free(p->lease_meta);
    p->lease_meta = NULL;
    p->lease_meta_len = 0u;
    p->kind = JEV_JOBS_PROBE_SKIP;
}

jev_jobs_entry_t jev_jobs_settled(const char *id, size_t id_len,
                                  const char *m, size_t m_len,
                                  const char *receipt, size_t receipt_len) {
    jev_jobs_entry_t e;
    memset(&e, 0, sizeof(e));
    jev_json_t *info = jev_jobs_document(m, m_len);
    jev_json_t *doc = jev_jobs_document(receipt, receipt_len);

    e.id = jev_jobs_public_id(id, id_len, m, m_len, &e.id_len);
    jev_str_t st = state_of(jev_json_field(doc, "state"));
    e.state = jev_str_dup(st);
    e.state_len = st.len;
    jev_str_t lbl = text_of(jev_json_field(info, "label"));
    e.label = jev_str_dup(lbl);
    e.label_len = lbl.len;
    jev_str_t started = number_of(jev_json_field(info, "startedAt"));
    e.started = jev_str_dup(started);
    e.started_len = started.len;
    jev_str_t ex = exit_of(jev_json_field(doc, "exitCode"));
    e.exit_code = jev_str_dup(ex);
    e.exit_code_len = ex.len;
    e.session = jev_jobs_is_session(m, m_len);

    jev_json_free(doc);
    jev_json_free(info);
    return e;
}

jev_jobs_entry_t jev_jobs_unsettled(const char *id, size_t id_len,
                                    const char *m, size_t m_len,
                                    const char *state, size_t state_len,
                                    const char *exit_code, size_t exit_code_len) {
    jev_jobs_entry_t e;
    memset(&e, 0, sizeof(e));
    jev_json_t *info = jev_jobs_document(m, m_len);

    e.id = jev_jobs_public_id(id, id_len, m, m_len, &e.id_len);
    e.state = jev_xstrndup(state ? state : "", state ? state_len : 0u);
    e.state_len = state ? state_len : 0u;
    jev_str_t lbl = text_of(jev_json_field(info, "label"));
    e.label = jev_str_dup(lbl);
    e.label_len = lbl.len;
    jev_str_t started = number_of(jev_json_field(info, "startedAt"));
    e.started = jev_str_dup(started);
    e.started_len = started.len;
    e.exit_code = jev_xstrndup(exit_code ? exit_code : "", exit_code ? exit_code_len : 0u);
    e.exit_code_len = exit_code ? exit_code_len : 0u;
    e.session = jev_jobs_is_session(m, m_len);

    jev_json_free(info);
    return e;
}

jev_jobs_probe_t jev_jobs_classify(const char *id, size_t id_len,
                                   bool m_ok, const char *m, size_t m_len,
                                   bool receipt_ok, const char *receipt, size_t receipt_len,
                                   bool ready_ok, const char *ready, size_t ready_len,
                                   bool sessions) {
    jev_jobs_probe_t p;
    memset(&p, 0, sizeof(p));
    p.kind = JEV_JOBS_PROBE_SKIP;

    if (!m_ok || !receipt_ok || !ready_ok) {
        return p;
    }
    size_t ml = m ? m_len : 0u;
    size_t rl = receipt ? receipt_len : 0u;
    size_t rdl = ready ? ready_len : 0u;
    bool empty = (ml == 0u && rl == 0u && rdl == 0u);
    if (empty || jev_jobs_is_session(m, ml) != sessions) {
        return p;
    }
    if (rl > 0u) {
        p.kind = JEV_JOBS_PROBE_KNOWN;
        p.entry = jev_jobs_settled(id, id_len, m, ml, receipt, rl);
    } else if (rdl == 0u) {
        p.kind = JEV_JOBS_PROBE_KNOWN;
        p.entry = jev_jobs_unsettled(id, id_len, m, ml, "starting", 8u, "", 0u);
    } else {
        p.kind = JEV_JOBS_PROBE_LEASE;
        p.lease_meta = jev_xstrndup(m ? m : "", ml);
        p.lease_meta_len = ml;
    }
    return p;
}

bool jev_jobs_dead(const char *id, size_t id_len,
                   const char *m, size_t m_len,
                   bool receipt_ok, const char *receipt, size_t receipt_len,
                   jev_jobs_entry_t *out) {
    if (!receipt_ok) return false;
    if (!receipt || receipt_len == 0u) {
        *out = jev_jobs_unsettled(id, id_len, m, m_len, "failed", 6u, "null", 4u);
    } else {
        *out = jev_jobs_settled(id, id_len, m, m_len, receipt, receipt_len);
    }
    return true;
}

uint64_t jev_jobs_started_at(const jev_jobs_entry_t *e) {
    uint64_t n = 0u;
    if (e && e->started && jev_time_read_nat(e->started, e->started_len, &n)) {
        return n;
    }
    return UINT64_C(0);
}

void jev_jobs_entry_json_into(jev_buf_t *out, const jev_jobs_entry_t *e) {
    jev_buf_append_c(out, "{\"id\":");
    jev_print_quote_into(out, e->id ? e->id : "", e->id_len);
    jev_buf_append_c(out, ",\"state\":");
    jev_print_quote_into(out, e->state ? e->state : "", e->state_len);
    jev_jobs_label_field_into(out, e->label, e->label_len);
    if (e->session) {
        jev_buf_append_c(out, ",\"lifetime\":\"session\"");
    }
    if (e->started && e->started_len > 0u) {
        jev_buf_append_c(out, ",\"startedAt\":");
        jev_buf_append(out, e->started, e->started_len);
    }
    if (e->exit_code && e->exit_code_len > 0u) {
        jev_buf_append_c(out, ",\"exitCode\":");
        jev_buf_append(out, e->exit_code, e->exit_code_len);
    }
    jev_buf_push(out, '}');
}

char *jev_jobs_entry_json(const jev_jobs_entry_t *e, size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_jobs_entry_json_into(&b, e);
    return jev_buf_take(&b, out_len);
}

typedef struct sort_key {
    uint64_t started;
    size_t index;
} sort_key_t;

static int cmp_sort_key_desc(const void *pa, const void *pb) {
    const sort_key_t *a = (const sort_key_t *)pa;
    const sort_key_t *b = (const sort_key_t *)pb;
    if (b->started > a->started) return 1;
    if (b->started < a->started) return -1;
    if (a->index < b->index) return -1;
    if (a->index > b->index) return 1;
    return 0;
}

void jev_jobs_list_json_into(jev_buf_t *out, const jev_jobs_entry_t *entries, size_t count,
                             bool truncated) {
    jev_buf_append_c(out, "{\"jobs\":[");
    if (entries && count > 0u) {
        sort_key_t *keys = (sort_key_t *)jev_xmalloc(count * sizeof(sort_key_t));
        for (size_t i = 0u; i < count; i++) {
            keys[i].started = jev_jobs_started_at(&entries[i]);
            keys[i].index = i;
        }
        qsort(keys, count, sizeof(sort_key_t), cmp_sort_key_desc);
        for (size_t i = 0u; i < count; i++) {
            if (i > 0u) jev_buf_push(out, ',');
            jev_jobs_entry_json_into(out, &entries[keys[i].index]);
        }
        free(keys);
    }
    jev_buf_append_c(out, "],\"truncated\":");
    jev_buf_append_c(out, jev_print_bool(truncated));
    jev_buf_push(out, '}');
}

char *jev_jobs_list_json(const jev_jobs_entry_t *entries, size_t count,
                         bool truncated, size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_jobs_list_json_into(&b, entries, count, truncated);
    return jev_buf_take(&b, out_len);
}

/* ---- Follow -------------------------------------------------------------- */

bool jev_jobs_sequence(const char *line, size_t len, uint32_t *out) {
    if (!line || len == 0u) return false;
    size_t head_len = len;
    const char *comma = (const char *)memchr(line, ',', len);
    if (comma) {
        head_len = (size_t)(comma - line);
    }
    size_t pos = 0u;
    for (size_t k = 0u; k < 12u; k++) {
        if (pos >= head_len) return false;
        uint32_t cp = 0u;
        size_t w = jev_text_utf8_next((const uint8_t *)line + pos, head_len - pos, &cp);
        if (w == 0u) return false;
        pos += w;
    }
    return jev_time_read_u32(line + pos, head_len - pos, out);
}

bool jev_jobs_pending_events(const char *const *lines, const size_t *lens, size_t count,
                             uint32_t after) {
    if (!lines) return false;
    for (size_t i = 0u; i < count; i++) {
        const char *l = lines[i];
        size_t llen = lens ? lens[i] : (l ? strlen(l) : 0u);
        uint32_t seq = 0u;
        if (jev_jobs_sequence(l, llen, &seq) && seq > after) {
            return true;
        }
    }
    return false;
}

void jev_jobs_loss_json_into(jev_buf_t *out, uint32_t after, uint32_t next) {
    jev_buf_append_c(out, "{\"type\":\"follow.loss\",\"after\":");
    jev_buf_append_u64(out, (uint64_t)after);
    jev_buf_append_c(out, ",\"next\":");
    jev_buf_append_u64(out, (uint64_t)next);
    jev_buf_push(out, '}');
}

char *jev_jobs_loss_json(uint32_t after, uint32_t next, size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_jobs_loss_json_into(&b, after, next);
    return jev_buf_take(&b, out_len);
}

void jev_jobs_end_json_into(jev_buf_t *out, const char *reason, size_t reason_len,
                            uint32_t next, const char *receipt, size_t receipt_len) {
    jev_buf_append_c(out, "{\"type\":\"follow.end\",\"reason\":");
    jev_print_quote_into(out, reason ? reason : "", reason ? reason_len : 0u);
    jev_buf_append_c(out, ",\"next\":");
    jev_buf_append_u64(out, (uint64_t)next);
    jev_buf_append_c(out, ",\"receipt\":");
    if (receipt && receipt_len > 0u) {
        jev_buf_append(out, receipt, receipt_len);
    }
    jev_buf_push(out, '}');
}

char *jev_jobs_end_json(const char *reason, size_t reason_len,
                        uint32_t next, const char *receipt, size_t receipt_len, size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_jobs_end_json_into(&b, reason, reason_len, next, receipt, receipt_len);
    return jev_buf_take(&b, out_len);
}

uint32_t jev_jobs_follow_line(const char *line, size_t len, uint32_t cursor, jev_strvec_t *outs) {
    uint32_t next = 0u;
    if (!jev_jobs_sequence(line, len, &next) || next <= cursor) {
        return cursor;
    }
    if (next > cursor + 1u) {
        size_t l_len = 0u;
        char *loss = jev_jobs_loss_json(cursor, next, &l_len);
        jev_strvec_push_take(outs, loss, l_len);
    }
    jev_strvec_push_n(outs, line, len);
    return next;
}

uint32_t jev_jobs_follow(const char *const *lines, const size_t *lens, size_t count,
                         uint32_t cursor, jev_strvec_t *outs) {
    if (!lines) return cursor;
    for (size_t i = 0u; i < count; i++) {
        const char *l = lines[i];
        size_t llen = lens ? lens[i] : (l ? strlen(l) : 0u);
        cursor = jev_jobs_follow_line(l, llen, cursor, outs);
    }
    return cursor;
}

uint64_t jev_jobs_follow_fuel(uint64_t duration) {
    return duration / UINT64_C(25) + UINT64_C(64);
}

const char *jev_jobs_follow_decision_str(jev_jobs_follow_decision_t d) {
    switch (d) {
        case JEV_JOBS_FOLLOW_CONTINUE: return "continue";
        case JEV_JOBS_FOLLOW_FINISHED: return "finished";
        case JEV_JOBS_FOLLOW_EXPIRED:  return "expired";
    }
    return "continue";
}

jev_jobs_follow_decision_t jev_jobs_follow_decision(bool finished, bool expired) {
    if (finished) return JEV_JOBS_FOLLOW_FINISHED;
    if (expired) return JEV_JOBS_FOLLOW_EXPIRED;
    return JEV_JOBS_FOLLOW_CONTINUE;
}

/* ---- Interactive input queue & read plan --------------------------------- */

bool jev_jobs_admit(bool closed, size_t total, size_t max_bytes) {
    return !closed && max_bytes >= total;
}

jev_jobs_queue_t jev_jobs_taken_bytes(const uint8_t *raw, size_t len) {
    jev_jobs_queue_t q = { NULL, 0u, false, { 0u } };
    if (!raw || len == 0u) {
        return q;
    }
    q.closed = (raw[0] == (uint8_t)'C');
    q.len = len - 1u;
    if (q.len > 0u) {
        q.bytes = (uint8_t *)jev_xmalloc(q.len);
        memcpy(q.bytes, raw + 1u, q.len);
    }
    return q;
}

void jev_jobs_queue_free(jev_jobs_queue_t *q) {
    if (!q) return;
    free(q->bytes);
    q->bytes = NULL;
    q->len = 0u;
    q->closed = false;
}

void jev_jobs_write_json_into(jev_buf_t *out, const char *id, size_t id_len,
                              size_t written, bool closed) {
    jev_buf_append_c(out, "{\"id\":");
    jev_print_quote_into(out, id ? id : "", id ? id_len : 0u);
    jev_buf_append_c(out, ",\"written\":");
    jev_buf_append_u64(out, (uint64_t)written);
    jev_buf_append_c(out, ",\"closed\":");
    jev_buf_append_c(out, jev_print_bool(closed));
    jev_buf_push(out, '}');
}

char *jev_jobs_write_json(const char *id, size_t id_len,
                          size_t written, bool closed, size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_jobs_write_json_into(&b, id, id_len, written, closed);
    return jev_buf_take(&b, out_len);
}

void jev_jobs_read_plan_free(jev_jobs_read_plan_t *p) {
    if (!p) return;
    free(p->id);
    free(p->stream);
    memset(p, 0, sizeof(*p));
}

static bool nat_checked(const char *raw, size_t len, const char *msg, uint64_t *out, jev_err_t *err) {
    if (!jev_time_read_nat(raw, len, out)) {
        jev_err_set(err, 2, msg);
        return false;
    }
    return true;
}

static bool bounded_nat(const char *raw, size_t len, uint64_t low, uint64_t high,
                        const char *msg, uint64_t *out, jev_err_t *err) {
    uint64_t n = 0u;
    if (!nat_checked(raw, len, msg, &n, err)) return false;
    if (n < low || n > high) {
        jev_err_set(err, 2, msg);
        return false;
    }
    *out = n;
    return true;
}

static jev_str_t arg_at(const char *const *args, const size_t *lens, size_t i) {
    const char *s = args[i] ? args[i] : "";
    size_t n = lens ? lens[i] : strlen(s);
    return jev_str_make(s, n);
}

static bool read_positional(const char *const *args, const size_t *lens, size_t start, size_t argc,
                            uint64_t wait_ms, bool base64,
                            jev_jobs_read_plan_t *out, jev_err_t *err) {
    size_t n = argc - start;
    if (n < 2u || n > 4u) {
        jev_err_set(err, 2, READ_USAGE);
        return false;
    }
    jev_str_t id = arg_at(args, lens, start);
    jev_str_t stream = arg_at(args, lens, start + 1u);
    if (!jev_str_eq_c(stream, "stdout") && !jev_str_eq_c(stream, "stderr")) {
        jev_err_set(err, 2, "stream must be stdout or stderr");
        return false;
    }
    uint64_t offset = UINT64_C(0);
    if (n >= 3u) {
        jev_str_t raw = arg_at(args, lens, start + 2u);
        if (!nat_checked(raw.ptr, raw.len, "offset must be a byte offset", &offset, err)) {
            return false;
        }
    }
    uint64_t max_bytes = JEV_SPOOL_READ_DEFAULT;
    if (n >= 4u) {
        jev_str_t raw = arg_at(args, lens, start + 3u);
        if (!bounded_nat(raw.ptr, raw.len, UINT64_C(1), JEV_SPOOL_READ_MAX,
                         "max must be an integer from 1 to 4194304", &max_bytes, err)) {
            return false;
        }
    }
    memset(out, 0, sizeof(*out));
    out->id = jev_str_dup(id);
    out->id_len = id.len;
    out->stream = jev_str_dup(stream);
    out->stream_len = stream.len;
    out->offset = offset;
    out->max_bytes = max_bytes;
    out->wait_ms = wait_ms;
    out->base64 = base64;
    return true;
}

bool jev_jobs_read_plan(const char *const *args, const size_t *lens, size_t argc,
                        jev_jobs_read_plan_t *out, jev_err_t *err) {
    uint64_t wait_ms = UINT64_C(0);
    bool base64 = false;
    size_t i = 0u;
    for (;;) {
        if (i >= argc) {
            return read_positional(args, lens, i, argc, wait_ms, base64, out, err);
        }
        jev_str_t cur = arg_at(args, lens, i);
        if (jev_str_eq_c(cur, "--wait-ms") && i + 1u < argc) {
            jev_str_t val = arg_at(args, lens, i + 1u);
            if (!bounded_nat(val.ptr, val.len, UINT64_C(1), UINT64_C(300000),
                             "--wait-ms must be an integer from 1 to 300000", &wait_ms, err)) {
                return false;
            }
            i += 2u;
        } else if (jev_str_eq_c(cur, "--base64")) {
            base64 = true;
            i += 1u;
        } else if (jev_str_eq_c(cur, "--")) {
            return read_positional(args, lens, i + 1u, argc, wait_ms, base64, out, err);
        } else {
            return read_positional(args, lens, i, argc, wait_ms, base64, out, err);
        }
    }
}

/* ---- Event ring & save cadence ------------------------------------------- */

void jev_jobs_ring_init(jev_jobs_ring_t *r) {
    jev_strvec_init(&r->newest);
    r->next = 1u;
    r->_pad[0] = r->_pad[1] = r->_pad[2] = r->_pad[3] = 0u;
}

void jev_jobs_ring_free(jev_jobs_ring_t *r) {
    if (!r) return;
    jev_strvec_free(&r->newest);
    r->next = 1u;
}

void jev_jobs_ring_event(jev_jobs_ring_t *r, const char *kind, size_t kind_len,
                         const char *data, size_t data_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_buf_append_c(&b, "{\"sequence\":");
    jev_buf_append_u64(&b, (uint64_t)r->next);
    jev_buf_append_c(&b, ",\"type\":");
    jev_print_quote_into(&b, kind ? kind : "", kind ? kind_len : 0u);
    jev_buf_append_c(&b, ",\"data\":");
    if (data && data_len > 0u) {
        jev_buf_append(&b, data, data_len);
    }
    jev_buf_push(&b, '}');

    size_t line_len = 0u;
    char *line = jev_buf_take(&b, &line_len);
    r->next = r->next + 1u;

    /* Push placeholder then shift right to insert at index 0 (newest first). */
    if (r->newest.len == JEV_JOBS_RING_SIZE) {
        free(r->newest.items[JEV_JOBS_RING_SIZE - 1u]);
        memmove(r->newest.items + 1u, r->newest.items,
                (JEV_JOBS_RING_SIZE - 1u) * sizeof(char *));
        memmove(r->newest.lens + 1u, r->newest.lens,
                (JEV_JOBS_RING_SIZE - 1u) * sizeof(size_t));
        r->newest.items[0] = line;
        r->newest.lens[0] = line_len;
    } else {
        jev_strvec_push_take(&r->newest, line, line_len);
        if (r->newest.len > 1u) {
            memmove(r->newest.items + 1u, r->newest.items,
                    (r->newest.len - 1u) * sizeof(char *));
            memmove(r->newest.lens + 1u, r->newest.lens,
                    (r->newest.len - 1u) * sizeof(size_t));
            r->newest.items[0] = line;
            r->newest.lens[0] = line_len;
        }
    }
}

void jev_jobs_ring_lines_into(jev_buf_t *out, const jev_jobs_ring_t *r) {
    if (!r) return;
    for (size_t i = r->newest.len; i > 0u; i--) {
        size_t idx = i - 1u;
        jev_buf_append(out, r->newest.items[idx], r->newest.lens[idx]);
        jev_buf_push(out, '\n');
    }
}

char *jev_jobs_ring_lines(const jev_jobs_ring_t *r, size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_jobs_ring_lines_into(&b, r);
    return jev_buf_take(&b, out_len);
}

void jev_jobs_started_ring(const char *id, size_t id_len,
                           const char *m, size_t m_len, jev_jobs_ring_t *out) {
    jev_jobs_ring_init(out);
    jev_buf_t pub;
    jev_buf_init(&pub);
    jev_jobs_public_id_into(&pub, id, id_len, m, m_len);

    jev_buf_t data;
    jev_buf_init(&data);
    jev_buf_append_c(&data, "{\"id\":");
    jev_print_quote_into(&data, jev_buf_cstr(&pub), pub.len);
    jev_buf_push(&data, '}');

    jev_jobs_ring_event(out, "job.started", 11u, jev_buf_cstr(&data), data.len);
    jev_buf_free(&data);
    jev_buf_free(&pub);
}

bool jev_jobs_reaches_worker(const char *const *argv, const size_t *lens, size_t argc) {
    if (!argv) return argc == 0u;
    for (size_t i = 0u; i < argc; i++) {
        const char *a = argv[i] ? argv[i] : "";
        size_t alen = lens ? lens[i] : strlen(a);
        if (alen > JEV_JOBS_WORKER_ARG_MAX) return false;
        if (alen > 0u && memchr(a, '\0', alen) != NULL) return false;
    }
    return true;
}

jev_jobs_pending_t jev_jobs_first_pending(void) {
    jev_jobs_pending_t p = { JEV_JOBS_SAVE_INTERVAL, 0u, false, { 0u, 0u, 0u } };
    return p;
}

bool jev_jobs_save_due(jev_jobs_pending_t p, bool changed, bool finished) {
    return (p.unsaved || changed) && !finished && p.age >= JEV_JOBS_SAVE_INTERVAL;
}

jev_jobs_pending_t jev_jobs_after_tick(jev_jobs_pending_t p, bool changed, bool saved) {
    jev_jobs_pending_t next;
    next.unsaved = saved ? false : (p.unsaved || changed);
    if (saved) {
        next.age = 1u;
    } else if (p.age < JEV_JOBS_SAVE_INTERVAL) {
        next.age = p.age + 1u;
    } else {
        next.age = JEV_JOBS_SAVE_INTERVAL;
    }
    if (changed) {
        next.quiet = 0u;
    } else if (p.quiet < JEV_JOBS_QUIET_MAX) {
        next.quiet = p.quiet + 1u;
    } else {
        next.quiet = JEV_JOBS_QUIET_MAX;
    }
    next._pad[0] = next._pad[1] = next._pad[2] = 0u;
    return next;
}

uint64_t jev_jobs_rest_ms(jev_jobs_pending_t p) {
    if (p.unsaved || p.quiet == 0u) {
        return JEV_JOBS_TICK_MS;
    }
    if (p.quiet == 1u) {
        return UINT64_C(2) * JEV_JOBS_TICK_MS;
    }
    return JEV_JOBS_REST_MAX_MS;
}

bool jev_jobs_rest_for(jev_jobs_pending_t p, bool announced, uint64_t *out_ms) {
    if (announced && !p.unsaved && p.quiet == JEV_JOBS_QUIET_MAX) {
        return false;
    }
    if (out_ms) *out_ms = jev_jobs_rest_ms(p);
    return true;
}

uint64_t jev_jobs_poll_delay(size_t n) {
    switch (n) {
        case 0u: return UINT64_C(1);
        case 1u: return UINT64_C(2);
        case 2u: return UINT64_C(5);
        case 3u: return UINT64_C(10);
        default: return JEV_JOBS_TICK_MS;
    }
}

uint32_t jev_jobs_control_fuel(uint64_t timeout) {
    return (uint32_t)(timeout / UINT64_C(25)) + UINT32_C(4096);
}
