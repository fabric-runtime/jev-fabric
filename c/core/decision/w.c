#include "jev_decision_core.h"

#include <stdlib.h>
#include <string.h>

void jev_dec_mantissa_free(jev_dec_mantissa_t *m) {
    if (!m) return;
    free(m->digits);
    m->digits = NULL;
    m->digits_len = 0u;
    m->fractional = 0u;
    m->negative = false;
}

const jev_json_t *jev_dec_w_field_n(const jev_json_t *value, const char *key, size_t key_len) {
    if (!value || value->kind != JEV_JSON_OBJ) return NULL;
    for (size_t i = 0u; i < value->u.obj.len; i++) {
        const jev_json_member_t *m = &value->u.obj.fields[i];
        if (m->key_len == key_len && (key_len == 0u || memcmp(m->key, key, key_len) == 0)) {
            return m->val;
        }
    }
    return NULL;
}

const jev_json_t *jev_dec_w_need_n(const jev_json_t *value, const char *key, size_t key_len,
                                   jev_err_t *err) {
    const jev_json_t *f = jev_dec_w_field_n(value, key, key_len);
    if (!f) {
        jev_err_set(err, 22, "missing wire field");
        return NULL;
    }
    return f;
}

const jev_json_t *jev_dec_w_need(const jev_json_t *value, const char *key, jev_err_t *err) {
    return jev_dec_w_need_n(value, key, key ? strlen(key) : 0u, err);
}

bool jev_dec_w_object(const jev_json_t *value, const jev_json_member_t **out_fields,
                      size_t *out_len, jev_err_t *err) {
    if (!value || value->kind != JEV_JSON_OBJ) {
        jev_err_set(err, 22, "expected wire object");
        return false;
    }
    if (out_fields) *out_fields = value->u.obj.fields;
    if (out_len) *out_len = value->u.obj.len;
    return true;
}

bool jev_dec_w_string(const jev_json_t *value, jev_str_t *out, jev_err_t *err) {
    if (!value || value->kind != JEV_JSON_STR) {
        jev_err_set(err, 22, "expected wire string");
        return false;
    }
    if (out) *out = jev_str_make(value->u.s.ptr, value->u.s.len);
    return true;
}

bool jev_dec_w_array(const jev_json_t *value, jev_json_t *const **out_items,
                     size_t *out_len, jev_err_t *err) {
    if (!value || value->kind != JEV_JSON_ARR) {
        jev_err_set(err, 22, "expected wire array");
        return false;
    }
    if (out_items) *out_items = value->u.arr.items;
    if (out_len) *out_len = value->u.arr.len;
    return true;
}

bool jev_dec_w_label(const char *s, size_t len, size_t limit) {
    return jev_wire_label(s, len, limit);
}

bool jev_dec_w_description(const jev_json_t *v) {
    if (!v) return false;
    return v->kind == JEV_JSON_STR || v->kind == JEV_JSON_ARR || v->kind == JEV_JSON_OBJ;
}

bool jev_dec_w_described_or_null(const jev_json_t *v) {
    if (!v) return false;
    return v->kind == JEV_JSON_NULL || jev_dec_w_description(v);
}

bool jev_dec_w_only(const jev_json_member_t *fields, size_t len,
                    const char *const *keys, size_t keys_len) {
    for (size_t i = 0u; i < len; i++) {
        bool found = false;
        for (size_t j = 0u; j < keys_len; j++) {
            size_t klen = strlen(keys[j]);
            if (fields[i].key_len == klen &&
                (klen == 0u || memcmp(fields[i].key, keys[j], klen) == 0)) {
                found = true;
                break;
            }
        }
        if (!found) return false;
    }
    return true;
}

bool jev_dec_w_named_n(const jev_json_member_t *fields, size_t len,
                       const char *key, size_t key_len) {
    for (size_t i = 0u; i < len; i++) {
        if (fields[i].key_len == key_len &&
            (key_len == 0u || memcmp(fields[i].key, key, key_len) == 0)) {
            return true;
        }
    }
    return false;
}

bool jev_dec_w_named(const jev_json_member_t *fields, size_t len, const char *key) {
    return jev_dec_w_named_n(fields, len, key, key ? strlen(key) : 0u);
}

jev_json_t *jev_dec_w_indexed(jev_json_t *const *items, size_t len) {
    jev_json_t *obj = jev_json_obj();
    jev_buf_t key;
    jev_buf_init(&key);
    for (size_t i = 0u; i < len; i++) {
        jev_buf_clear(&key);
        jev_buf_append_u64(&key, (uint64_t)i);
        jev_json_obj_push(obj, jev_buf_cstr(&key), key.len, jev_json_clone(items[i]));
    }
    jev_buf_free(&key);
    return obj;
}

bool jev_dec_w_noul_criteria(const jev_json_t *value, jev_err_t *err) {
    if (!value) return true;
    const jev_json_member_t *fields = NULL;
    size_t len = 0u;
    if (!jev_dec_w_object(value, &fields, &len, err)) return false;
    for (size_t i = 0u; i < len; i++) {
        bool ok_key = (fields[i].key_len == 4u && memcmp(fields[i].key, "true", 4u) == 0) ||
                      (fields[i].key_len == 5u && memcmp(fields[i].key, "false", 5u) == 0);
        if (!ok_key || !jev_dec_w_description(fields[i].val)) {
            jev_err_set(err, 22, "invalid Noul criteria");
            return false;
        }
    }
    return true;
}

bool jev_dec_w_question_kind(const char *kind, size_t kind_len, const jev_json_t *q,
                             jev_err_t *err) {
    if (kind_len == 6u && memcmp(kind, "choice", 6u) == 0) {
        const jev_json_t *crit = jev_dec_w_need(q, "criteria", err);
        if (!crit) return false;
        const jev_json_member_t *fields = NULL;
        size_t len = 0u;
        if (!jev_dec_w_object(crit, &fields, &len, err)) return false;
        if (len < 1u || len > 255u) {
            jev_err_set(err, 22, "invalid Choice criteria");
            return false;
        }
        for (size_t i = 0u; i < len; i++) {
            if (!jev_dec_w_label(fields[i].key, fields[i].key_len, 256u) ||
                !jev_dec_w_described_or_null(fields[i].val)) {
                jev_err_set(err, 22, "invalid Choice criteria");
                return false;
            }
        }
        return true;
    }
    if (kind_len == 5u && memcmp(kind, "score", 5u) == 0) {
        const jev_json_t *crit = jev_dec_w_need(q, "criteria", err);
        if (!crit) return false;
        jev_json_t *const *items = NULL;
        size_t len = 0u;
        if (!jev_dec_w_array(crit, &items, &len, err)) return false;
        if (len < 2u || len > 10u) {
            jev_err_set(err, 22, "invalid Score criteria");
            return false;
        }
        for (size_t i = 0u; i < len; i++) {
            if (!jev_dec_w_description(items[i])) {
                jev_err_set(err, 22, "invalid Score criteria");
                return false;
            }
        }
        return true;
    }
    if (kind_len == 4u && memcmp(kind, "noul", 4u) == 0) {
        return jev_dec_w_noul_criteria(jev_json_field(q, "criteria"), err);
    }
    jev_err_set(err, 22, "unknown Jev question type");
    return false;
}

bool jev_dec_w_model(const jev_json_t *value, jev_err_t *err) {
    jev_str_t s;
    if (!jev_dec_w_string(value, &s, err)) return false;
    if (!jev_dec_w_label(s.ptr, s.len, 128u)) {
        jev_err_set(err, 22, "invalid model label");
        return false;
    }
    return true;
}

bool jev_dec_w_scalar(const jev_json_t *value, size_t scale, uint64_t maximum,
                      uint64_t *out, jev_err_t *err) {
    return jev_wire_scalar_of(value, scale, maximum, out, err);
}

bool jev_dec_w_decimal(const jev_json_t *value, uint64_t maximum,
                       jev_decimal_t *out, jev_err_t *err) {
    return jev_decimal_of(value, maximum, out, err);
}

bool jev_dec_w_probability(const jev_json_t *value, jev_decimal_t *out, jev_err_t *err) {
    return jev_decimal_of(value, 1u, out, err);
}

bool jev_dec_w_probability_sum(const jev_json_member_t *expected, size_t expected_len,
                               const jev_json_t *actual, jev_decimal_t *out, jev_err_t *err) {
    jev_decimal_t sum = {0};
    for (size_t i = 0u; i < expected_len; i++) {
        const jev_json_t *val = jev_dec_w_need_n(actual, expected[i].key, expected[i].key_len, err);
        if (!val) {
            jev_decimal_free(&sum);
            return false;
        }
        jev_decimal_t p = {0};
        if (!jev_dec_w_probability(val, &p, err)) {
            jev_decimal_free(&sum);
            return false;
        }
        jev_decimal_t next = jev_decimal_add(&sum, &p);
        jev_decimal_free(&sum);
        jev_decimal_free(&p);
        sum = next;
    }
    *out = sum;
    return true;
}

bool jev_dec_w_ordered(const jev_json_member_t *expected, size_t expected_len,
                       const jev_json_t *actual, jev_json_t **out_obj, jev_err_t *err) {
    jev_json_t *obj = jev_json_obj();
    for (size_t i = 0u; i < expected_len; i++) {
        const jev_json_t *val = jev_dec_w_need_n(actual, expected[i].key, expected[i].key_len, err);
        if (!val) {
            jev_json_free(obj);
            return false;
        }
        jev_json_obj_push(obj, expected[i].key, expected[i].key_len, jev_json_clone(val));
    }
    *out_obj = obj;
    return true;
}

bool jev_dec_w_within_tolerance(const jev_decimal_t *sum) {
    jev_json_t *low_j = jev_json_num_c("0.98");
    jev_json_t *high_j = jev_json_num_c("1.02");
    jev_decimal_t low = {0};
    jev_decimal_t high = {0};
    jev_err_t err;
    jev_err_init(&err);
    bool ok = jev_decimal_of(low_j, 1u, &low, &err) &&
              jev_decimal_of(high_j, 2u, &high, &err) &&
              jev_decimal_le(&low, sum) &&
              jev_decimal_le(sum, &high);
    jev_decimal_free(&low);
    jev_decimal_free(&high);
    jev_json_free(low_j);
    jev_json_free(high_j);
    jev_err_free(&err);
    return ok;
}

bool jev_dec_w_decimal_le(const jev_decimal_t *a, const jev_decimal_t *b) {
    return jev_decimal_le(a, b);
}

jev_str_t jev_dec_w_zeros(const char *s, size_t len) {
    return jev_text_strip_leading_zeros(s, len);
}

void jev_dec_w_plain_mantissa(const char *s, size_t len, jev_dec_mantissa_t *out) {
    jev_buf_t digits;
    jev_buf_init_cap(&digits, len);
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
            jev_buf_push(&digits, ch);
            if (after) fractional++;
        }
    }
    out->digits = jev_buf_take(&digits, &out->digits_len);
    out->fractional = fractional;
    out->negative = negative;
    memset(out->_pad, 0, sizeof(out->_pad));
}

static bool exponent_digits(const char *s, size_t len, size_t *out, jev_err_t *err) {
    jev_str_t digits = jev_dec_w_zeros(s, len);
    if (digits.len > 4u) {
        jev_err_set(err, 22, "wire exponent limit");
        return false;
    }
    size_t n = 0u;
    for (size_t i = 0u; i < digits.len; i++) {
        unsigned char b = (unsigned char)digits.ptr[i];
        if (b < '0' || b > '9') {
            jev_err_set(err, 22, "wire integer overflow");
            return false;
        }
        n = n * 10u + (size_t)(b - '0');
    }
    if (n > 4096u) {
        jev_err_set(err, 22, "wire exponent limit");
        return false;
    }
    *out = n;
    return true;
}

bool jev_dec_w_exponent(const char *s, size_t len, jev_dec_exponent_t *out, jev_err_t *err) {
    if (len > 0u && s[0] == '-') {
        size_t down = 0u;
        if (!exponent_digits(s + 1, len - 1u, &down, err)) return false;
        out->up = 0u;
        out->down = down;
        return true;
    }
    if (len > 0u && s[0] == '+') {
        size_t up = 0u;
        if (!exponent_digits(s + 1, len - 1u, &up, err)) return false;
        out->up = up;
        out->down = 0u;
        return true;
    }
    size_t up = 0u;
    if (!exponent_digits(s, len, &up, err)) return false;
    out->up = up;
    out->down = 0u;
    return true;
}
