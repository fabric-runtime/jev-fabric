#include "jev_codec.h"
#include "jev_text.h"

#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * JSON AST Constructors, Accessors, Clone, Equality & Lifecycle
 * ========================================================================= */

static jev_json_t *json_alloc(jev_json_kind_t kind) {
    jev_json_t *v = (jev_json_t *)jev_xcalloc(1u, sizeof(jev_json_t));
    v->kind = kind;
    return v;
}

static jev_json_t *json_str_take(char *owned, size_t len) {
    jev_json_t *v = json_alloc(JEV_JSON_STR);
    v->u.s.ptr = owned ? owned : jev_xstrndup("", 0u);
    v->u.s.len = owned ? len : 0u;
    return v;
}

static jev_json_t *json_num_take(char *owned, size_t len) {
    jev_json_t *v = json_alloc(JEV_JSON_NUM);
    v->u.s.ptr = owned ? owned : jev_xstrndup("", 0u);
    v->u.s.len = owned ? len : 0u;
    return v;
}

static void json_obj_push_take(jev_json_t *obj, char *key, size_t key_len, jev_json_t *val) {
    if (!obj || obj->kind != JEV_JSON_OBJ) {
        free(key);
        jev_json_free(val);
        return;
    }
    if (obj->u.obj.len == obj->u.obj.cap) {
        size_t next = obj->u.obj.cap > 0u ? obj->u.obj.cap * 2u : 4u;
        obj->u.obj.fields = (jev_json_member_t *)jev_xrealloc(
            obj->u.obj.fields, next * sizeof(jev_json_member_t));
        obj->u.obj.cap = next;
    }
    jev_json_member_t *m = &obj->u.obj.fields[obj->u.obj.len++];
    m->key = key ? key : jev_xstrndup("", 0u);
    m->key_len = key ? key_len : 0u;
    m->val = val;
}

jev_json_t *jev_json_null(void) {
    return json_alloc(JEV_JSON_NULL);
}

jev_json_t *jev_json_bool(bool b) {
    jev_json_t *v = json_alloc(JEV_JSON_BOOL);
    v->u.b = b;
    return v;
}

jev_json_t *jev_json_num(const char *lex, size_t len) {
    return json_num_take(jev_xstrndup(lex ? lex : "", lex ? len : 0u), lex ? len : 0u);
}

jev_json_t *jev_json_num_c(const char *lex) {
    if (!lex) return jev_json_num("", 0u);
    return jev_json_num(lex, strlen(lex));
}

jev_json_t *jev_json_num_u64(uint64_t val) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_buf_append_u64(&b, val);
    size_t n = 0u;
    char *s = jev_buf_take(&b, &n);
    return json_num_take(s, n);
}

jev_json_t *jev_json_num_i64(int64_t val) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_buf_append_i64(&b, val);
    size_t n = 0u;
    char *s = jev_buf_take(&b, &n);
    return json_num_take(s, n);
}

jev_json_t *jev_json_str(const char *s, size_t len) {
    return json_str_take(jev_xstrndup(s ? s : "", s ? len : 0u), s ? len : 0u);
}

jev_json_t *jev_json_str_c(const char *s) {
    if (!s) return jev_json_str("", 0u);
    return jev_json_str(s, strlen(s));
}

jev_json_t *jev_json_arr(void) {
    return json_alloc(JEV_JSON_ARR);
}

jev_json_t *jev_json_obj(void) {
    return json_alloc(JEV_JSON_OBJ);
}

void jev_json_arr_push(jev_json_t *arr, jev_json_t *item) {
    if (!arr || arr->kind != JEV_JSON_ARR) {
        jev_json_free(item);
        return;
    }
    if (arr->u.arr.len == arr->u.arr.cap) {
        size_t next = arr->u.arr.cap > 0u ? arr->u.arr.cap * 2u : 4u;
        arr->u.arr.items = (jev_json_t **)jev_xrealloc(
            arr->u.arr.items, next * sizeof(jev_json_t *));
        arr->u.arr.cap = next;
    }
    arr->u.arr.items[arr->u.arr.len++] = item;
}

void jev_json_obj_push(jev_json_t *obj, const char *key, size_t key_len, jev_json_t *val) {
    char *owned = jev_xstrndup(key ? key : "", key ? key_len : 0u);
    json_obj_push_take(obj, owned, key ? key_len : 0u, val);
}

void jev_json_obj_push_c(jev_json_t *obj, const char *key, jev_json_t *val) {
    size_t klen = key ? strlen(key) : 0u;
    jev_json_obj_push(obj, key ? key : "", klen, val);
}

jev_json_t *jev_json_clone(const jev_json_t *v) {
    if (!v) return NULL;
    switch (v->kind) {
        case JEV_JSON_NULL:
            return jev_json_null();
        case JEV_JSON_BOOL:
            return jev_json_bool(v->u.b);
        case JEV_JSON_NUM:
            return jev_json_num(v->u.s.ptr, v->u.s.len);
        case JEV_JSON_STR:
            return jev_json_str(v->u.s.ptr, v->u.s.len);
        case JEV_JSON_ARR: {
            jev_json_t *arr = jev_json_arr();
            if (v->u.arr.len > 0u) {
                arr->u.arr.items = (jev_json_t **)jev_xmalloc(
                    v->u.arr.len * sizeof(jev_json_t *));
                arr->u.arr.cap = v->u.arr.len;
                arr->u.arr.len = v->u.arr.len;
                for (size_t i = 0u; i < v->u.arr.len; i++) {
                    arr->u.arr.items[i] = jev_json_clone(v->u.arr.items[i]);
                }
            }
            return arr;
        }
        case JEV_JSON_OBJ: {
            jev_json_t *obj = jev_json_obj();
            if (v->u.obj.len > 0u) {
                obj->u.obj.fields = (jev_json_member_t *)jev_xmalloc(
                    v->u.obj.len * sizeof(jev_json_member_t));
                obj->u.obj.cap = v->u.obj.len;
                obj->u.obj.len = v->u.obj.len;
                for (size_t i = 0u; i < v->u.obj.len; i++) {
                    const jev_json_member_t *src = &v->u.obj.fields[i];
                    jev_json_member_t *dst = &obj->u.obj.fields[i];
                    dst->key = jev_xstrndup(src->key, src->key_len);
                    dst->key_len = src->key_len;
                    dst->val = jev_json_clone(src->val);
                }
            }
            return obj;
        }
    }
    return NULL;
}

bool jev_json_eq(const jev_json_t *a, const jev_json_t *b) {
    if (a == b) return true;
    if (!a || !b || a->kind != b->kind) return false;
    switch (a->kind) {
        case JEV_JSON_NULL:
            return true;
        case JEV_JSON_BOOL:
            return a->u.b == b->u.b;
        case JEV_JSON_NUM:
        case JEV_JSON_STR:
            return a->u.s.len == b->u.s.len
                && (a->u.s.len == 0u || memcmp(a->u.s.ptr, b->u.s.ptr, a->u.s.len) == 0);
        case JEV_JSON_ARR:
            if (a->u.arr.len != b->u.arr.len) return false;
            for (size_t i = 0u; i < a->u.arr.len; i++) {
                if (!jev_json_eq(a->u.arr.items[i], b->u.arr.items[i])) return false;
            }
            return true;
        case JEV_JSON_OBJ:
            if (a->u.obj.len != b->u.obj.len) return false;
            for (size_t i = 0u; i < a->u.obj.len; i++) {
                const jev_json_member_t *ma = &a->u.obj.fields[i];
                const jev_json_member_t *mb = &b->u.obj.fields[i];
                if (ma->key_len != mb->key_len) return false;
                if (ma->key_len > 0u && memcmp(ma->key, mb->key, ma->key_len) != 0) return false;
                if (!jev_json_eq(ma->val, mb->val)) return false;
            }
            return true;
    }
    return false;
}

void jev_json_free(jev_json_t *v) {
    if (!v) return;
    size_t cap = 16u;
    size_t top = 0u;
    jev_json_t **stk = (jev_json_t **)jev_xmalloc(cap * sizeof(jev_json_t *));
    stk[top++] = v;
    while (top > 0u) {
        jev_json_t *cur = stk[--top];
        if (!cur) continue;
        switch (cur->kind) {
            case JEV_JSON_NULL:
            case JEV_JSON_BOOL:
                break;
            case JEV_JSON_NUM:
            case JEV_JSON_STR:
                free(cur->u.s.ptr);
                break;
            case JEV_JSON_ARR:
                if (top + cur->u.arr.len > cap) {
                    while (cap < top + cur->u.arr.len) cap *= 2u;
                    stk = (jev_json_t **)jev_xrealloc(stk, cap * sizeof(jev_json_t *));
                }
                for (size_t i = 0u; i < cur->u.arr.len; i++) {
                    if (cur->u.arr.items[i]) stk[top++] = cur->u.arr.items[i];
                }
                free(cur->u.arr.items);
                break;
            case JEV_JSON_OBJ:
                if (top + cur->u.obj.len > cap) {
                    while (cap < top + cur->u.obj.len) cap *= 2u;
                    stk = (jev_json_t **)jev_xrealloc(stk, cap * sizeof(jev_json_t *));
                }
                for (size_t i = 0u; i < cur->u.obj.len; i++) {
                    free(cur->u.obj.fields[i].key);
                    if (cur->u.obj.fields[i].val) stk[top++] = cur->u.obj.fields[i].val;
                }
                free(cur->u.obj.fields);
                break;
        }
        free(cur);
    }
    free(stk);
}

const jev_json_t *jev_json_find_field_n(const jev_json_member_t *fields, size_t n,
                                        const char *key, size_t key_len) {
    if (!fields || (!key && key_len > 0u)) return NULL;
    for (size_t i = 0u; i < n; i++) {
        if (fields[i].key_len == key_len
            && (key_len == 0u || memcmp(fields[i].key, key, key_len) == 0)) {
            return fields[i].val;
        }
    }
    return NULL;
}

const jev_json_t *jev_json_find_field(const jev_json_member_t *fields, size_t n, const char *key) {
    if (!key) return NULL;
    return jev_json_find_field_n(fields, n, key, strlen(key));
}

const jev_json_t *jev_json_field_n(const jev_json_t *v, const char *key, size_t key_len) {
    if (!v || v->kind != JEV_JSON_OBJ) return NULL;
    return jev_json_find_field_n(v->u.obj.fields, v->u.obj.len, key, key_len);
}

const jev_json_t *jev_json_field(const jev_json_t *v, const char *key) {
    if (!v || v->kind != JEV_JSON_OBJ || !key) return NULL;
    return jev_json_find_field_n(v->u.obj.fields, v->u.obj.len, key, strlen(key));
}

bool jev_json_text(const jev_json_t *v, jev_str_t *out) {
    if (!v || v->kind != JEV_JSON_STR) return false;
    if (out) *out = jev_str_make(v->u.s.ptr, v->u.s.len);
    return true;
}

const char *jev_json_text_c(const jev_json_t *v) {
    if (!v || v->kind != JEV_JSON_STR) return NULL;
    return v->u.s.ptr ? v->u.s.ptr : "";
}

/* =========================================================================
 * Strict RFC 8259 JSON Parser (exact port of codec.rs)
 * ========================================================================= */

typedef enum num_state {
    NUM_MINUS = 0,
    NUM_ZERO  = 1,
    NUM_INT   = 2,
    NUM_DOT   = 3,
    NUM_FRAC  = 4,
    NUM_E     = 5,
    NUM_ESIGN = 6,
    NUM_EXP   = 7,
} num_state_t;

typedef enum parse_need {
    NEED_VAL   = 0,
    NEED_KEY   = 1,
    NEED_COLON = 2,
    NEED_AFTER = 3,
    NEED_END   = 4,
} parse_need_t;

typedef enum parse_mode {
    MODE_NEED = 0,
    MODE_STR  = 1,
    MODE_NUM  = 2,
    MODE_LIT  = 3,
} parse_mode_t;

typedef enum lit_kind {
    LIT_NULL  = 0,
    LIT_TRUE  = 1,
    LIT_FALSE = 2,
} lit_kind_t;

typedef enum frame_kind {
    FRAME_ARR = 0,
    FRAME_OBJ = 1,
    FRAME_KEY = 2,
} frame_kind_t;

typedef struct parse_frame {
    jev_json_t *node;
    char *key;
    size_t key_len;
    frame_kind_t kind;
    uint8_t _pad[4];
} parse_frame_t;

typedef struct json_parser {
    parse_frame_t *stk;
    size_t stk_len;
    size_t stk_cap;
    jev_json_t *end;
    const char *want;
    size_t want_len;
    size_t wi;
    jev_buf_t buf;
    jev_buf_t lex;
    parse_mode_t mode;
    parse_need_t need;
    num_state_t st;
    lit_kind_t lit;
    uint32_t hexv;
    uint32_t high;
    uint8_t hex;
    bool esc;
    bool as_key;
    uint8_t _pad[5];
} json_parser_t;

static inline bool is_ws(uint32_t c) {
    return c == 32u || c == 9u || c == 10u || c == 13u;
}

static inline bool is_digit(uint32_t c) {
    return c >= 48u && c <= 57u;
}

static inline bool is_e(uint32_t c) {
    return c == 101u || c == 69u;
}

static inline bool is_high_surr(uint32_t c) {
    return c >= 0xD800u && c <= 0xDBFFu;
}

static inline bool is_low_surr(uint32_t c) {
    return c >= 0xDC00u && c <= 0xDFFFu;
}

static inline bool hex_val(uint32_t c, uint32_t *out) {
    if (c >= 97u && c <= 102u) {
        *out = c - 87u;
        return true;
    }
    if (c >= 65u && c <= 70u) {
        *out = c - 55u;
        return true;
    }
    if (c >= 48u && c <= 57u) {
        *out = c - 48u;
        return true;
    }
    return false;
}

static inline bool esc_read(uint32_t c, char *out) {
    switch (c) {
        case 34u:  *out = '"';    return true;
        case 92u:  *out = '\\';   return true;
        case 47u:  *out = '/';    return true;
        case 110u: *out = '\n';   return true;
        case 114u: *out = '\r';   return true;
        case 116u: *out = '\t';   return true;
        case 98u:  *out = '\x08'; return true;
        case 102u: *out = '\x0C'; return true;
        default: return false;
    }
}

static inline bool can_end(num_state_t st) {
    return st == NUM_ZERO || st == NUM_INT || st == NUM_FRAC || st == NUM_EXP;
}

static inline bool num_cont(num_state_t st, uint32_t c) {
    switch (st) {
        case NUM_MINUS: return is_digit(c);
        case NUM_ZERO:  return c == 46u || is_e(c);
        case NUM_INT:   return is_digit(c) || c == 46u || is_e(c);
        case NUM_DOT:   return is_digit(c);
        case NUM_FRAC:  return is_digit(c) || is_e(c);
        case NUM_E:     return is_digit(c) || c == 45u || c == 43u;
        case NUM_ESIGN: return is_digit(c);
        case NUM_EXP:   return is_digit(c);
    }
    return false;
}

static inline num_state_t num_next(num_state_t st, uint32_t c) {
    switch (st) {
        case NUM_MINUS: return (c == 48u) ? NUM_ZERO : NUM_INT;
        case NUM_ZERO:  return (c == 46u) ? NUM_DOT : NUM_E;
        case NUM_INT:
            if (is_digit(c)) return NUM_INT;
            if (c == 46u) return NUM_DOT;
            return NUM_E;
        case NUM_DOT:   return NUM_FRAC;
        case NUM_FRAC:  return is_digit(c) ? NUM_FRAC : NUM_E;
        case NUM_E:     return is_digit(c) ? NUM_EXP : NUM_ESIGN;
        case NUM_ESIGN: return NUM_EXP;
        case NUM_EXP:   return NUM_EXP;
    }
    return NUM_EXP;
}

static void parser_init(json_parser_t *p) {
    memset(p, 0, sizeof(*p));
    p->mode = MODE_NEED;
    p->need = NEED_VAL;
    p->st = NUM_INT;
    p->lit = LIT_NULL;
    p->want = "";
    jev_buf_init(&p->buf);
    jev_buf_init(&p->lex);
}

static void parser_free(json_parser_t *p) {
    for (size_t i = 0u; i < p->stk_len; i++) {
        jev_json_free(p->stk[i].node);
        free(p->stk[i].key);
    }
    free(p->stk);
    jev_json_free(p->end);
    jev_buf_free(&p->buf);
    jev_buf_free(&p->lex);
}

static void parser_push_frame(json_parser_t *p, frame_kind_t kind, jev_json_t *node) {
    if (p->stk_len == p->stk_cap) {
        size_t next = p->stk_cap > 0u ? p->stk_cap * 2u : 16u;
        p->stk = (parse_frame_t *)jev_xrealloc(p->stk, next * sizeof(parse_frame_t));
        p->stk_cap = next;
    }
    parse_frame_t *f = &p->stk[p->stk_len++];
    f->node = node;
    f->key = NULL;
    f->key_len = 0u;
    f->kind = kind;
    f->_pad[0] = f->_pad[1] = f->_pad[2] = f->_pad[3] = 0u;
}

static bool parser_put(json_parser_t *p, int32_t pos, jev_json_t *v, jev_err_t *err) {
    if (p->stk_len == 0u) {
        p->mode = MODE_NEED;
        p->need = NEED_END;
        jev_json_free(p->end);
        p->end = v;
        return true;
    }
    parse_frame_t *top = &p->stk[p->stk_len - 1u];
    if (top->kind == FRAME_ARR) {
        jev_json_arr_push(top->node, v);
        p->mode = MODE_NEED;
        p->need = NEED_AFTER;
        return true;
    }
    if (top->kind == FRAME_KEY) {
        json_obj_push_take(top->node, top->key, top->key_len, v);
        top->key = NULL;
        top->key_len = 0u;
        top->kind = FRAME_OBJ;
        p->mode = MODE_NEED;
        p->need = NEED_AFTER;
        return true;
    }
    jev_json_free(v);
    jev_err_set(err, pos, "unexpected value");
    return false;
}

static bool parser_step_need(json_parser_t *p, int32_t pos, uint32_t c, jev_err_t *err) {
    switch (p->need) {
        case NEED_VAL:
            if (is_ws(c)) return true;
            if (c == 93u) {
                if (p->stk_len > 0u && p->stk[p->stk_len - 1u].kind == FRAME_ARR) {
                    jev_json_t *arr = p->stk[p->stk_len - 1u].node;
                    if (arr->u.arr.len == 0u) {
                        p->stk_len--;
                        return parser_put(p, pos, arr, err);
                    }
                    jev_err_set(err, pos, "trailing comma");
                    return false;
                }
                jev_err_set(err, pos, "unexpected ]");
                return false;
            }
            if (c == 91u) {
                parser_push_frame(p, FRAME_ARR, jev_json_arr());
                p->need = NEED_VAL;
                return true;
            }
            if (c == 123u) {
                parser_push_frame(p, FRAME_OBJ, jev_json_obj());
                p->need = NEED_KEY;
                return true;
            }
            if (c == 34u) {
                p->mode = MODE_STR;
                p->esc = false;
                p->hex = 0u;
                p->hexv = 0u;
                p->high = 0u;
                p->as_key = false;
                jev_buf_clear(&p->buf);
                return true;
            }
            if (c == 45u || is_digit(c)) {
                p->mode = MODE_NUM;
                jev_buf_clear(&p->lex);
                jev_buf_push(&p->lex, (char)c);
                if (c == 45u) {
                    p->st = NUM_MINUS;
                } else if (c == 48u) {
                    p->st = NUM_ZERO;
                } else {
                    p->st = NUM_INT;
                }
                return true;
            }
            if (c == 116u) {
                p->want = "rue";
                p->want_len = 3u;
                p->lit = LIT_TRUE;
            } else if (c == 102u) {
                p->want = "alse";
                p->want_len = 4u;
                p->lit = LIT_FALSE;
            } else if (c == 110u) {
                p->want = "ull";
                p->want_len = 3u;
                p->lit = LIT_NULL;
            } else {
                jev_err_set(err, pos, "unexpected char");
                return false;
            }
            p->mode = MODE_LIT;
            p->wi = 0u;
            return true;

        case NEED_KEY:
            if (is_ws(c)) return true;
            if (c == 125u) {
                if (p->stk_len > 0u && p->stk[p->stk_len - 1u].kind == FRAME_OBJ) {
                    jev_json_t *obj = p->stk[p->stk_len - 1u].node;
                    if (obj->u.obj.len == 0u) {
                        p->stk_len--;
                        return parser_put(p, pos, obj, err);
                    }
                    jev_err_set(err, pos, "trailing comma");
                    return false;
                }
                jev_err_set(err, pos, "unexpected }");
                return false;
            }
            if (c == 34u) {
                p->mode = MODE_STR;
                p->esc = false;
                p->hex = 0u;
                p->hexv = 0u;
                p->high = 0u;
                p->as_key = true;
                jev_buf_clear(&p->buf);
                return true;
            }
            jev_err_set(err, pos, "expected key");
            return false;

        case NEED_COLON:
            if (is_ws(c)) return true;
            if (c == 58u) {
                p->need = NEED_VAL;
                return true;
            }
            jev_err_set(err, pos, "expected colon");
            return false;

        case NEED_AFTER:
            if (is_ws(c)) return true;
            if (c == 44u) {
                if (p->stk_len > 0u) {
                    if (p->stk[p->stk_len - 1u].kind == FRAME_ARR) {
                        p->need = NEED_VAL;
                        return true;
                    }
                    if (p->stk[p->stk_len - 1u].kind == FRAME_OBJ) {
                        p->need = NEED_KEY;
                        return true;
                    }
                }
                jev_err_set(err, pos, "unexpected comma");
                return false;
            }
            if (c == 93u) {
                if (p->stk_len > 0u && p->stk[p->stk_len - 1u].kind == FRAME_ARR) {
                    jev_json_t *arr = p->stk[--p->stk_len].node;
                    return parser_put(p, pos, arr, err);
                }
                jev_err_set(err, pos, "unexpected ]");
                return false;
            }
            if (c == 125u) {
                if (p->stk_len > 0u && p->stk[p->stk_len - 1u].kind == FRAME_OBJ) {
                    jev_json_t *obj = p->stk[--p->stk_len].node;
                    return parser_put(p, pos, obj, err);
                }
                jev_err_set(err, pos, "unexpected }");
                return false;
            }
            jev_err_set(err, pos, "expected comma");
            return false;

        case NEED_END:
            if (is_ws(c)) return true;
            jev_err_set(err, pos, "trailing junk");
            return false;
    }
    return false;
}

static bool parser_end_string(json_parser_t *p, int32_t pos, jev_err_t *err) {
    size_t slen = 0u;
    char *s = jev_buf_take(&p->buf, &slen);
    if (p->as_key) {
        if (p->stk_len > 0u && p->stk[p->stk_len - 1u].kind == FRAME_OBJ) {
            parse_frame_t *top = &p->stk[p->stk_len - 1u];
            top->kind = FRAME_KEY;
            top->key = s;
            top->key_len = slen;
            p->mode = MODE_NEED;
            p->need = NEED_COLON;
            return true;
        }
        free(s);
        jev_err_set(err, pos, "bad key");
        return false;
    }
    return parser_put(p, pos, json_str_take(s, slen), err);
}

static void buf_push_cp(jev_buf_t *b, uint32_t cp) {
    uint8_t enc[4];
    size_t n = jev_text_utf8_encode(cp, enc);
    if (n > 0u) jev_buf_append(b, enc, n);
}

static bool parser_step_str(json_parser_t *p, int32_t pos, uint32_t c, jev_err_t *err) {
    if (p->esc) {
        if (c == 117u) {
            p->esc = false;
            p->hex = 4u;
            p->hexv = 0u;
            return true;
        }
        if (p->high != 0u) {
            jev_err_set(err, pos, "unpaired high surrogate");
            return false;
        }
        char ch = 0;
        if (!esc_read(c, &ch)) {
            jev_err_set(err, pos, "bad escape");
            return false;
        }
        p->esc = false;
        jev_buf_push(&p->buf, ch);
        return true;
    }
    if (p->hex != 0u) {
        uint32_t d = 0u;
        if (!hex_val(c, &d)) {
            jev_err_set(err, pos, "bad unicode escape");
            return false;
        }
        if (p->hex != 1u) {
            p->hex--;
            p->hexv = p->hexv * 16u + d;
            return true;
        }
        uint32_t code = p->hexv * 16u + d;
        p->hex = 0u;
        p->hexv = 0u;
        if (p->high == 0u) {
            if (is_low_surr(code)) {
                jev_err_set(err, pos, "unpaired low surrogate");
                return false;
            }
            if (is_high_surr(code)) {
                p->high = code;
            } else {
                buf_push_cp(&p->buf, code);
            }
            return true;
        }
        if (!is_low_surr(code)) {
            jev_err_set(err, pos, "unpaired high surrogate");
            return false;
        }
        uint32_t combined = 65536u + (p->high - 55296u) * 1024u + (code - 56320u);
        buf_push_cp(&p->buf, combined);
        p->high = 0u;
        return true;
    }
    if (p->high != 0u) {
        if (c == 92u) {
            p->esc = true;
            return true;
        }
        jev_err_set(err, pos, "unpaired high surrogate");
        return false;
    }
    if (c == 34u) {
        return parser_end_string(p, pos, err);
    }
    if (c == 92u) {
        p->esc = true;
        return true;
    }
    if (c < 32u) {
        jev_err_set(err, pos, "unescaped control");
        return false;
    }
    if (!jev_text_is_scalar(c)) {
        jev_err_set(err, pos, "invalid unicode scalar");
        return false;
    }
    buf_push_cp(&p->buf, c);
    return true;
}

bool jev_codec_parse(const char *text, size_t len, jev_json_t **out, jev_err_t *err) {
    if (out) *out = NULL;
    if (!text) len = 0u;

    json_parser_t p;
    parser_init(&p);

    const uint8_t *bytes = (const uint8_t *)text;
    size_t i = 0u;
    int32_t pos = 0;

    while (i < len) {
        uint32_t c = 0u;
        size_t w = jev_text_utf8_next(bytes + i, len - i, &c);
        if (w == 0u) {
            jev_err_set(err, pos, "invalid unicode scalar");
            parser_free(&p);
            return false;
        }
        i += w;

        bool ok = true;
        switch (p.mode) {
            case MODE_NEED:
                ok = parser_step_need(&p, pos, c, err);
                break;
            case MODE_STR:
                ok = parser_step_str(&p, pos, c, err);
                break;
            case MODE_NUM:
                if (num_cont(p.st, c)) {
                    jev_buf_push(&p.lex, (char)c);
                    p.st = num_next(p.st, c);
                } else {
                    if (!can_end(p.st)) {
                        jev_err_set(err, pos, "incomplete number");
                        ok = false;
                        break;
                    }
                    size_t nlen = 0u;
                    char *nlex = jev_buf_take(&p.lex, &nlen);
                    ok = parser_put(&p, pos, json_num_take(nlex, nlen), err);
                    if (ok) {
                        ok = parser_step_need(&p, pos, c, err);
                    }
                }
                break;
            case MODE_LIT:
                if (p.wi >= p.want_len || (uint32_t)(uint8_t)p.want[p.wi] != c) {
                    jev_err_set(err, pos, "bad literal");
                    ok = false;
                    break;
                }
                p.wi++;
                if (p.wi == p.want_len) {
                    jev_json_t *lv = (p.lit == LIT_TRUE) ? jev_json_bool(true)
                                   : (p.lit == LIT_FALSE) ? jev_json_bool(false)
                                   : jev_json_null();
                    ok = parser_put(&p, pos, lv, err);
                }
                break;
        }
        if (!ok) {
            parser_free(&p);
            return false;
        }
        pos++;
    }

    switch (p.mode) {
        case MODE_NUM: {
            if (!can_end(p.st)) {
                jev_err_set(err, pos, "bad number");
                parser_free(&p);
                return false;
            }
            size_t nlen = 0u;
            char *nlex = jev_buf_take(&p.lex, &nlen);
            if (!parser_put(&p, pos, json_num_take(nlex, nlen), err)) {
                parser_free(&p);
                return false;
            }
            if (p.need == NEED_END) {
                if (out) {
                    *out = p.end;
                    p.end = NULL;
                }
                parser_free(&p);
                return true;
            }
            jev_err_set(err, pos, "unexpected end");
            parser_free(&p);
            return false;
        }
        case MODE_NEED:
            if (p.need == NEED_END) {
                if (out) {
                    *out = p.end;
                    p.end = NULL;
                }
                parser_free(&p);
                return true;
            }
            jev_err_set(err, pos, "unexpected end");
            parser_free(&p);
            return false;
        case MODE_STR:
            jev_err_set(err, pos, "unterminated string");
            parser_free(&p);
            return false;
        case MODE_LIT:
            jev_err_set(err, pos, "unexpected end");
            parser_free(&p);
            return false;
    }
    parser_free(&p);
    return false;
}

/* =========================================================================
 * Strict JSON Writer (fuel-bounded)
 * ========================================================================= */

static const char CODEC_HEX[] = "0123456789abcdef";

void jev_codec_escape_into(jev_buf_t *out, const char *s, size_t len) {
    if (!out) return;
    if (!s) len = 0u;
    jev_buf_reserve(out, len + 2u);
    jev_buf_push(out, '"');
    for (size_t i = 0u; i < len; i++) {
        uint8_t c = (uint8_t)s[i];
        if (c == 34u) {
            jev_buf_append(out, "\\\"", 2u);
        } else if (c == 92u) {
            jev_buf_append(out, "\\\\", 2u);
        } else if (c == 10u) {
            jev_buf_append(out, "\\n", 2u);
        } else if (c == 13u) {
            jev_buf_append(out, "\\r", 2u);
        } else if (c == 9u) {
            jev_buf_append(out, "\\t", 2u);
        } else if (c == 8u) {
            jev_buf_append(out, "\\b", 2u);
        } else if (c == 12u) {
            jev_buf_append(out, "\\f", 2u);
        } else if (c < 32u) {
            char esc[6];
            esc[0] = '\\';
            esc[1] = 'u';
            esc[2] = '0';
            esc[3] = '0';
            esc[4] = CODEC_HEX[(c >> 4) & 0xFu];
            esc[5] = CODEC_HEX[c & 0xFu];
            jev_buf_append(out, esc, 6u);
        } else {
            jev_buf_push(out, (char)c);
        }
    }
    jev_buf_push(out, '"');
}

typedef enum write_job_kind {
    WJOB_STATIC_LIT = 0,
    WJOB_KEY_COLON  = 1,
    WJOB_VAL        = 2,
    WJOB_ARR        = 3,
    WJOB_OBJ        = 4,
} write_job_kind_t;

typedef struct write_job {
    union {
        const char *lit;
        struct {
            const char *key;
            size_t key_len;
        } kc;
        const jev_json_t *val;
        struct {
            jev_json_t *const *xs;
            size_t len;
            size_t i;
            bool first;
            uint8_t _pad[7];
        } arr;
        struct {
            const jev_json_member_t *fs;
            size_t len;
            size_t i;
            bool first;
            uint8_t _pad[7];
        } obj;
    } u;
    write_job_kind_t kind;
    uint8_t _pad[4];
} write_job_t;

static void wjob_push(write_job_t **jobs, size_t *len, size_t *cap, write_job_t job) {
    if (*len == *cap) {
        size_t next = *cap > 0u ? (*cap) * 2u : 32u;
        *jobs = (write_job_t *)jev_xrealloc(*jobs, next * sizeof(write_job_t));
        *cap = next;
    }
    (*jobs)[(*len)++] = job;
}

static void buf_move_into(jev_buf_t *dst, jev_buf_t *src) {
    if (!dst) {
        jev_buf_free(src);
        return;
    }
    jev_buf_free(dst);
    *dst = *src;
    jev_buf_init(src);
}

bool jev_codec_write_with_fuel(uint32_t fuel, const jev_json_t *v, jev_buf_t *out, jev_err_t *err) {
    if (!v) {
        jev_err_set(err, 22, "invalid JSON value");
        return false;
    }
    write_job_t *jobs = NULL;
    size_t jobs_len = 0u;
    size_t jobs_cap = 0u;

    write_job_t init_job = {0};
    init_job.kind = WJOB_VAL;
    init_job.u.val = v;
    wjob_push(&jobs, &jobs_len, &jobs_cap, init_job);

    jev_buf_t tmp;
    jev_buf_init(&tmp);

    while (jobs_len > 0u) {
        write_job_t h = jobs[--jobs_len];
        if (fuel == 0u) {
            free(jobs);
            jev_buf_free(&tmp);
            jev_err_set(err, 22, "JSON encoding work limit");
            return false;
        }
        fuel--;

        switch (h.kind) {
            case WJOB_STATIC_LIT:
                jev_buf_append_c(&tmp, h.u.lit);
                break;
            case WJOB_KEY_COLON:
                jev_codec_escape_into(&tmp, h.u.kc.key, h.u.kc.key_len);
                jev_buf_push(&tmp, ':');
                break;
            case WJOB_VAL: {
                const jev_json_t *x = h.u.val;
                if (!x) {
                    jev_buf_append(&tmp, "null", 4u);
                    break;
                }
                switch (x->kind) {
                    case JEV_JSON_NULL:
                        jev_buf_append(&tmp, "null", 4u);
                        break;
                    case JEV_JSON_BOOL:
                        if (x->u.b) {
                            jev_buf_append(&tmp, "true", 4u);
                        } else {
                            jev_buf_append(&tmp, "false", 5u);
                        }
                        break;
                    case JEV_JSON_NUM: {
                        jev_json_t *parsed = NULL;
                        bool ok = jev_codec_parse(x->u.s.ptr, x->u.s.len, &parsed, NULL);
                        bool is_num = ok && parsed && parsed->kind == JEV_JSON_NUM;
                        jev_json_free(parsed);
                        if (!is_num) {
                            free(jobs);
                            jev_buf_free(&tmp);
                            jev_err_set(err, 22, "invalid number lexeme");
                            return false;
                        }
                        jev_buf_append(&tmp, x->u.s.ptr, x->u.s.len);
                        break;
                    }
                    case JEV_JSON_STR:
                        jev_codec_escape_into(&tmp, x->u.s.ptr, x->u.s.len);
                        break;
                    case JEV_JSON_ARR: {
                        write_job_t close_j = {0};
                        close_j.kind = WJOB_STATIC_LIT;
                        close_j.u.lit = "]";
                        wjob_push(&jobs, &jobs_len, &jobs_cap, close_j);

                        write_job_t arr_j = {0};
                        arr_j.kind = WJOB_ARR;
                        arr_j.u.arr.xs = x->u.arr.items;
                        arr_j.u.arr.len = x->u.arr.len;
                        arr_j.u.arr.i = 0u;
                        arr_j.u.arr.first = true;
                        wjob_push(&jobs, &jobs_len, &jobs_cap, arr_j);

                        jev_buf_push(&tmp, '[');
                        break;
                    }
                    case JEV_JSON_OBJ: {
                        write_job_t close_j = {0};
                        close_j.kind = WJOB_STATIC_LIT;
                        close_j.u.lit = "}";
                        wjob_push(&jobs, &jobs_len, &jobs_cap, close_j);

                        write_job_t obj_j = {0};
                        obj_j.kind = WJOB_OBJ;
                        obj_j.u.obj.fs = x->u.obj.fields;
                        obj_j.u.obj.len = x->u.obj.len;
                        obj_j.u.obj.i = 0u;
                        obj_j.u.obj.first = true;
                        wjob_push(&jobs, &jobs_len, &jobs_cap, obj_j);

                        jev_buf_push(&tmp, '{');
                        break;
                    }
                }
                break;
            }
            case WJOB_ARR: {
                if (h.u.arr.i >= h.u.arr.len) {
                    break;
                }
                write_job_t next_j = h;
                next_j.u.arr.i = h.u.arr.i + 1u;
                next_j.u.arr.first = false;
                wjob_push(&jobs, &jobs_len, &jobs_cap, next_j);

                write_job_t val_j = {0};
                val_j.kind = WJOB_VAL;
                val_j.u.val = h.u.arr.xs[h.u.arr.i];
                wjob_push(&jobs, &jobs_len, &jobs_cap, val_j);

                if (!h.u.arr.first) {
                    jev_buf_push(&tmp, ',');
                }
                break;
            }
            case WJOB_OBJ: {
                if (h.u.obj.i >= h.u.obj.len) {
                    break;
                }
                const jev_json_member_t *m = &h.u.obj.fs[h.u.obj.i];
                write_job_t next_j = h;
                next_j.u.obj.i = h.u.obj.i + 1u;
                next_j.u.obj.first = false;
                wjob_push(&jobs, &jobs_len, &jobs_cap, next_j);

                write_job_t val_j = {0};
                val_j.kind = WJOB_VAL;
                val_j.u.val = m->val;
                wjob_push(&jobs, &jobs_len, &jobs_cap, val_j);

                write_job_t kc_j = {0};
                kc_j.kind = WJOB_KEY_COLON;
                kc_j.u.kc.key = m->key;
                kc_j.u.kc.key_len = m->key_len;
                wjob_push(&jobs, &jobs_len, &jobs_cap, kc_j);

                if (!h.u.obj.first) {
                    jev_buf_push(&tmp, ',');
                }
                break;
            }
        }
    }

    free(jobs);
    buf_move_into(out, &tmp);
    return true;
}

bool jev_codec_write(const jev_json_t *v, jev_buf_t *out, jev_err_t *err) {
    return jev_codec_write_with_fuel(131072u, v, out, err);
}

/* =========================================================================
 * Textual Scanner (depth, work & byte budget)
 * ========================================================================= */

static inline bool scan_opens(uint32_t c) {
    return c == 91u || c == 123u;
}

static inline bool scan_closes(uint32_t c) {
    return c == 93u || c == 125u;
}

static inline bool scan_structural(uint32_t c) {
    return c == 34u || c == 44u || c == 58u || scan_opens(c) || scan_closes(c);
}

void jev_codec_scan_init(jev_codec_scan_t *s) {
    if (!s) return;
    s->bytes = 0u;
    s->depth = 0u;
    s->work = 0u;
    s->max_depth = 0u;
    s->in_str = false;
    s->esc = false;
    s->ok = true;
    s->_pad[0] = 0u;
}

void jev_codec_scan_step(jev_codec_scan_t *s, uint32_t cp, bool wide) {
    if (!s) return;
    if (!jev_text_is_scalar(cp)) {
        s->ok = false;
    }
    s->bytes += jev_text_utf8_width(cp);
    if (s->in_str) {
        if (s->esc) {
            s->esc = false;
        } else {
            s->in_str = (cp != 34u);
            s->esc = (cp == 92u);
        }
        return;
    }
    s->in_str = (cp == 34u);
    s->esc = false;
    /* Wrapping u32 arithmetic: a close at depth 0 wraps past every limit. */
    uint32_t add = scan_opens(cp) ? 1u : 0u;
    uint32_t sub = scan_closes(cp) ? 1u : 0u;
    s->depth = s->depth + add - sub;
    if (s->depth > s->max_depth) {
        s->max_depth = s->depth;
    }
    bool counted = wide ? scan_structural(cp) : !is_ws(cp);
    if (counted) {
        s->work = s->work + 1u;
    }
}

bool jev_codec_scan_text(const char *text, size_t len, size_t bytes_limit, uint32_t work_limit,
                         const char *err_msg, jev_err_t *err) {
    if (!text) len = 0u;
    jev_codec_scan_t s;
    jev_codec_scan_init(&s);
    bool wide = work_limit > JEV_CODEC_WORK_MAX;
    size_t bytes = bytes_limit;
    const uint8_t *p = (const uint8_t *)text;
    size_t i = 0u;
    while (i < len) {
        uint32_t c = 0u;
        size_t w = jev_text_utf8_next(p + i, len - i, &c);
        if (w == 0u || !jev_text_is_scalar(c)) {
            jev_err_set(err, 22, "invalid Unicode scalar");
            return false;
        }
        size_t size = jev_text_utf8_width(c);
        if (bytes < size) {
            jev_err_set(err, 22, err_msg ? err_msg : "JSON byte limit");
            return false;
        }
        jev_codec_scan_step(&s, c, wide);
        if (s.depth > JEV_CODEC_DEPTH_MAX || s.work > work_limit) {
            jev_err_set(err, 22, "JSON depth/work limit");
            return false;
        }
        bytes -= size;
        i += w;
    }
    return true;
}

/* =========================================================================
 * AST Validator
 * ========================================================================= */

static bool string_cost(const char *s, size_t len, size_t budget, size_t *out_left, jev_err_t *err) {
    if (!s) len = 0u;
    const uint8_t *p = (const uint8_t *)s;
    size_t i = 0u;
    while (i < len) {
        uint32_t c = 0u;
        size_t w = jev_text_utf8_next(p + i, len - i, &c);
        if (w == 0u || !jev_text_is_scalar(c)) {
            jev_err_set(err, 22, "JSON string/byte limit");
            return false;
        }
        size_t width = jev_text_utf8_width(c);
        if (budget < width) {
            jev_err_set(err, 22, "JSON string/byte limit");
            return false;
        }
        budget -= width;
        i += w;
    }
    *out_left = budget;
    return true;
}

typedef enum valid_job_kind {
    VJOB_VAL    = 0,
    VJOB_ITEMS  = 1,
    VJOB_FIELDS = 2,
} valid_job_kind_t;

typedef struct valid_job {
    union {
        const jev_json_t *v;
        struct {
            jev_json_t *const *xs;
            size_t len;
            size_t i;
        } items;
        struct {
            const jev_json_member_t *fs;
            size_t len;
            size_t i;
        } fields;
    } u;
    valid_job_kind_t kind;
    uint32_t depth;
} valid_job_t;

static void vjob_push(valid_job_t **jobs, size_t *len, size_t *cap, valid_job_t job) {
    if (*len == *cap) {
        size_t next = *cap > 0u ? (*cap) * 2u : 32u;
        *jobs = (valid_job_t *)jev_xrealloc(*jobs, next * sizeof(valid_job_t));
        *cap = next;
    }
    (*jobs)[(*len)++] = job;
}

static bool valid_ast(uint32_t fuel, const jev_json_t *root, size_t bytes, size_t cost,
                      jev_err_t *err) {
    if (!root) {
        jev_err_set(err, 22, "invalid JSON value");
        return false;
    }
    valid_job_t *jobs = NULL;
    size_t jobs_len = 0u;
    size_t jobs_cap = 0u;

    valid_job_t init_j = {0};
    init_j.kind = VJOB_VAL;
    init_j.u.v = root;
    init_j.depth = 0u;
    vjob_push(&jobs, &jobs_len, &jobs_cap, init_j);

    while (jobs_len > 0u) {
        valid_job_t job = jobs[--jobs_len];
        if (fuel == 0u) {
            free(jobs);
            jev_err_set(err, 22, "JSON node limit");
            return false;
        }
        fuel--;

        switch (job.kind) {
            case VJOB_VAL: {
                const jev_json_t *v = job.u.v;
                if (!v) break;
                switch (v->kind) {
                    case JEV_JSON_NULL:
                    case JEV_JSON_BOOL:
                        break;
                    case JEV_JSON_STR:
                        if (!string_cost(v->u.s.ptr, v->u.s.len, bytes, &bytes, err)) {
                            free(jobs);
                            return false;
                        }
                        break;
                    case JEV_JSON_NUM: {
                        size_t left = 0u;
                        if (!string_cost(v->u.s.ptr, v->u.s.len, bytes, &left, err)) {
                            free(jobs);
                            return false;
                        }
                        if (jev_text_cp_length(v->u.s.ptr, v->u.s.len) > 1024u) {
                            free(jobs);
                            jev_err_set(err, 22, "JSON numeric lexeme limit");
                            return false;
                        }
                        jev_json_t *parsed = NULL;
                        if (!jev_codec_parse(v->u.s.ptr, v->u.s.len, &parsed, err)) {
                            free(jobs);
                            return false;
                        }
                        bool exact = parsed && parsed->kind == JEV_JSON_NUM
                                  && parsed->u.s.len == v->u.s.len
                                  && (v->u.s.len == 0u
                                      || memcmp(parsed->u.s.ptr, v->u.s.ptr, v->u.s.len) == 0);
                        jev_json_free(parsed);
                        if (!exact) {
                            free(jobs);
                            jev_err_set(err, 22, "invalid number lexeme");
                            return false;
                        }
                        bytes = left;
                        break;
                    }
                    case JEV_JSON_ARR: {
                        if (job.depth >= JEV_CODEC_DEPTH_MAX) {
                            free(jobs);
                            jev_err_set(err, 22, "JSON depth limit");
                            return false;
                        }
                        valid_job_t next_j = {0};
                        next_j.kind = VJOB_ITEMS;
                        next_j.u.items.xs = v->u.arr.items;
                        next_j.u.items.len = v->u.arr.len;
                        next_j.u.items.i = 0u;
                        next_j.depth = job.depth + 1u;
                        vjob_push(&jobs, &jobs_len, &jobs_cap, next_j);
                        break;
                    }
                    case JEV_JSON_OBJ: {
                        if (job.depth >= JEV_CODEC_DEPTH_MAX) {
                            free(jobs);
                            jev_err_set(err, 22, "JSON depth limit");
                            return false;
                        }
                        valid_job_t next_j = {0};
                        next_j.kind = VJOB_FIELDS;
                        next_j.u.fields.fs = v->u.obj.fields;
                        next_j.u.fields.len = v->u.obj.len;
                        next_j.u.fields.i = 0u;
                        next_j.depth = job.depth + 1u;
                        vjob_push(&jobs, &jobs_len, &jobs_cap, next_j);
                        break;
                    }
                }
                break;
            }
            case VJOB_ITEMS: {
                if (job.u.items.i >= job.u.items.len) {
                    break;
                }
                valid_job_t next_j = job;
                next_j.u.items.i = job.u.items.i + 1u;
                vjob_push(&jobs, &jobs_len, &jobs_cap, next_j);

                valid_job_t val_j = {0};
                val_j.kind = VJOB_VAL;
                val_j.u.v = job.u.items.xs[job.u.items.i];
                val_j.depth = job.depth;
                vjob_push(&jobs, &jobs_len, &jobs_cap, val_j);
                break;
            }
            case VJOB_FIELDS: {
                if (job.u.fields.i >= job.u.fields.len) {
                    break;
                }
                size_t idx = job.u.fields.i;
                const jev_json_member_t *fs = job.u.fields.fs;
                const jev_json_member_t *m = &fs[idx];

                size_t left = 0u;
                if (!string_cost(m->key, m->key_len, bytes, &left, err)) {
                    free(jobs);
                    return false;
                }
                size_t length = jev_text_cp_length(m->key, m->key_len);
                size_t count = idx;
                if (length > 256u || count >= 256u) {
                    free(jobs);
                    jev_err_set(err, 22, "JSON key limit");
                    return false;
                }
                size_t charge = (length + 1u) * (count + 1u);
                if (cost < charge) {
                    free(jobs);
                    jev_err_set(err, 22, "JSON key comparison limit");
                    return false;
                }
                for (size_t j = 0u; j < idx; j++) {
                    if (fs[j].key_len == m->key_len
                        && (m->key_len == 0u
                            || memcmp(fs[j].key, m->key, m->key_len) == 0)) {
                        free(jobs);
                        jev_err_set(err, 22, "duplicate JSON key");
                        return false;
                    }
                }
                valid_job_t next_j = job;
                next_j.u.fields.i = idx + 1u;
                vjob_push(&jobs, &jobs_len, &jobs_cap, next_j);

                valid_job_t val_j = {0};
                val_j.kind = VJOB_VAL;
                val_j.u.v = m->val;
                val_j.depth = job.depth;
                vjob_push(&jobs, &jobs_len, &jobs_cap, val_j);

                bytes = left;
                cost -= charge;
                break;
            }
        }
    }

    free(jobs);
    return true;
}

/* =========================================================================
 * Profile Limits & Public Read / Validate / Encode APIs
 * ========================================================================= */

static bool limit_valid(size_t bytes, jev_err_t *err) {
    if (bytes > JEV_CODEC_LARGE_BYTES_MAX) {
        jev_err_set(err, 22, "JSON limit exceeds 16 MiB");
        return false;
    }
    return true;
}

static bool profile_valid(size_t bytes, uint32_t work, jev_err_t *err) {
    if (!limit_valid(bytes, err)) return false;
    if (work > JEV_CODEC_PROFILE_WORK_MAX) {
        jev_err_setf(err, 22, "JSON profile work exceeds %u", JEV_CODEC_PROFILE_WORK_MAX);
        return false;
    }
    return true;
}

bool jev_codec_validate(const jev_json_t *v, jev_err_t *err) {
    return valid_ast(JEV_CODEC_WORK_MAX, v, JEV_CODEC_BYTES_MAX, JEV_CODEC_BYTES_MAX, err);
}

bool jev_codec_validate_with_limit(const jev_json_t *v, size_t bytes, jev_err_t *err) {
    if (!limit_valid(bytes, err)) return false;
    return valid_ast(JEV_CODEC_WORK_MAX, v, bytes, JEV_CODEC_BYTES_MAX, err);
}

bool jev_codec_validate_profile(const jev_json_t *v, size_t bytes, uint32_t work, jev_err_t *err) {
    if (!profile_valid(bytes, work, err)) return false;
    uint32_t cost32 = work * 32u;
    return valid_ast(work, v, bytes, (size_t)cost32, err);
}

bool jev_codec_read(const char *text, size_t len, jev_json_t **out, jev_err_t *err) {
    if (out) *out = NULL;
    if (!jev_codec_scan_text(text, len, JEV_CODEC_BYTES_MAX, JEV_CODEC_WORK_MAX,
                             "JSON exceeds 1 MiB", err)) {
        return false;
    }
    jev_json_t *val = NULL;
    if (!jev_codec_parse(text, len, &val, err)) {
        return false;
    }
    if (!valid_ast(JEV_CODEC_WORK_MAX, val, JEV_CODEC_BYTES_MAX, JEV_CODEC_BYTES_MAX, err)) {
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

bool jev_codec_read_with_limit(const char *text, size_t len, size_t bytes,
                               jev_json_t **out, jev_err_t *err) {
    if (out) *out = NULL;
    if (!limit_valid(bytes, err)) return false;
    if (!jev_codec_scan_text(text, len, bytes, JEV_CODEC_WORK_MAX, "JSON byte limit", err)) {
        return false;
    }
    jev_json_t *val = NULL;
    if (!jev_codec_parse(text, len, &val, err)) {
        return false;
    }
    if (!valid_ast(JEV_CODEC_WORK_MAX, val, bytes, JEV_CODEC_BYTES_MAX, err)) {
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

bool jev_codec_read_profile(const char *text, size_t len, size_t bytes, uint32_t work,
                            jev_json_t **out, jev_err_t *err) {
    if (out) *out = NULL;
    if (!profile_valid(bytes, work, err)) return false;
    if (!jev_codec_scan_text(text, len, bytes, work, "JSON byte limit", err)) {
        return false;
    }
    jev_json_t *val = NULL;
    if (!jev_codec_parse(text, len, &val, err)) {
        return false;
    }
    uint32_t cost32 = work * 32u;
    if (!valid_ast(work, val, bytes, (size_t)cost32, err)) {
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

bool jev_codec_encode(const jev_json_t *v, jev_buf_t *out, jev_err_t *err) {
    if (!valid_ast(JEV_CODEC_WORK_MAX, v, JEV_CODEC_BYTES_MAX, JEV_CODEC_BYTES_MAX, err)) {
        return false;
    }
    jev_buf_t tmp;
    jev_buf_init(&tmp);
    if (!jev_codec_write_with_fuel(131072u, v, &tmp, err)) {
        jev_buf_free(&tmp);
        return false;
    }
    if (!jev_codec_scan_text(tmp.data, tmp.len, JEV_CODEC_BYTES_MAX, JEV_CODEC_WORK_MAX,
                             "JSON exceeds 1 MiB", err)) {
        jev_buf_free(&tmp);
        return false;
    }
    buf_move_into(out, &tmp);
    return true;
}

bool jev_codec_encode_with_limit(const jev_json_t *v, size_t bytes, jev_buf_t *out,
                                 jev_err_t *err) {
    if (!limit_valid(bytes, err)) return false;
    if (!valid_ast(JEV_CODEC_WORK_MAX, v, bytes, JEV_CODEC_BYTES_MAX, err)) {
        return false;
    }
    jev_buf_t tmp;
    jev_buf_init(&tmp);
    if (!jev_codec_write_with_fuel(131072u, v, &tmp, err)) {
        jev_buf_free(&tmp);
        return false;
    }
    if (!jev_codec_scan_text(tmp.data, tmp.len, bytes, JEV_CODEC_WORK_MAX,
                             "JSON byte limit", err)) {
        jev_buf_free(&tmp);
        return false;
    }
    buf_move_into(out, &tmp);
    return true;
}

bool jev_codec_encode_profile(const jev_json_t *v, size_t bytes, uint32_t work,
                              jev_buf_t *out, jev_err_t *err) {
    if (!profile_valid(bytes, work, err)) return false;
    uint32_t cost32 = work * 32u;
    if (!valid_ast(work, v, bytes, (size_t)cost32, err)) {
        return false;
    }
    uint32_t fuel = (work > UINT32_MAX / 4u) ? UINT32_MAX : (work * 4u);
    if (fuel < 131072u) fuel = 131072u;

    jev_buf_t tmp;
    jev_buf_init(&tmp);
    if (!jev_codec_write_with_fuel(fuel, v, &tmp, err)) {
        jev_buf_free(&tmp);
        return false;
    }
    if (!jev_codec_scan_text(tmp.data, tmp.len, bytes, work, "JSON byte limit", err)) {
        jev_buf_free(&tmp);
        return false;
    }
    buf_move_into(out, &tmp);
    return true;
}

/* =========================================================================
 * Strict UTF-8 Decoding
 * ========================================================================= */

static bool utf8_decode(size_t fuel, const uint8_t *bytes, size_t len, const char *err_msg,
                        jev_buf_t *out, jev_err_t *err) {
    if (!bytes) len = 0u;
    uint8_t remaining = 0u;
    uint32_t code = 0u;
    uint32_t minimum = 0u;
    size_t init_cap = len < 4096u ? len : 4096u;

    jev_buf_t tmp;
    jev_buf_init_cap(&tmp, init_cap);

    for (size_t i = 0u; i < len; i++) {
        uint8_t b = bytes[i];
        if (fuel == 0u) {
            jev_buf_free(&tmp);
            jev_err_set(err, 22, err_msg);
            return false;
        }
        fuel--;
        if (remaining == 0u) {
            if (b < 128u) {
                jev_buf_push(&tmp, (char)b);
            } else {
                if (b < 194u || b > 244u) {
                    jev_buf_free(&tmp);
                    jev_err_set(err, 22, "invalid UTF-8 lead");
                    return false;
                }
                if (b < 224u) {
                    remaining = 1u;
                    code = (uint32_t)(b % 32u);
                    minimum = 128u;
                } else if (b < 240u) {
                    remaining = 2u;
                    code = (uint32_t)(b % 16u);
                    minimum = 2048u;
                } else {
                    remaining = 3u;
                    code = (uint32_t)(b % 8u);
                    minimum = 65536u;
                }
            }
        } else {
            if (b < 128u || b > 191u) {
                jev_buf_free(&tmp);
                jev_err_set(err, 22, "invalid UTF-8 continuation");
                return false;
            }
            code = code * 64u + (uint32_t)(b - 128u);
            remaining--;
            if (remaining == 0u) {
                if (code < minimum || !jev_text_is_scalar(code)) {
                    jev_buf_free(&tmp);
                    jev_err_set(err, 22, "noncanonical UTF-8 scalar");
                    return false;
                }
                buf_push_cp(&tmp, code);
            }
        }
    }
    if (remaining != 0u) {
        jev_buf_free(&tmp);
        jev_err_set(err, 22, "truncated UTF-8");
        return false;
    }
    buf_move_into(out, &tmp);
    return true;
}

bool jev_codec_decode_utf8(const uint8_t *bytes, size_t len, jev_buf_t *out, jev_err_t *err) {
    return utf8_decode(JEV_CODEC_BYTES_MAX, bytes, len, "UTF-8 exceeds 1 MiB", out, err);
}

bool jev_codec_decode_utf8_with_limit(const uint8_t *bytes, size_t len, size_t limit,
                                      jev_buf_t *out, jev_err_t *err) {
    if (!limit_valid(limit, err)) return false;
    return utf8_decode(limit, bytes, len, "UTF-8 byte limit", out, err);
}

bool jev_codec_read_bytes(const uint8_t *bytes, size_t len, jev_json_t **out, jev_err_t *err) {
    if (out) *out = NULL;
    jev_buf_t text;
    jev_buf_init(&text);
    if (!jev_codec_decode_utf8(bytes, len, &text, err)) {
        jev_buf_free(&text);
        return false;
    }
    bool ok = jev_codec_read(text.data, text.len, out, err);
    jev_buf_free(&text);
    return ok;
}

bool jev_codec_read_bytes_with_limit(const uint8_t *bytes, size_t len, size_t limit,
                                     jev_json_t **out, jev_err_t *err) {
    if (out) *out = NULL;
    jev_buf_t text;
    jev_buf_init(&text);
    if (!jev_codec_decode_utf8_with_limit(bytes, len, limit, &text, err)) {
        jev_buf_free(&text);
        return false;
    }
    bool ok = jev_codec_read_with_limit(text.data, text.len, limit, out, err);
    jev_buf_free(&text);
    return ok;
}

bool jev_codec_read_bytes_profile(const uint8_t *bytes, size_t len, size_t limit, uint32_t work,
                                  jev_json_t **out, jev_err_t *err) {
    if (out) *out = NULL;
    jev_buf_t text;
    jev_buf_init(&text);
    if (!jev_codec_decode_utf8_with_limit(bytes, len, limit, &text, err)) {
        jev_buf_free(&text);
        return false;
    }
    bool ok = jev_codec_read_profile(text.data, text.len, limit, work, out, err);
    jev_buf_free(&text);
    return ok;
}
