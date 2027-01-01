#include "jev_time_core.h"
#include "jev_text.h"

#include <string.h>

bool jev_time_read_u32(const char *s, size_t len, uint32_t *out) {
    if (!jev_text_is_ascii_digits(s, len)) {
        return false;
    }
    jev_str_t trimmed = jev_text_strip_leading_zeros(s, len);
    if (trimmed.len > 10u) {
        return false;
    }
    uint64_t n = 0u;
    for (size_t i = 0u; i < trimmed.len; i++) {
        n = n * 10u + (uint64_t)(trimmed.ptr[i] - '0');
    }
    if (n <= (uint64_t)UINT32_MAX) {
        if (out) *out = (uint32_t)n;
        return true;
    }
    return false;
}

bool jev_time_read_nat(const char *s, size_t len, uint64_t *out) {
    if (!jev_text_is_ascii_digits(s, len)) {
        return false;
    }
    jev_str_t t = jev_text_strip_leading_zeros(s, len);
    if (!(t.len < 15u || (t.len == 15u && memcmp(t.ptr, "281474976710655", 15u) <= 0))) {
        return false;
    }
    uint64_t n = 0u;
    for (size_t i = 0u; i < t.len; i++) {
        n = n * 10u + (uint64_t)(t.ptr[i] - '0');
    }
    if (out) *out = n;
    return true;
}

bool jev_time_parse(const char *raw, size_t len, uint64_t max_ms, uint64_t *out, jev_err_t *err) {
    jev_str_t t = jev_text_strip_leading_zeros(raw, len);
    if (jev_text_cp_length(t.ptr, t.len) > 8u) {
        jev_err_set(err, 2, JEV_TIME_TIMEOUT_ERROR);
        return false;
    }
    uint32_t v = 0u;
    if (!jev_time_read_u32(t.ptr, t.len, &v)) {
        jev_err_set(err, 2, JEV_TIME_TIMEOUT_ERROR);
        return false;
    }
    uint64_t ms = (uint64_t)v;
    if (ms >= 1u && ms <= max_ms) {
        if (out) *out = ms;
        return true;
    }
    jev_err_set(err, 2, JEV_TIME_TIMEOUT_ERROR);
    return false;
}

bool jev_time_config(const char *raw, size_t len, uint64_t fallback, uint64_t max_ms,
                     uint64_t *out, jev_err_t *err) {
    if (!raw || len == 0u) {
        if (out) *out = fallback;
        return true;
    }
    return jev_time_parse(raw, len, max_ms, out, err);
}

uint64_t jev_time_sub(uint64_t a, uint64_t b) {
    return (a > b) ? (a - b) : 0u;
}

uint64_t jev_time_remaining(jev_time_budget_t budget, uint64_t now) {
    return jev_time_sub(budget.duration, jev_time_sub(now, budget.started));
}

uint32_t jev_time_cap(uint64_t left, uint64_t local) {
    uint64_t m = (left < local) ? left : local;
    return (uint32_t)m;
}
