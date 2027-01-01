#include "jev_wire.h"
#include "jev_text.h"

#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Wire Helpers
 * ========================================================================= */

static const jev_json_t *need_n(const jev_json_t *value, const char *key, size_t key_len,
                                jev_err_t *err) {
    const jev_json_t *f = jev_json_field_n(value, key, key_len);
    if (!f) {
        jev_err_set(err, 22, "missing wire field");
        return NULL;
    }
    return f;
}

static const jev_json_t *need(const jev_json_t *value, const char *key, jev_err_t *err) {
    return need_n(value, key, strlen(key), err);
}

static bool expect_object(const jev_json_t *value, const jev_json_member_t **out_fields,
                          size_t *out_len, jev_err_t *err) {
    if (!value || value->kind != JEV_JSON_OBJ) {
        jev_err_set(err, 22, "expected wire object");
        return false;
    }
    if (out_fields) *out_fields = value->u.obj.fields;
    if (out_len) *out_len = value->u.obj.len;
    return true;
}

static bool expect_string(const jev_json_t *value, jev_str_t *out, jev_err_t *err) {
    if (!value || value->kind != JEV_JSON_STR) {
        jev_err_set(err, 22, "expected wire string");
        return false;
    }
    if (out) *out = jev_str_make(value->u.s.ptr, value->u.s.len);
    return true;
}

static bool expect_array(const jev_json_t *value, jev_json_t *const **out_items,
                         size_t *out_len, jev_err_t *err) {
    if (!value || value->kind != JEV_JSON_ARR) {
        jev_err_set(err, 22, "expected wire array");
        return false;
    }
    if (out_items) *out_items = value->u.arr.items;
    if (out_len) *out_len = value->u.arr.len;
    return true;
}

/* Labels and IDs count UTF-16 code units, matching the TypeScript client. */
bool jev_wire_label(const char *s, size_t len, size_t limit) {
    size_t n = jev_text_utf16_len(s, len);
    return n > 0u && n <= limit;
}

static bool is_description(const jev_json_t *v) {
    if (!v) return false;
    return v->kind == JEV_JSON_STR || v->kind == JEV_JSON_ARR || v->kind == JEV_JSON_OBJ;
}

static bool is_described_or_null(const jev_json_t *v) {
    if (!v) return false;
    return v->kind == JEV_JSON_NULL || is_description(v);
}

static bool only_keys(const jev_json_member_t *fields, size_t n,
                      const char *const *keys, size_t keys_n) {
    for (size_t i = 0u; i < n; i++) {
        bool found = false;
        for (size_t j = 0u; j < keys_n; j++) {
            size_t klen = strlen(keys[j]);
            if (fields[i].key_len == klen
                && (klen == 0u || memcmp(fields[i].key, keys[j], klen) == 0)) {
                found = true;
                break;
            }
        }
        if (!found) return false;
    }
    return true;
}

static bool check_noul_criteria(const jev_json_t *value, jev_err_t *err) {
    if (!value) return true;
    const jev_json_member_t *fields = NULL;
    size_t n = 0u;
    if (!expect_object(value, &fields, &n, err)) return false;
    for (size_t i = 0u; i < n; i++) {
        jev_str_t k = jev_str_make(fields[i].key, fields[i].key_len);
        bool key_ok = jev_str_eq_c(k, "true") || jev_str_eq_c(k, "false");
        if (!key_ok || !is_description(fields[i].val)) {
            jev_err_set(err, 22, "invalid Noul criteria");
            return false;
        }
    }
    return true;
}

static bool check_question_kind(jev_str_t kind, const jev_json_t *q, jev_err_t *err) {
    if (jev_str_eq_c(kind, "choice")) {
        const jev_json_t *crit = need(q, "criteria", err);
        if (!crit) return false;
        const jev_json_member_t *fields = NULL;
        size_t n = 0u;
        if (!expect_object(crit, &fields, &n, err)) return false;
        if (n < 1u || n > 255u) {
            jev_err_set(err, 22, "invalid Choice criteria");
            return false;
        }
        for (size_t i = 0u; i < n; i++) {
            if (!jev_wire_label(fields[i].key, fields[i].key_len, 256u)
                || !is_described_or_null(fields[i].val)) {
                jev_err_set(err, 22, "invalid Choice criteria");
                return false;
            }
        }
        return true;
    }
    if (jev_str_eq_c(kind, "score")) {
        const jev_json_t *crit = need(q, "criteria", err);
        if (!crit) return false;
        jev_json_t *const *items = NULL;
        size_t n = 0u;
        if (!expect_array(crit, &items, &n, err)) return false;
        if (n < 2u || n > 10u) {
            jev_err_set(err, 22, "invalid Score criteria");
            return false;
        }
        for (size_t i = 0u; i < n; i++) {
            if (!is_description(items[i])) {
                jev_err_set(err, 22, "invalid Score criteria");
                return false;
            }
        }
        return true;
    }
    if (jev_str_eq_c(kind, "noul")) {
        return check_noul_criteria(jev_json_field(q, "criteria"), err);
    }
    jev_err_set(err, 22, "unknown Jev question type");
    return false;
}

static bool check_question(const jev_json_t *q, jev_err_t *err) {
    const jev_json_member_t *fields = NULL;
    size_t n = 0u;
    if (!expect_object(q, &fields, &n, err)) return false;
    static const char *const Q_KEYS[3] = { "type", "instructions", "criteria" };
    if (!only_keys(fields, n, Q_KEYS, 3u)) {
        jev_err_set(err, 22, "unknown question field");
        return false;
    }
    const jev_json_t *instr = need(q, "instructions", err);
    if (!instr) return false;
    if (!is_description(instr)) {
        jev_err_set(err, 22, "invalid instructions");
        return false;
    }
    const jev_json_t *tval = need(q, "type", err);
    if (!tval) return false;
    jev_str_t kind;
    if (!expect_string(tval, &kind, err)) return false;
    return check_question_kind(kind, q, err);
}

static bool check_model(const jev_json_t *value, jev_err_t *err) {
    jev_str_t s;
    if (!expect_string(value, &s, err)) return false;
    if (!jev_wire_label(s.ptr, s.len, 128u)) {
        jev_err_set(err, 22, "invalid model label");
        return false;
    }
    return true;
}

static bool check_request(const jev_json_t *value, jev_err_t *err) {
    if (!jev_codec_validate(value, err)) return false;
    const jev_json_member_t *fields = NULL;
    size_t n = 0u;
    if (!expect_object(value, &fields, &n, err)) return false;
    static const char *const REQ_KEYS[3] = { "state", "questions", "model" };
    if (!only_keys(fields, n, REQ_KEYS, 3u)) {
        jev_err_set(err, 22, "unknown request field");
        return false;
    }
    const jev_json_t *state = need(value, "state", err);
    if (!state) return false;
    if (!is_description(state)) {
        jev_err_set(err, 22, "invalid Jev state");
        return false;
    }
    const jev_json_t *qs = need(value, "questions", err);
    if (!qs) return false;
    const jev_json_member_t *qfields = NULL;
    size_t qn = 0u;
    if (!expect_object(qs, &qfields, &qn, err)) return false;
    if (qn < 1u || qn > 128u) {
        jev_err_set(err, 22, "invalid question count");
        return false;
    }
    for (size_t i = 0u; i < qn; i++) {
        if (!jev_wire_label(qfields[i].key, qfields[i].key_len, 128u)) {
            jev_err_set(err, 22, "invalid question id");
            return false;
        }
        if (!check_question(qfields[i].val, err)) return false;
    }
    const jev_json_t *m = jev_json_field(value, "model");
    if (m && !check_model(m, err)) return false;
    return true;
}

bool jev_wire_validate_request(const jev_json_t *value, jev_err_t *err) {
    return check_request(value, err);
}

bool jev_wire_request(const char *text, size_t len, jev_json_t **out, jev_err_t *err) {
    if (out) *out = NULL;
    jev_json_t *val = NULL;
    if (!jev_codec_read(text, len, &val, err)) return false;
    if (!check_request(val, err)) {
        jev_json_free(val);
        return false;
    }
    if (out) {
        *out = val;
    } else {
        jev_json_free(val);
    }
    return true;
}

bool jev_wire_body(const jev_json_t *value, const char *default_model,
                   jev_buf_t *out, jev_err_t *err) {
    if (!check_request(value, err)) return false;
    const jev_json_member_t *fields = NULL;
    size_t n = 0u;
    if (!expect_object(value, &fields, &n, err)) return false;
    if (jev_json_field(value, "model") != NULL) {
        return jev_codec_encode(value, out, err);
    }
    jev_json_t *m = jev_json_str_c(default_model ? default_model : "");
    if (!check_model(m, err)) {
        jev_json_free(m);
        return false;
    }
    jev_json_t *obj = jev_json_obj();
    jev_json_obj_push_c(obj, "model", m);
    for (size_t i = 0u; i < n; i++) {
        jev_json_obj_push(obj, fields[i].key, fields[i].key_len, jev_json_clone(fields[i].val));
    }
    bool ok = jev_codec_encode(obj, out, err);
    jev_json_free(obj);
    return ok;
}

/* =========================================================================
 * Exact Decimal Arithmetic (no floating point)
 * ========================================================================= */

typedef struct wire_exponent {
    size_t up;
    size_t down;
} wire_exponent_t;

typedef struct wire_mantissa {
    char *digits;
    size_t digits_len;
    size_t fractional;
    bool negative;
    uint8_t _pad[7];
} wire_mantissa_t;

static void mantissa_free(wire_mantissa_t *m) {
    free(m->digits);
    m->digits = NULL;
    m->digits_len = 0u;
    m->fractional = 0u;
    m->negative = false;
}

static bool parse_exponent_digits(const char *s, size_t len, size_t *out, jev_err_t *err) {
    jev_str_t digits = jev_text_strip_leading_zeros(s, len);
    if (digits.len > 4u) {
        jev_err_set(err, 22, "wire exponent limit");
        return false;
    }
    if (digits.len > 0u && !jev_text_is_ascii_digits(digits.ptr, digits.len)) {
        jev_err_set(err, 22, "wire integer overflow");
        return false;
    }
    size_t n = 0u;
    for (size_t i = 0u; i < digits.len; i++) {
        n = n * 10u + (size_t)(digits.ptr[i] - '0');
    }
    if (n > 4096u) {
        jev_err_set(err, 22, "wire exponent limit");
        return false;
    }
    *out = n;
    return true;
}

static bool parse_exponent(const char *s, size_t len, wire_exponent_t *out, jev_err_t *err) {
    out->up = 0u;
    out->down = 0u;
    if (len > 0u && s[0] == '-') {
        return parse_exponent_digits(s + 1u, len - 1u, &out->down, err);
    }
    if (len > 0u && s[0] == '+') {
        return parse_exponent_digits(s + 1u, len - 1u, &out->up, err);
    }
    return parse_exponent_digits(s, len, &out->up, err);
}

static void parse_mantissa(const char *s, size_t len, wire_mantissa_t *out) {
    memset(out, 0, sizeof(*out));
    char *digits = (char *)jev_xmalloc(len + 1u);
    size_t dlen = 0u;
    size_t fractional = 0u;
    bool after = false;
    bool negative = false;
    for (size_t i = 0u; i < len; i++) {
        char ch = s[i];
        if (ch == '-') {
            negative = true;
        } else if (ch == '.') {
            after = true;
        } else {
            digits[dlen++] = ch;
            if (after) {
                fractional++;
            }
        }
    }
    digits[dlen] = '\0';
    out->digits = digits;
    out->digits_len = dlen;
    out->fractional = fractional;
    out->negative = negative;
}

static void significant_digits(const char *digits, size_t len,
                               jev_str_t *out_trimmed, size_t *out_zeroes) {
    jev_str_t lead = jev_text_strip_leading_zeros(digits, len);
    size_t end = lead.len;
    while (end > 0u && lead.ptr[end - 1u] == '0') {
        end--;
    }
    *out_trimmed = jev_str_make(lead.ptr, end);
    *out_zeroes = lead.len - end;
}

static bool parse_parts(const char *lex, size_t len,
                        wire_mantissa_t *out_m, wire_exponent_t *out_e, jev_err_t *err) {
    size_t lower_len = 0u;
    char *lower = jev_text_to_lower(lex, len, &lower_len);

    size_t e_count = 0u;
    size_t e_pos = 0u;
    for (size_t i = 0u; i < lower_len; i++) {
        if (lower[i] == 'e') {
            e_count++;
            if (e_count == 1u) e_pos = i;
        }
    }

    if (e_count == 0u) {
        parse_mantissa(lower, lower_len, out_m);
        out_e->up = 0u;
        out_e->down = 0u;
        free(lower);
        return true;
    }
    if (e_count == 1u) {
        parse_mantissa(lower, e_pos, out_m);
        bool ok = parse_exponent(lower + e_pos + 1u, lower_len - (e_pos + 1u), out_e, err);
        free(lower);
        if (!ok) {
            mantissa_free(out_m);
            return false;
        }
        return true;
    }
    free(lower);
    jev_err_set(err, 22, "invalid numeric scalar");
    return false;
}

bool jev_wire_scalar_of(const jev_json_t *value, size_t scale, uint64_t maximum,
                        uint64_t *out, jev_err_t *err) {
    if (!value || value->kind != JEV_JSON_NUM) {
        jev_err_set(err, 22, "expected numeric wire scalar");
        return false;
    }
    wire_mantissa_t m;
    wire_exponent_t e;
    if (!parse_parts(value->u.s.ptr, value->u.s.len, &m, &e, err)) {
        return false;
    }
    jev_str_t trimmed;
    size_t zeroes = 0u;
    significant_digits(m.digits, m.digits_len, &trimmed, &zeroes);
    if (trimmed.len == 0u) {
        mantissa_free(&m);
        if (out) *out = 0u;
        return true;
    }
    size_t up = scale + e.up + zeroes;
    size_t down = m.fractional + e.down;
    if (m.negative) {
        mantissa_free(&m);
        jev_err_set(err, 22, "negative wire scalar");
        return false;
    }
    if (up < down) {
        mantissa_free(&m);
        jev_err_set(err, 22, "wire scalar exceeds twelve decimal places");
        return false;
    }
    size_t shift = up - down;
    if (jev_text_cp_length(trimmed.ptr, trimmed.len) + shift > 15u) {
        mantissa_free(&m);
        jev_err_set(err, 22, "wire scalar overflow");
        return false;
    }
    uint64_t n = 0u;
    for (size_t i = 0u; i < trimmed.len; i++) {
        uint8_t b = (uint8_t)trimmed.ptr[i];
        if (b < (uint8_t)'0' || b > (uint8_t)'9') {
            mantissa_free(&m);
            jev_err_set(err, 22, "wire scalar overflow");
            return false;
        }
        n = n * 10u + (uint64_t)(b - (uint8_t)'0');
    }
    for (size_t i = 0u; i < shift; i++) {
        n *= 10u;
    }
    mantissa_free(&m);
    if (n > maximum) {
        jev_err_set(err, 22, "wire scalar out of range");
        return false;
    }
    if (out) *out = n;
    return true;
}

void jev_decimal_free(jev_decimal_t *d) {
    if (!d) return;
    free(d->tail);
    d->tail = NULL;
    d->tail_len = 0u;
    d->integer = 0u;
    d->frac = 0u;
}

static size_t decimal_digits_len(uint64_t n) {
    if (n == 0u) return 1u;
    size_t len = 0u;
    while (n > 0u) {
        len++;
        n /= 10u;
    }
    return len;
}

static bool decimal_checked(uint64_t whole, uint64_t frac, uint8_t *tail, size_t tail_len,
                            uint64_t maximum, jev_decimal_t *out, jev_err_t *err) {
    if (whole < maximum || (whole == maximum && frac == 0u && tail_len == 0u)) {
        if (out) {
            out->integer = whole;
            out->frac = frac;
            out->tail = tail;
            out->tail_len = tail_len;
        } else {
            free(tail);
        }
        return true;
    }
    free(tail);
    jev_err_set(err, 22, "wire scalar out of range");
    return false;
}

bool jev_decimal_of(const jev_json_t *v, uint64_t maximum, jev_decimal_t *out, jev_err_t *err) {
    if (out) {
        out->integer = 0u;
        out->frac = 0u;
        out->tail = NULL;
        out->tail_len = 0u;
    }
    if (!v || v->kind != JEV_JSON_NUM) {
        jev_err_set(err, 22, "expected numeric wire scalar");
        return false;
    }
    wire_mantissa_t m;
    wire_exponent_t e;
    if (!parse_parts(v->u.s.ptr, v->u.s.len, &m, &e, err)) {
        return false;
    }
    jev_str_t digits;
    size_t zeroes = 0u;
    significant_digits(m.digits, m.digits_len, &digits, &zeroes);
    if (digits.len == 0u) {
        mantissa_free(&m);
        return true;
    }
    size_t up = e.up + zeroes;
    size_t down = m.fractional + e.down;
    if (m.negative) {
        mantissa_free(&m);
        jev_err_set(err, 22, "negative wire scalar");
        return false;
    }

    for (size_t i = 0u; i < digits.len; i++) {
        uint8_t b = (uint8_t)digits.ptr[i];
        if (b < (uint8_t)'0' || b > (uint8_t)'9') {
            mantissa_free(&m);
            jev_err_set(err, 22, "wire scalar out of range");
            return false;
        }
    }

    if (digits.len + up >= down) {
        size_t count = digits.len + up - down;
        if (count > decimal_digits_len(maximum)) {
            mantissa_free(&m);
            jev_err_set(err, 22, "wire scalar out of range");
            return false;
        }
        uint64_t whole = 0u;
        for (size_t i = 0u; i < count; i++) {
            uint64_t d = (i < digits.len) ? (uint64_t)(digits.ptr[i] - '0') : 0u;
            if (whole > (UINT64_MAX - d) / 10u) {
                mantissa_free(&m);
                jev_err_set(err, 22, "wire scalar out of range");
                return false;
            }
            whole = whole * 10u + d;
        }
        size_t flen = (count < digits.len) ? (digits.len - count) : 0u;
        const char *fstr = (flen > 0u) ? (digits.ptr + count) : "";
        uint64_t frac = 0u;
        for (size_t i = 0u; i < 12u; i++) {
            uint64_t d = (i < flen) ? (uint64_t)(fstr[i] - '0') : 0u;
            frac = frac * 10u + d;
        }
        uint8_t *tail = NULL;
        size_t tail_len = 0u;
        if (flen > 12u) {
            tail_len = flen - 12u;
            tail = (uint8_t *)jev_xmalloc(tail_len);
            for (size_t i = 0u; i < tail_len; i++) {
                tail[i] = (uint8_t)(fstr[12u + i] - '0');
            }
        }
        mantissa_free(&m);
        return decimal_checked(whole, frac, tail, tail_len, maximum, out, err);
    } else {
        size_t leading = down - (up + digits.len);
        size_t flen = leading + digits.len;
        uint64_t frac = 0u;
        for (size_t pos = 0u; pos < 12u; pos++) {
            uint64_t d = 0u;
            if (pos >= leading && pos < flen) {
                d = (uint64_t)(digits.ptr[pos - leading] - '0');
            }
            frac = frac * 10u + d;
        }
        uint8_t *tail = NULL;
        size_t tail_len = 0u;
        if (flen > 12u) {
            tail_len = flen - 12u;
            tail = (uint8_t *)jev_xmalloc(tail_len);
            for (size_t i = 0u; i < tail_len; i++) {
                size_t pos = 12u + i;
                tail[i] = (pos < leading) ? 0u : (uint8_t)(digits.ptr[pos - leading] - '0');
            }
        }
        mantissa_free(&m);
        return decimal_checked(0u, frac, tail, tail_len, maximum, out, err);
    }
}

jev_decimal_t jev_decimal_add(const jev_decimal_t *a, const jev_decimal_t *b) {
    jev_decimal_t res = {0};
    size_t max_tail = a->tail_len > b->tail_len ? a->tail_len : b->tail_len;
    uint8_t carry = 0u;
    uint8_t *tail = NULL;
    size_t tail_len = 0u;

    if (max_tail > 0u) {
        tail = (uint8_t *)jev_xmalloc(max_tail);
        for (size_t k = max_tail; k > 0u; k--) {
            size_t i = k - 1u;
            uint8_t da = (i < a->tail_len) ? a->tail[i] : 0u;
            uint8_t db = (i < b->tail_len) ? b->tail[i] : 0u;
            uint8_t sum = (uint8_t)(da + db + carry);
            tail[i] = (uint8_t)(sum % 10u);
            carry = (uint8_t)(sum / 10u);
        }
        tail_len = max_tail;
        while (tail_len > 0u && tail[tail_len - 1u] == 0u) {
            tail_len--;
        }
        if (tail_len == 0u) {
            free(tail);
            tail = NULL;
        }
    }

    uint64_t frac_sum = a->frac + b->frac + (uint64_t)carry;
    uint64_t int_carry = frac_sum / JEV_WIRE_UNIT;
    res.frac = frac_sum % JEV_WIRE_UNIT;
    res.integer = a->integer + b->integer + int_carry;
    res.tail = tail;
    res.tail_len = tail_len;
    return res;
}

bool jev_decimal_le(const jev_decimal_t *a, const jev_decimal_t *b) {
    if (a->integer != b->integer) {
        return a->integer < b->integer;
    }
    if (a->frac != b->frac) {
        return a->frac < b->frac;
    }
    size_t max_tail = a->tail_len > b->tail_len ? a->tail_len : b->tail_len;
    for (size_t i = 0u; i < max_tail; i++) {
        uint8_t da = (i < a->tail_len) ? a->tail[i] : 0u;
        uint8_t db = (i < b->tail_len) ? b->tail[i] : 0u;
        if (da != db) {
            return da < db;
        }
    }
    return true;
}

/* =========================================================================
 * Responses
 * ========================================================================= */

static bool usage_counts(const jev_json_t *value, uint64_t *out_in, uint64_t *out_out,
                         jev_err_t *err) {
    const jev_json_t *u = need(value, "usage", err);
    if (!u) return false;
    if (!expect_object(u, NULL, NULL, err)) return false;
    const jev_json_t *i = need(u, "input_tokens", err);
    if (!i) return false;
    const jev_json_t *o = need(u, "output_tokens", err);
    if (!o) return false;
    uint64_t in_tok = 0u;
    uint64_t out_tok = 0u;
    if (!jev_wire_scalar_of(i, 0u, JEV_WIRE_NAT_MAX, &in_tok, err)) return false;
    if (!jev_wire_scalar_of(o, 0u, JEV_WIRE_NAT_MAX, &out_tok, err)) return false;
    if (out_in) *out_in = in_tok;
    if (out_out) *out_out = out_tok;
    return true;
}

bool jev_wire_usage(const jev_json_t *value, uint64_t *out_in, uint64_t *out_out, jev_err_t *err) {
    if (!jev_codec_validate(value, err)) return false;
    return usage_counts(value, out_in, out_out, err);
}

static bool probability_of(const jev_json_t *value, jev_decimal_t *out, jev_err_t *err) {
    return jev_decimal_of(value, 1u, out, err);
}

static bool check_common(const jev_json_t *answer, const jev_json_member_t *expected,
                         size_t expected_len, jev_json_t **out_conf, jev_json_t **out_probs,
                         jev_err_t *err) {
    const jev_json_t *confidence = need(answer, "confidence", err);
    if (!confidence) return false;
    jev_decimal_t conf_dec;
    if (!probability_of(confidence, &conf_dec, err)) return false;
    jev_decimal_free(&conf_dec);

    const jev_json_t *p = need(answer, "probabilities", err);
    if (!p) return false;
    const jev_json_member_t *fields = NULL;
    size_t fields_len = 0u;
    if (!expect_object(p, &fields, &fields_len, err)) return false;
    if (fields_len != expected_len) {
        jev_err_set(err, 22, "probability key count mismatch");
        return false;
    }

    jev_decimal_t sum = {0};
    for (size_t i = 0u; i < expected_len; i++) {
        const jev_json_t *pv_json = need_n(p, expected[i].key, expected[i].key_len, err);
        if (!pv_json) {
            jev_decimal_free(&sum);
            return false;
        }
        jev_decimal_t pv;
        if (!probability_of(pv_json, &pv, err)) {
            jev_decimal_free(&sum);
            return false;
        }
        jev_decimal_t next_sum = jev_decimal_add(&sum, &pv);
        jev_decimal_free(&sum);
        jev_decimal_free(&pv);
        sum = next_sum;
    }

    const jev_decimal_t mass_low = {
        .integer = 0u,
        .frac = UINT64_C(980000000000),
        .tail = NULL,
        .tail_len = 0u,
    };
    const jev_decimal_t mass_high = {
        .integer = 1u,
        .frac = UINT64_C(20000000000),
        .tail = NULL,
        .tail_len = 0u,
    };
    bool in_tol = jev_decimal_le(&mass_low, &sum) && jev_decimal_le(&sum, &mass_high);
    jev_decimal_free(&sum);
    if (!in_tol) {
        jev_err_set(err, 22, "probability mass outside tolerance");
        return false;
    }

    jev_json_t *probs = jev_json_obj();
    for (size_t i = 0u; i < expected_len; i++) {
        const jev_json_t *pv_json = need_n(p, expected[i].key, expected[i].key_len, err);
        if (!pv_json) {
            jev_json_free(probs);
            return false;
        }
        jev_json_obj_push(probs, expected[i].key, expected[i].key_len, jev_json_clone(pv_json));
    }
    *out_conf = jev_json_clone(confidence);
    *out_probs = probs;
    return true;
}

static jev_json_t *check_answer_kind(jev_str_t kind, const jev_json_t *q, const jev_json_t *a,
                                     jev_err_t *err) {
    if (jev_str_eq_c(kind, "noul")) {
        const jev_json_t *n = need(a, "noul", err);
        if (!n) return NULL;
        jev_decimal_t d;
        if (!probability_of(n, &d, err)) return NULL;
        jev_decimal_free(&d);
        jev_json_t *obj = jev_json_obj();
        jev_json_obj_push_c(obj, "type", jev_json_str_c("noul"));
        jev_json_obj_push_c(obj, "noul", jev_json_clone(n));
        return obj;
    }
    if (jev_str_eq_c(kind, "choice")) {
        const jev_json_t *crit = need(q, "criteria", err);
        if (!crit) return NULL;
        const jev_json_member_t *expected = NULL;
        size_t expected_len = 0u;
        if (!expect_object(crit, &expected, &expected_len, err)) return NULL;
        const jev_json_t *selected = need(a, "choice", err);
        if (!selected) return NULL;
        jev_str_t key;
        if (!expect_string(selected, &key, err)) return NULL;
        bool found = false;
        for (size_t i = 0u; i < expected_len; i++) {
            if (expected[i].key_len == key.len
                && (key.len == 0u || memcmp(expected[i].key, key.ptr, key.len) == 0)) {
                found = true;
                break;
            }
        }
        if (!found) {
            jev_err_set(err, 22, "unknown selected choice");
            return NULL;
        }
        jev_json_t *conf = NULL;
        jev_json_t *probs = NULL;
        if (!check_common(a, expected, expected_len, &conf, &probs, err)) return NULL;
        jev_json_t *obj = jev_json_obj();
        jev_json_obj_push_c(obj, "type", jev_json_str_c("choice"));
        jev_json_obj_push_c(obj, "choice", jev_json_clone(selected));
        jev_json_obj_push_c(obj, "confidence", conf);
        jev_json_obj_push_c(obj, "probabilities", probs);
        return obj;
    }
    if (jev_str_eq_c(kind, "score")) {
        const jev_json_t *crit = need(q, "criteria", err);
        if (!crit) return NULL;
        jev_json_t *const *levels = NULL;
        size_t levels_len = 0u;
        if (!expect_array(crit, &levels, &levels_len, err)) return NULL;

        jev_json_t *legend = jev_json_obj();
        jev_buf_t idx_buf;
        jev_buf_init(&idx_buf);
        for (size_t i = 0u; i < levels_len; i++) {
            jev_buf_clear(&idx_buf);
            jev_buf_append_u64(&idx_buf, (uint64_t)i);
            jev_json_obj_push(legend, idx_buf.data, idx_buf.len, jev_json_clone(levels[i]));
        }
        jev_buf_free(&idx_buf);

        const jev_json_t *score = need(a, "score", err);
        if (!score) {
            jev_json_free(legend);
            return NULL;
        }
        uint64_t max_score = (levels_len > 0u) ? (uint64_t)(levels_len - 1u) : 0u;
        jev_decimal_t sdec;
        if (!jev_decimal_of(score, max_score, &sdec, err)) {
            jev_json_free(legend);
            return NULL;
        }
        jev_decimal_free(&sdec);

        jev_json_t *conf = NULL;
        jev_json_t *probs = NULL;
        if (!check_common(a, legend->u.obj.fields, legend->u.obj.len, &conf, &probs, err)) {
            jev_json_free(legend);
            return NULL;
        }
        jev_json_t *obj = jev_json_obj();
        jev_json_obj_push_c(obj, "type", jev_json_str_c("score"));
        jev_json_obj_push_c(obj, "score", jev_json_clone(score));
        jev_json_obj_push_c(obj, "confidence", conf);
        jev_json_obj_push_c(obj, "probabilities", probs);
        jev_json_obj_push_c(obj, "legend", legend);
        return obj;
    }
    jev_err_set(err, 22, "unknown answer type");
    return NULL;
}

static jev_json_t *check_answer(const jev_json_t *q, const jev_json_t *a, jev_err_t *err) {
    if (!expect_object(a, NULL, NULL, err)) return NULL;
    const jev_json_t *qtype = need(q, "type", err);
    if (!qtype) return NULL;
    jev_str_t kind;
    if (!expect_string(qtype, &kind, err)) return NULL;
    const jev_json_t *atype = need(a, "type", err);
    if (!atype) return NULL;
    jev_str_t actual;
    if (!expect_string(atype, &actual, err)) return NULL;
    if (!jev_str_eq(kind, actual)) {
        jev_err_set(err, 22, "answer type mismatch");
        return NULL;
    }
    return check_answer_kind(kind, q, a, err);
}

static bool normalize_reply(const jev_json_t *value, const jev_json_t *req,
                            jev_wire_reply_t *out, jev_err_t *err) {
    if (!expect_object(value, NULL, NULL, err)) return false;
    const jev_json_t *m = need(value, "model", err);
    if (!m) return false;
    if (!check_model(m, err)) return false;
    uint64_t input = 0u;
    uint64_t output = 0u;
    if (!usage_counts(value, &input, &output, err)) return false;
    const jev_json_t *u = need(value, "usage", err);
    if (!u) return false;
    const jev_json_t *input_lex = need(u, "input_tokens", err);
    if (!input_lex) return false;
    const jev_json_t *output_lex = need(u, "output_tokens", err);
    if (!output_lex) return false;

    const jev_json_t *qs = need(req, "questions", err);
    if (!qs) return false;
    const jev_json_member_t *qfields = NULL;
    size_t qn = 0u;
    if (!expect_object(qs, &qfields, &qn, err)) return false;

    const jev_json_t *raw_answers = need(value, "answers", err);
    if (!raw_answers) return false;
    const jev_json_member_t *afields = NULL;
    size_t an = 0u;
    if (!expect_object(raw_answers, &afields, &an, err)) return false;

    if (qn != an) {
        jev_err_set(err, 22, "answer key count mismatch");
        return false;
    }

    jev_json_t *safe = jev_json_obj();
    for (size_t i = 0u; i < qn; i++) {
        const jev_json_t *raw_a = need_n(raw_answers, qfields[i].key, qfields[i].key_len, err);
        if (!raw_a) {
            jev_json_free(safe);
            return false;
        }
        jev_json_t *checked = check_answer(qfields[i].val, raw_a, err);
        if (!checked) {
            jev_json_free(safe);
            return false;
        }
        jev_json_obj_push(safe, qfields[i].key, qfields[i].key_len, checked);
    }

    jev_json_t *usage_obj = jev_json_obj();
    jev_json_obj_push_c(usage_obj, "input_tokens", jev_json_clone(input_lex));
    jev_json_obj_push_c(usage_obj, "output_tokens", jev_json_clone(output_lex));

    jev_json_t *normalized = jev_json_obj();
    jev_json_obj_push_c(normalized, "model", jev_json_clone(m));
    jev_json_obj_push_c(normalized, "answers", safe);
    jev_json_obj_push_c(normalized, "usage", usage_obj);

    if (out) {
        out->value = normalized;
        out->input_tokens = input;
        out->output_tokens = output;
    } else {
        jev_json_free(normalized);
    }
    return true;
}

void jev_wire_reply_free(jev_wire_reply_t *r) {
    if (!r) return;
    jev_json_free(r->value);
    r->value = NULL;
    r->input_tokens = 0u;
    r->output_tokens = 0u;
}

bool jev_wire_reply(const char *text, size_t len, const jev_json_t *req,
                    jev_wire_reply_t *out, jev_err_t *err) {
    if (out) {
        out->value = NULL;
        out->input_tokens = 0u;
        out->output_tokens = 0u;
    }
    if (!check_request(req, err)) return false;
    jev_json_t *value = NULL;
    if (!jev_codec_read(text, len, &value, err)) return false;
    bool ok = normalize_reply(value, req, out, err);
    jev_json_free(value);
    return ok;
}

bool jev_wire_response(const char *text, size_t len, const jev_json_t *req,
                       jev_json_t **out, jev_err_t *err) {
    if (out) *out = NULL;
    jev_wire_reply_t r;
    if (!jev_wire_reply(text, len, req, &r, err)) return false;
    if (out) {
        *out = r.value;
    } else {
        jev_json_free(r.value);
    }
    return true;
}

bool jev_wire_reply_usage(const jev_wire_reply_t *r, uint64_t *out_in, uint64_t *out_out,
                          jev_err_t *err) {
    if (!r || !r->value) {
        jev_err_set(err, 22, "invalid JSON value");
        return false;
    }
    if (!jev_codec_validate(r->value, err)) return false;
    if (out_in) *out_in = r->input_tokens;
    if (out_out) *out_out = r->output_tokens;
    return true;
}
