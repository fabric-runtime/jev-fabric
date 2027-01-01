#include "jev_print.h"

static const char HEX_DIGITS[] = "0123456789abcdef";

void jev_print_quote_into(jev_buf_t *out, const char *s, size_t len) {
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
        } else if (c < 32u) {
            char esc[6];
            esc[0] = '\\';
            esc[1] = 'u';
            esc[2] = '0';
            esc[3] = '0';
            esc[4] = HEX_DIGITS[(c >> 4) & 0xFu];
            esc[5] = HEX_DIGITS[c & 0xFu];
            jev_buf_append(out, esc, 6u);
        } else {
            jev_buf_push(out, (char)c);
        }
    }
    jev_buf_push(out, '"');
}

char *jev_print_quote(const char *s, size_t len, size_t *out_len) {
    jev_buf_t b;
    jev_buf_init_cap(&b, len + 2u);
    jev_print_quote_into(&b, s, len);
    return jev_buf_take(&b, out_len);
}

const char *jev_print_bool(bool value) {
    return value ? "true" : "false";
}
