#ifndef JEV_BASE_H
#define JEV_BASE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* =========================================================================
 * Foundational Memory, String Buffer, String Vector & Error Types (ISO C23)
 * All structs ordered largest-alignment-first for zero -Wpadding warnings.
 * ========================================================================= */

void *jev_xmalloc(size_t n);
void *jev_xcalloc(size_t count, size_t size);
void *jev_xrealloc(void *ptr, size_t n);
char *jev_xstrdup(const char *s);
char *jev_xstrndup(const char *s, size_t n);

typedef struct jev_str {
    const char *ptr;
    size_t len;
} jev_str_t;

static inline jev_str_t jev_str_make(const char *p, size_t n) {
    jev_str_t s = { .ptr = p ? p : "", .len = p ? n : 0u };
    return s;
}

jev_str_t jev_str_c(const char *s);
bool jev_str_eq(jev_str_t a, jev_str_t b);
bool jev_str_eq_c(jev_str_t a, const char *b);
bool jev_str_starts_with(jev_str_t a, const char *prefix);
bool jev_str_ends_with(jev_str_t a, const char *suffix);
char *jev_str_dup(jev_str_t s);

typedef struct jev_buf {
    char *data;
    size_t len;
    size_t cap;
} jev_buf_t;

void jev_buf_init(jev_buf_t *b);
void jev_buf_init_cap(jev_buf_t *b, size_t cap);
void jev_buf_free(jev_buf_t *b);
void jev_buf_clear(jev_buf_t *b);
void jev_buf_reserve(jev_buf_t *b, size_t extra);
void jev_buf_push(jev_buf_t *b, char c);
void jev_buf_append(jev_buf_t *b, const void *src, size_t n);
void jev_buf_append_c(jev_buf_t *b, const char *s);
void jev_buf_append_str(jev_buf_t *b, jev_str_t s);
void jev_buf_append_u64(jev_buf_t *b, uint64_t v);
void jev_buf_append_i64(jev_buf_t *b, int64_t v);
void jev_buf_append_fmt(jev_buf_t *b, const char *fmt, ...);
const char *jev_buf_cstr(const jev_buf_t *b);
jev_str_t jev_buf_view(const jev_buf_t *b);
char *jev_buf_take(jev_buf_t *b, size_t *out_len);

typedef struct jev_strvec {
    char **items;
    size_t *lens;
    size_t len;
    size_t cap;
} jev_strvec_t;

void jev_strvec_init(jev_strvec_t *v);
void jev_strvec_free(jev_strvec_t *v);
void jev_strvec_push_n(jev_strvec_t *v, const char *s, size_t n);
void jev_strvec_push(jev_strvec_t *v, const char *s);
void jev_strvec_push_take(jev_strvec_t *v, char *owned, size_t n);
void jev_strvec_clone(const jev_strvec_t *src, jev_strvec_t *dst);
bool jev_strvec_contains(const jev_strvec_t *v, const char *s, size_t n);

typedef struct jev_err {
    char *message;
    int32_t code;
    bool has_err;
    uint8_t _pad[3];
} jev_err_t;

void jev_err_init(jev_err_t *e);
void jev_err_free(jev_err_t *e);
void jev_err_set(jev_err_t *e, int32_t code, const char *msg);
void jev_err_setf(jev_err_t *e, int32_t code, const char *fmt, ...);
void jev_err_set_take(jev_err_t *e, int32_t code, char *owned_msg);
void jev_err_move(jev_err_t *dst, jev_err_t *src);
void jev_err_clone(jev_err_t *dst, const jev_err_t *src);
const char *jev_err_msg(const jev_err_t *e);

typedef struct jev_died {
    char *stderr_text;
    int32_t exit_code;
    uint8_t _pad[4];
} jev_died_t;

jev_died_t jev_died_of(const jev_err_t *e);
void jev_died_free(jev_died_t *d);

#endif /* JEV_BASE_H */
