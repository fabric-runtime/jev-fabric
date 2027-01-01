#ifndef JEV_PRINT_H
#define JEV_PRINT_H

#include "jev_base.h"

/* Appends JSON-quoted string (matching Rust `print::quote`: controls < 32 as \u00xx). */
void jev_print_quote_into(jev_buf_t *out, const char *s, size_t len);
char *jev_print_quote(const char *s, size_t len, size_t *out_len);
const char *jev_print_bool(bool value);

#endif /* JEV_PRINT_H */
