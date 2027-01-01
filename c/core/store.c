#include "jev_store_core.h"
#include "jev_codec.h"
#include "jev_time_core.h"

#include <stdlib.h>

void jev_store_decision_free(jev_store_decision_t *d) {
    if (!d) return;
    free(d->reason);
    d->reason = NULL;
    d->kind = JEV_STORE_ACCEPT;
}

static jev_store_decision_t make_simple(jev_store_decision_kind_t kind) {
    jev_store_decision_t d;
    d.reason = NULL;
    d.kind = kind;
    d._pad[0] = d._pad[1] = d._pad[2] = d._pad[3] = 0u;
    return d;
}

static jev_store_decision_t make_refuse_take(char *owned_reason) {
    jev_store_decision_t d;
    d.reason = owned_reason;
    d.kind = JEV_STORE_REFUSE;
    d._pad[0] = d._pad[1] = d._pad[2] = d._pad[3] = 0u;
    return d;
}

jev_store_decision_t jev_store_unreadable(void) {
    return make_refuse_take(jev_xstrdup(JEV_STORE_UNREADABLE_MSG));
}

jev_store_decision_t jev_store_newer(const char *shown, size_t shown_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_buf_append_c(&b, "storage home uses store format ");
    if (shown && shown_len > 0u) {
        jev_buf_append(&b, shown, shown_len);
    }
    jev_buf_append_c(&b, "; this jev-fabric supports store format 1 (upgrade jev-fabric to use it)");
    return make_refuse_take(jev_buf_take(&b, NULL));
}

jev_store_decision_t jev_store_versioned(uint64_t found, const char *shown, size_t shown_len) {
    if (found == UINT64_C(0)) {
        return jev_store_unreadable();
    }
    if (found == UINT64_C(1)) {
        return make_simple(JEV_STORE_ACCEPT);
    }
    return jev_store_newer(shown, shown_len);
}

jev_store_decision_t jev_store_number(const char *lex, size_t lex_len) {
    uint64_t n = 0u;
    if (!jev_time_read_nat(lex, lex_len, &n)) {
        return jev_store_unreadable();
    }
    return jev_store_versioned(n, lex, lex_len);
}

jev_store_decision_t jev_store_parsed(const char *text, size_t len) {
    jev_json_t *doc = NULL;
    jev_err_t err;
    jev_err_init(&err);
    if (!jev_codec_read(text, len, &doc, &err)) {
        jev_err_free(&err);
        return jev_store_unreadable();
    }
    const jev_json_t *f = jev_json_field(doc, "store");
    jev_store_decision_t res;
    if (f && f->kind == JEV_JSON_NUM) {
        res = jev_store_number(f->u.s.ptr, f->u.s.len);
    } else {
        res = jev_store_unreadable();
    }
    jev_json_free(doc);
    return res;
}

jev_store_decision_t jev_store_missing(bool mutating, bool created) {
    if (mutating || created) {
        return make_simple(JEV_STORE_ADOPT);
    }
    return make_simple(JEV_STORE_ACCEPT);
}

jev_store_decision_t jev_store_marked(const char *text, size_t len, bool created, bool mutating) {
    if (!text || len == 0u) {
        return jev_store_missing(mutating, created);
    }
    return jev_store_parsed(text, len);
}

jev_store_decision_t jev_store_decide(const char *answer, size_t len, bool mutating) {
    if (!answer || len == 0u) {
        return jev_store_missing(mutating, false);
    }
    bool created = (answer[0] == '+');
    return jev_store_marked(answer + 1u, len - 1u, created, mutating);
}
