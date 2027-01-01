#ifndef JEV_CODEC_H
#define JEV_CODEC_H

#include "jev_base.h"

#define JEV_CODEC_BYTES_MAX        ((size_t)1048576u)
#define JEV_CODEC_DEPTH_MAX        ((uint32_t)64u)
#define JEV_CODEC_WORK_MAX         ((uint32_t)32768u)
#define JEV_CODEC_LARGE_BYTES_MAX  ((size_t)16777216u)
#define JEV_CODEC_PROFILE_WORK_MAX ((uint32_t)524288u)

typedef enum jev_json_kind {
    JEV_JSON_NULL = 0,
    JEV_JSON_BOOL = 1,
    JEV_JSON_NUM  = 2,
    JEV_JSON_STR  = 3,
    JEV_JSON_ARR  = 4,
    JEV_JSON_OBJ  = 5,
} jev_json_kind_t;

typedef struct jev_json jev_json_t;

typedef struct jev_json_member {
    char *key;
    size_t key_len;
    jev_json_t *val;
} jev_json_member_t;

struct jev_json {
    union {
        bool b;
        struct {
            char *ptr;
            size_t len;
        } s; /* used for STR and NUM (exact lexeme) */
        struct {
            jev_json_t **items;
            size_t len;
            size_t cap;
        } arr;
        struct {
            jev_json_member_t *fields;
            size_t len;
            size_t cap;
        } obj;
    } u;
    jev_json_kind_t kind;
    uint8_t _pad[4];
};

/* Constructors & lifecycle */
jev_json_t *jev_json_null(void);
jev_json_t *jev_json_bool(bool b);
jev_json_t *jev_json_num(const char *lex, size_t len);
jev_json_t *jev_json_num_c(const char *lex);
jev_json_t *jev_json_num_u64(uint64_t v);
jev_json_t *jev_json_num_i64(int64_t v);
jev_json_t *jev_json_str(const char *s, size_t len);
jev_json_t *jev_json_str_c(const char *s);
jev_json_t *jev_json_arr(void);
jev_json_t *jev_json_obj(void);
void jev_json_arr_push(jev_json_t *arr, jev_json_t *item);
void jev_json_obj_push(jev_json_t *obj, const char *key, size_t key_len, jev_json_t *val);
void jev_json_obj_push_c(jev_json_t *obj, const char *key, jev_json_t *val);
jev_json_t *jev_json_clone(const jev_json_t *v);
bool jev_json_eq(const jev_json_t *a, const jev_json_t *b);
void jev_json_free(jev_json_t *v);

/* Accessors */
const jev_json_t *jev_json_field(const jev_json_t *v, const char *key);
const jev_json_t *jev_json_field_n(const jev_json_t *v, const char *key, size_t key_len);
const jev_json_t *jev_json_find_field(const jev_json_member_t *fields, size_t n, const char *key);
const jev_json_t *jev_json_find_field_n(const jev_json_member_t *fields, size_t n,
                                        const char *key, size_t key_len);
bool jev_json_text(const jev_json_t *v, jev_str_t *out);
const char *jev_json_text_c(const jev_json_t *v);

/* Scanner state (exposed for formal law differential checks) */
typedef struct jev_codec_scan {
    size_t bytes;
    uint32_t depth;
    uint32_t work;
    uint32_t max_depth;
    bool in_str;
    bool esc;
    bool ok;
    uint8_t _pad[1];
} jev_codec_scan_t;

void jev_codec_scan_init(jev_codec_scan_t *s);
void jev_codec_scan_step(jev_codec_scan_t *s, uint32_t cp, bool wide);
bool jev_codec_scan_text(const char *text, size_t len, size_t bytes_limit, uint32_t work_limit,
                         const char *err_msg, jev_err_t *err);

/* Strict UTF-8 decoding */
bool jev_codec_decode_utf8(const uint8_t *bytes, size_t len, jev_buf_t *out, jev_err_t *err);
bool jev_codec_decode_utf8_with_limit(const uint8_t *bytes, size_t len, size_t limit,
                                      jev_buf_t *out, jev_err_t *err);

/* Strict JSON parsing, validation & encoding */
bool jev_codec_parse(const char *text, size_t len, jev_json_t **out, jev_err_t *err);
void jev_codec_escape_into(jev_buf_t *out, const char *s, size_t len);
bool jev_codec_write_with_fuel(uint32_t fuel, const jev_json_t *v, jev_buf_t *out, jev_err_t *err);
bool jev_codec_write(const jev_json_t *v, jev_buf_t *out, jev_err_t *err);

bool jev_codec_validate(const jev_json_t *v, jev_err_t *err);
bool jev_codec_validate_with_limit(const jev_json_t *v, size_t bytes, jev_err_t *err);
bool jev_codec_validate_profile(const jev_json_t *v, size_t bytes, uint32_t work, jev_err_t *err);

bool jev_codec_read(const char *text, size_t len, jev_json_t **out, jev_err_t *err);
bool jev_codec_read_with_limit(const char *text, size_t len, size_t bytes,
                               jev_json_t **out, jev_err_t *err);
bool jev_codec_read_profile(const char *text, size_t len, size_t bytes, uint32_t work,
                            jev_json_t **out, jev_err_t *err);

bool jev_codec_read_bytes(const uint8_t *bytes, size_t len, jev_json_t **out, jev_err_t *err);
bool jev_codec_read_bytes_with_limit(const uint8_t *bytes, size_t len, size_t limit,
                                     jev_json_t **out, jev_err_t *err);
bool jev_codec_read_bytes_profile(const uint8_t *bytes, size_t len, size_t limit, uint32_t work,
                                  jev_json_t **out, jev_err_t *err);

bool jev_codec_encode(const jev_json_t *v, jev_buf_t *out, jev_err_t *err);
bool jev_codec_encode_with_limit(const jev_json_t *v, size_t bytes, jev_buf_t *out, jev_err_t *err);
bool jev_codec_encode_profile(const jev_json_t *v, size_t bytes, uint32_t work,
                              jev_buf_t *out, jev_err_t *err);

#endif /* JEV_CODEC_H */
