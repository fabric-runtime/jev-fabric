#ifndef JEV_WIRE_H
#define JEV_WIRE_H

#include "jev_codec.h"

#define JEV_WIRE_NAT_MAX UINT64_C(281474976710655) /* 2^48 - 1 */
#define JEV_WIRE_UNIT    UINT64_C(1000000000000)

typedef struct jev_decimal {
    uint64_t integer;
    uint64_t frac;
    uint8_t *tail;
    size_t tail_len;
} jev_decimal_t;

void jev_decimal_free(jev_decimal_t *d);
bool jev_decimal_of(const jev_json_t *v, uint64_t maximum, jev_decimal_t *out, jev_err_t *err);
jev_decimal_t jev_decimal_add(const jev_decimal_t *a, const jev_decimal_t *b);
bool jev_decimal_le(const jev_decimal_t *a, const jev_decimal_t *b);

typedef struct jev_wire_reply {
    jev_json_t *value;
    uint64_t input_tokens;
    uint64_t output_tokens;
} jev_wire_reply_t;

void jev_wire_reply_free(jev_wire_reply_t *r);

bool jev_wire_label(const char *s, size_t len, size_t limit);
bool jev_wire_validate_request(const jev_json_t *value, jev_err_t *err);
bool jev_wire_request(const char *text, size_t len, jev_json_t **out, jev_err_t *err);
bool jev_wire_body(const jev_json_t *value, const char *default_model,
                   jev_buf_t *out, jev_err_t *err);
bool jev_wire_scalar_of(const jev_json_t *value, size_t scale, uint64_t maximum,
                        uint64_t *out, jev_err_t *err);
bool jev_wire_usage(const jev_json_t *value, uint64_t *out_in, uint64_t *out_out, jev_err_t *err);
bool jev_wire_reply(const char *text, size_t len, const jev_json_t *req,
                    jev_wire_reply_t *out, jev_err_t *err);
bool jev_wire_response(const char *text, size_t len, const jev_json_t *req,
                       jev_json_t **out, jev_err_t *err);
bool jev_wire_reply_usage(const jev_wire_reply_t *r, uint64_t *out_in, uint64_t *out_out,
                          jev_err_t *err);

#endif /* JEV_WIRE_H */
