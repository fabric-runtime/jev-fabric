#include "jev_base.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void *jev_xmalloc(size_t n) {
    void *p = malloc(n > 0u ? n : 1u);
    if (!p) abort();
    return p;
}

void *jev_xcalloc(size_t count, size_t size) {
    void *p = calloc(count > 0u ? count : 1u, size > 0u ? size : 1u);
    if (!p) abort();
    return p;
}

void *jev_xrealloc(void *ptr, size_t n) {
    void *p = realloc(ptr, n > 0u ? n : 1u);
    if (!p) abort();
    return p;
}

char *jev_xstrndup(const char *s, size_t n) {
    char *p = (char *)jev_xmalloc(n + 1u);
    if (n > 0u && s) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

char *jev_xstrdup(const char *s) {
    if (!s) return jev_xstrndup("", 0u);
    return jev_xstrndup(s, strlen(s));
}

jev_str_t jev_str_c(const char *s) {
    if (!s) return jev_str_make("", 0u);
    return jev_str_make(s, strlen(s));
}

bool jev_str_eq(jev_str_t a, jev_str_t b) {
    return a.len == b.len && (a.len == 0u || memcmp(a.ptr, b.ptr, a.len) == 0);
}

bool jev_str_eq_c(jev_str_t a, const char *b) {
    return jev_str_eq(a, jev_str_c(b));
}

bool jev_str_starts_with(jev_str_t a, const char *prefix) {
    size_t plen = prefix ? strlen(prefix) : 0u;
    return a.len >= plen && (plen == 0u || memcmp(a.ptr, prefix, plen) == 0);
}

bool jev_str_ends_with(jev_str_t a, const char *suffix) {
    size_t slen = suffix ? strlen(suffix) : 0u;
    return a.len >= slen && (slen == 0u || memcmp(a.ptr + (a.len - slen), suffix, slen) == 0);
}

char *jev_str_dup(jev_str_t s) {
    return jev_xstrndup(s.ptr, s.len);
}

void jev_buf_init(jev_buf_t *b) {
    b->data = NULL;
    b->len = 0u;
    b->cap = 0u;
}

void jev_buf_init_cap(jev_buf_t *b, size_t cap) {
    jev_buf_init(b);
    if (cap > 0u) jev_buf_reserve(b, cap);
}

void jev_buf_free(jev_buf_t *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0u;
    b->cap = 0u;
}

void jev_buf_clear(jev_buf_t *b) {
    b->len = 0u;
    if (b->data) b->data[0] = '\0';
}

void jev_buf_reserve(jev_buf_t *b, size_t extra) {
    if (extra > SIZE_MAX - b->len - 1u) abort();
    size_t need = b->len + extra + 1u;
    if (need <= b->cap) return;
    size_t next = b->cap > 0u ? b->cap : 32u;
    while (next < need) {
        if (next > SIZE_MAX / 2u) {
            next = need;
            break;
        }
        next *= 2u;
    }
    b->data = (char *)jev_xrealloc(b->data, next);
    b->cap = next;
    b->data[b->len] = '\0';
}

void jev_buf_push(jev_buf_t *b, char c) {
    jev_buf_reserve(b, 1u);
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
}

void jev_buf_append(jev_buf_t *b, const void *src, size_t n) {
    if (n == 0u || !src) return;
    jev_buf_reserve(b, n);
    memcpy(b->data + b->len, src, n);
    b->len += n;
    b->data[b->len] = '\0';
}

void jev_buf_append_c(jev_buf_t *b, const char *s) {
    if (!s) return;
    jev_buf_append(b, s, strlen(s));
}

void jev_buf_append_str(jev_buf_t *b, jev_str_t s) {
    jev_buf_append(b, s.ptr, s.len);
}

void jev_buf_append_u64(jev_buf_t *b, uint64_t v) {
    char tmp[32];
    size_t n = 0u;
    do {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v > 0u);
    jev_buf_reserve(b, n);
    for (size_t i = 0u; i < n; i++) {
        b->data[b->len++] = tmp[n - 1u - i];
    }
    b->data[b->len] = '\0';
}

void jev_buf_append_i64(jev_buf_t *b, int64_t v) {
    if (v < 0) {
        jev_buf_push(b, '-');
        uint64_t uv = (uint64_t)(-(v + 1)) + 1u;
        jev_buf_append_u64(b, uv);
    } else {
        jev_buf_append_u64(b, (uint64_t)v);
    }
}

void jev_buf_append_fmt(jev_buf_t *b, const char *fmt, ...) {
    va_list ap1, ap2;
    va_start(ap1, fmt);
    va_copy(ap2, ap1);
    int n = vsnprintf(NULL, 0, fmt, ap1);
    va_end(ap1);
    if (n <= 0) {
        va_end(ap2);
        return;
    }
    jev_buf_reserve(b, (size_t)n);
    vsnprintf(b->data + b->len, (size_t)n + 1u, fmt, ap2);
    va_end(ap2);
    b->len += (size_t)n;
}

const char *jev_buf_cstr(const jev_buf_t *b) {
    return (b && b->data) ? b->data : "";
}

jev_str_t jev_buf_view(const jev_buf_t *b) {
    return jev_str_make(jev_buf_cstr(b), b ? b->len : 0u);
}

char *jev_buf_take(jev_buf_t *b, size_t *out_len) {
    size_t n = b->len;
    char *p = b->data;
    if (!p) p = jev_xstrndup("", 0u);
    b->data = NULL;
    b->len = 0u;
    b->cap = 0u;
    if (out_len) *out_len = n;
    return p;
}

void jev_strvec_init(jev_strvec_t *v) {
    v->items = NULL;
    v->lens = NULL;
    v->len = 0u;
    v->cap = 0u;
}

void jev_strvec_free(jev_strvec_t *v) {
    for (size_t i = 0u; i < v->len; i++) {
        free(v->items[i]);
    }
    free(v->items);
    free(v->lens);
    v->items = NULL;
    v->lens = NULL;
    v->len = 0u;
    v->cap = 0u;
}

static void strvec_grow(jev_strvec_t *v) {
    if (v->len < v->cap) return;
    size_t next = v->cap > 0u ? v->cap * 2u : 8u;
    v->items = (char **)jev_xrealloc(v->items, next * sizeof(char *));
    v->lens = (size_t *)jev_xrealloc(v->lens, next * sizeof(size_t));
    v->cap = next;
}

void jev_strvec_push_take(jev_strvec_t *v, char *owned, size_t n) {
    strvec_grow(v);
    v->items[v->len] = owned ? owned : jev_xstrndup("", 0u);
    v->lens[v->len] = owned ? n : 0u;
    v->len++;
}

void jev_strvec_push_n(jev_strvec_t *v, const char *s, size_t n) {
    jev_strvec_push_take(v, jev_xstrndup(s, n), n);
}

void jev_strvec_push(jev_strvec_t *v, const char *s) {
    size_t n = s ? strlen(s) : 0u;
    jev_strvec_push_n(v, s ? s : "", n);
}

void jev_strvec_clone(const jev_strvec_t *src, jev_strvec_t *dst) {
    jev_strvec_init(dst);
    for (size_t i = 0u; i < src->len; i++) {
        jev_strvec_push_n(dst, src->items[i], src->lens[i]);
    }
}

bool jev_strvec_contains(const jev_strvec_t *v, const char *s, size_t n) {
    for (size_t i = 0u; i < v->len; i++) {
        if (v->lens[i] == n && (n == 0u || memcmp(v->items[i], s, n) == 0)) {
            return true;
        }
    }
    return false;
}

void jev_err_init(jev_err_t *e) {
    if (!e) return;
    e->message = NULL;
    e->code = 0;
    e->has_err = false;
    e->_pad[0] = e->_pad[1] = e->_pad[2] = 0u;
}

void jev_err_free(jev_err_t *e) {
    if (!e) return;
    free(e->message);
    e->message = NULL;
    e->code = 0;
    e->has_err = false;
}

void jev_err_set(jev_err_t *e, int32_t code, const char *msg) {
    if (!e) return;
    free(e->message);
    e->message = jev_xstrdup(msg ? msg : "");
    e->code = code;
    e->has_err = true;
}

void jev_err_setf(jev_err_t *e, int32_t code, const char *fmt, ...) {
    if (!e) return;
    va_list ap1, ap2;
    va_start(ap1, fmt);
    va_copy(ap2, ap1);
    int n = vsnprintf(NULL, 0, fmt, ap1);
    va_end(ap1);
    char *buf = (char *)jev_xmalloc((n > 0 ? (size_t)n : 0u) + 1u);
    if (n > 0) {
        vsnprintf(buf, (size_t)n + 1u, fmt, ap2);
    } else {
        buf[0] = '\0';
    }
    va_end(ap2);
    jev_err_set_take(e, code, buf);
}

void jev_err_set_take(jev_err_t *e, int32_t code, char *owned_msg) {
    if (!e) {
        free(owned_msg);
        return;
    }
    free(e->message);
    e->message = owned_msg ? owned_msg : jev_xstrdup("");
    e->code = code;
    e->has_err = true;
}

void jev_err_move(jev_err_t *dst, jev_err_t *src) {
    if (!src) return;
    if (!dst) {
        jev_err_free(src);
        return;
    }
    if (dst == src) return;
    free(dst->message);
    *dst = *src;
    src->message = NULL;
    src->code = 0;
    src->has_err = false;
}

void jev_err_clone(jev_err_t *dst, const jev_err_t *src) {
    if (!dst) return;
    if (!src || !src->has_err) {
        jev_err_free(dst);
        return;
    }
    jev_err_set(dst, src->code, src->message);
}

const char *jev_err_msg(const jev_err_t *e) {
    return (e && e->message) ? e->message : "";
}

jev_died_t jev_died_of(const jev_err_t *e) {
    jev_died_t d = {0};
    const char *msg = jev_err_msg(e);
    int32_t code = e ? e->code : 1;
    jev_buf_t b;
    jev_buf_init(&b);
    if (code >= 0 && code <= 255) {
        jev_buf_append_c(&b, msg);
        jev_buf_push(&b, '\n');
        d.exit_code = code;
    } else {
        jev_buf_append_c(&b, msg);
        jev_buf_append_c(&b, "\nbend: exit code must be in 0..255\n");
        d.exit_code = 1;
    }
    d.stderr_text = jev_buf_take(&b, NULL);
    return d;
}

void jev_died_free(jev_died_t *d) {
    if (!d) return;
    free(d->stderr_text);
    d->stderr_text = NULL;
    d->exit_code = 0;
}
