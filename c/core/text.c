#include "jev_text.h"

#include <string.h>

bool jev_text_is_scalar(uint32_t code) {
    return code <= 0x10FFFFu && !(code >= 0xD800u && code <= 0xDFFFu);
}

size_t jev_text_utf8_width(uint32_t code) {
    return 1u
         + (code >= 128u ? 1u : 0u)
         + (code >= 2048u ? 1u : 0u)
         + (code >= 65536u ? 1u : 0u);
}

size_t jev_text_utf8_encode(uint32_t code, uint8_t out[4]) {
    if (!jev_text_is_scalar(code)) {
        return 0u;
    }
    if (code < 0x80u) {
        out[0] = (uint8_t)code;
        return 1u;
    }
    if (code < 0x800u) {
        out[0] = (uint8_t)(0xC0u | (code >> 6));
        out[1] = (uint8_t)(0x80u | (code & 0x3Fu));
        return 2u;
    }
    if (code < 0x10000u) {
        out[0] = (uint8_t)(0xE0u | (code >> 12));
        out[1] = (uint8_t)(0x80u | ((code >> 6) & 0x3Fu));
        out[2] = (uint8_t)(0x80u | (code & 0x3Fu));
        return 3u;
    }
    out[0] = (uint8_t)(0xF0u | (code >> 18));
    out[1] = (uint8_t)(0x80u | ((code >> 12) & 0x3Fu));
    out[2] = (uint8_t)(0x80u | ((code >> 6) & 0x3Fu));
    out[3] = (uint8_t)(0x80u | (code & 0x3Fu));
    return 4u;
}

size_t jev_text_utf8_next(const uint8_t *s, size_t len, uint32_t *out_cp) {
    if (!s || len == 0u) {
        return 0u;
    }
    uint8_t b0 = s[0];
    if (b0 < 128u) {
        if (out_cp) *out_cp = (uint32_t)b0;
        return 1u;
    }
    if (b0 < 194u || b0 > 244u) {
        return 0u;
    }
    size_t rem = 0u;
    uint32_t code = 0u;
    uint32_t minimum = 0u;
    if (b0 < 224u) {
        rem = 1u;
        code = (uint32_t)(b0 % 32u);
        minimum = 128u;
    } else if (b0 < 240u) {
        rem = 2u;
        code = (uint32_t)(b0 % 16u);
        minimum = 2048u;
    } else {
        rem = 3u;
        code = (uint32_t)(b0 % 8u);
        minimum = 65536u;
    }
    if (len < 1u + rem) {
        return 0u;
    }
    for (size_t i = 1u; i <= rem; i++) {
        uint8_t bx = s[i];
        if (bx < 128u || bx > 191u) {
            return 0u;
        }
        code = code * 64u + (uint32_t)(bx - 128u);
    }
    if (code < minimum || !jev_text_is_scalar(code)) {
        return 0u;
    }
    if (out_cp) *out_cp = code;
    return 1u + rem;
}

size_t jev_text_cp_length(const char *s, size_t len) {
    if (!s || len == 0u) {
        return 0u;
    }
    const uint8_t *p = (const uint8_t *)s;
    size_t i = 0u;
    size_t count = 0u;
    while (i < len) {
        uint32_t cp = 0u;
        size_t w = jev_text_utf8_next(p + i, len - i, &cp);
        i += (w > 0u) ? w : 1u;
        count++;
    }
    return count;
}

size_t jev_text_cp_take_bytes(const char *s, size_t len, size_t n) {
    if (!s || len == 0u || n == 0u) {
        return 0u;
    }
    const uint8_t *p = (const uint8_t *)s;
    size_t i = 0u;
    size_t count = 0u;
    while (i < len && count < n) {
        uint32_t cp = 0u;
        size_t w = jev_text_utf8_next(p + i, len - i, &cp);
        i += (w > 0u) ? w : 1u;
        count++;
    }
    return i;
}

static inline bool is_ascii_space(uint8_t b) {
    return b == (uint8_t)' ' || (b >= 9u && b <= 13u);
}

jev_str_t jev_text_trim(const char *s, size_t len) {
    if (!s || len == 0u) {
        return jev_str_make("", 0u);
    }
    const uint8_t *bytes = (const uint8_t *)s;
    size_t i = 0u;
    size_t j = len;
    while (i < j && is_ascii_space(bytes[i])) {
        i++;
    }
    while (j > i && is_ascii_space(bytes[j - 1u])) {
        j--;
    }
    return jev_str_make(s + i, j - i);
}

jev_str_t jev_text_trim_end(const char *s, size_t len) {
    if (!s || len == 0u) {
        return jev_str_make("", 0u);
    }
    const uint8_t *bytes = (const uint8_t *)s;
    size_t j = len;
    while (j > 0u && is_ascii_space(bytes[j - 1u])) {
        j--;
    }
    return jev_str_make(s, j);
}

char *jev_text_to_lower(const char *s, size_t len, size_t *out_len) {
    if (!s) len = 0u;
    char *out = (char *)jev_xmalloc(len + 1u);
    for (size_t i = 0u; i < len; i++) {
        uint8_t b = (uint8_t)s[i];
        if (b >= (uint8_t)'A' && b <= (uint8_t)'Z') {
            out[i] = (char)(b + 32u);
        } else {
            out[i] = (char)b;
        }
    }
    out[len] = '\0';
    if (out_len) *out_len = len;
    return out;
}

size_t jev_text_utf16_len(const char *s, size_t len) {
    if (!s || len == 0u) {
        return 0u;
    }
    const uint8_t *p = (const uint8_t *)s;
    size_t i = 0u;
    size_t units = 0u;
    while (i < len) {
        uint32_t cp = 0u;
        size_t w = jev_text_utf8_next(p + i, len - i, &cp);
        if (w > 0u) {
            units += (cp >= 0x10000u) ? 2u : 1u;
            i += w;
        } else {
            units += 1u;
            i += 1u;
        }
    }
    return units;
}

bool jev_text_is_ascii_digits(const char *s, size_t len) {
    if (!s || len == 0u) {
        return false;
    }
    for (size_t i = 0u; i < len; i++) {
        uint8_t b = (uint8_t)s[i];
        if (b < (uint8_t)'0' || b > (uint8_t)'9') {
            return false;
        }
    }
    return true;
}

jev_str_t jev_text_strip_leading_zeros(const char *s, size_t len) {
    if (!s || len == 0u) {
        return jev_str_make("", 0u);
    }
    size_t i = 0u;
    while (i < len && s[i] == '0') {
        i++;
    }
    return jev_str_make(s + i, len - i);
}
