#ifndef JEV_TEXT_H
#define JEV_TEXT_H

#include "jev_base.h"

bool jev_text_is_scalar(uint32_t code);
size_t jev_text_utf8_width(uint32_t code);
/* Encode one Unicode scalar to UTF-8 (1..4 bytes), or 0 if not a scalar. */
size_t jev_text_utf8_encode(uint32_t code, uint8_t out[4]);
/* Decode one UTF-8 scalar at s[0..len]; returns bytes consumed (1..4) or 0 on invalid. */
size_t jev_text_utf8_next(const uint8_t *s, size_t len, uint32_t *out_cp);
size_t jev_text_cp_length(const char *s, size_t len);
/* Returns byte prefix length of at most n Unicode code points. */
size_t jev_text_cp_take_bytes(const char *s, size_t len, size_t n);
jev_str_t jev_text_trim(const char *s, size_t len);
jev_str_t jev_text_trim_end(const char *s, size_t len);
char *jev_text_to_lower(const char *s, size_t len, size_t *out_len);
size_t jev_text_utf16_len(const char *s, size_t len);
bool jev_text_is_ascii_digits(const char *s, size_t len);
jev_str_t jev_text_strip_leading_zeros(const char *s, size_t len);

#endif /* JEV_TEXT_H */
