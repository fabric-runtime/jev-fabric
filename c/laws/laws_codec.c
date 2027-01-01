#include "kit.h"
#include "jev_codec.h"
#include "jev_text.h"
#include "jev_wire.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Codec & Wire laws (1:1 port of crates/jev-laws/src/codec.rs)
 * ========================================================================= */

static const gdp_c_t *and2(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y) {
    const gdp_c_t *xs[2] = { x, y };
    return gdp_c_and(a, xs, 2u);
}

static const gdp_c_t *and3(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y, const gdp_c_t *z) {
    const gdp_c_t *xs[3] = { x, y, z };
    return gdp_c_and(a, xs, 3u);
}

static const gdp_c_t *and4(gdp_arena_t *a, const gdp_c_t *w, const gdp_c_t *x,
                           const gdp_c_t *y, const gdp_c_t *z) {
    const gdp_c_t *xs[4] = { w, x, y, z };
    return gdp_c_and(a, xs, 4u);
}

static const gdp_c_t *and5(gdp_arena_t *a, const gdp_c_t *v, const gdp_c_t *w,
                           const gdp_c_t *x, const gdp_c_t *y, const gdp_c_t *z) {
    const gdp_c_t *xs[5] = { v, w, x, y, z };
    return gdp_c_and(a, xs, 5u);
}

static const gdp_c_t *or2(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y) {
    const gdp_c_t *xs[2] = { x, y };
    return gdp_c_or(a, xs, 2u);
}

static const gdp_c_t *or3(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y, const gdp_c_t *z) {
    const gdp_c_t *xs[3] = { x, y, z };
    return gdp_c_or(a, xs, 3u);
}

static const gdp_c_t *or4(gdp_arena_t *a, const gdp_c_t *w, const gdp_c_t *x,
                          const gdp_c_t *y, const gdp_c_t *z) {
    const gdp_c_t *xs[4] = { w, x, y, z };
    return gdp_c_or(a, xs, 4u);
}

static const gdp_c_t *is_true(gdp_arena_t *a, const gdp_e_t *e) {
    return gdp_c_ne(a, e, gdp_e_const(a, 0u));
}

static const gdp_c_t *is_false(gdp_arena_t *a, const gdp_e_t *e) {
    return gdp_c_eq(a, e, gdp_e_const(a, 0u));
}

static const gdp_e_t *bool_e(gdp_arena_t *a, const gdp_c_t *c) {
    return gdp_e_if(a, c, gdp_e_const(a, 1u), gdp_e_const(a, 0u));
}

/* ---- Strict UTF-8 ------------------------------------------------------ */

enum {
    UTF8_GOOD = 0,
    UTF8_SURROGATES = 1,
    UTF8_NO_MIN = 2,
    UTF8_STRAY_ASCII = 3,
};

static gdp_rule_builder_t *build_utf8_rule(gdp_arena_t *a, int variant) {
    static const char *const names[4] = {
        "Utf8Rule", "Utf8Surrogates", "Utf8NoMin", "Utf8StrayAscii"
    };
    gdp_rule_builder_t *rb = (gdp_rule_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*rb));
    gdp_rb_init(rb, a, names[variant]);
    gdp_rb_add_input(rb, "b");

    const gdp_e_t *b = gdp_e_var(a, "b");
    const gdp_e_t *rem = gdp_e_var(a, "rem");
    const gdp_e_t *code = gdp_e_var(a, "code");
    const gdp_e_t *min_cp = gdp_e_var(a, "min_cp");
    const gdp_e_t *failed_v = gdp_e_var(a, "failed");
    const gdp_c_t *failed = is_true(a, failed_v);
    const gdp_c_t *not_failed = is_false(a, failed_v);
    const gdp_e_t *count = gdp_e_var(a, "count");
    const gdp_e_t *last = gdp_e_var(a, "last");

    const gdp_e_t *k0 = gdp_e_const(a, 0u);
    const gdp_e_t *k1 = gdp_e_const(a, 1u);
    const gdp_e_t *k2 = gdp_e_const(a, 2u);
    const gdp_e_t *k3 = gdp_e_const(a, 3u);
    const gdp_e_t *k128 = gdp_e_const(a, 128u);
    const gdp_e_t *k191 = gdp_e_const(a, 191u);
    const gdp_e_t *k192 = gdp_e_const(a, 192u);
    const gdp_e_t *k193 = gdp_e_const(a, 193u);
    const gdp_e_t *k194 = gdp_e_const(a, 194u);
    const gdp_e_t *k224 = gdp_e_const(a, 224u);
    const gdp_e_t *k240 = gdp_e_const(a, 240u);
    const gdp_e_t *k244 = gdp_e_const(a, 244u);
    const gdp_e_t *k2048 = gdp_e_const(a, 2048u);
    const gdp_e_t *k55296 = gdp_e_const(a, 55296u);
    const gdp_e_t *k57343 = gdp_e_const(a, 57343u);
    const gdp_e_t *k65536 = gdp_e_const(a, 65536u);
    const gdp_e_t *k1114111 = gdp_e_const(a, 1114111u);

    const gdp_e_t *next_code = gdp_e_add(a, gdp_e_mul(a, 64u, code), gdp_e_sub(a, b, k128));
    const gdp_c_t *not_surr = or2(a, gdp_c_lt(a, next_code, k55296), gdp_c_gt(a, next_code, k57343));

    const gdp_c_t *start_c = gdp_c_eq(a, rem, k0);
    const gdp_c_t *ascii_c = (variant == UTF8_STRAY_ASCII)
        ? and2(a, start_c,
               or2(a, gdp_c_lt(a, b, k128), and2(a, gdp_c_ge(a, b, k128), gdp_c_le(a, b, k191))))
        : and2(a, start_c, gdp_c_lt(a, b, k128));
    const gdp_c_t *lead_c = and3(a, start_c, gdp_c_ge(a, b, k194), gdp_c_le(a, b, k244));
    const gdp_c_t *cont_c = and3(a, gdp_c_ne(a, rem, k0), gdp_c_ge(a, b, k128), gdp_c_le(a, b, k191));
    const gdp_c_t *last_byte_c = and4(a, gdp_c_ne(a, rem, k0), gdp_c_ge(a, b, k128),
                                      gdp_c_le(a, b, k191), gdp_c_eq(a, rem, k1));
    const gdp_c_t *canon_c = NULL;
    if (variant == UTF8_SURROGATES) {
        canon_c = and2(a, gdp_c_ge(a, next_code, min_cp), gdp_c_le(a, next_code, k1114111));
    } else if (variant == UTF8_NO_MIN) {
        canon_c = and2(a, gdp_c_le(a, next_code, k1114111), not_surr);
    } else {
        canon_c = and3(a, gdp_c_ge(a, next_code, min_cp), gdp_c_le(a, next_code, k1114111), not_surr);
    }

    gdp_rb_add_flag(rb, "start", start_c);
    gdp_rb_add_flag(rb, "ascii", ascii_c);
    gdp_rb_add_flag(rb, "lead", lead_c);
    gdp_rb_add_flag(rb, "cont", cont_c);
    gdp_rb_add_flag(rb, "last_byte", last_byte_c);
    gdp_rb_add_flag(rb, "canonical", canon_c);

    const gdp_c_t *f_start = gdp_c_flag(a, "start");
    const gdp_c_t *f_ascii = gdp_c_flag(a, "ascii");
    const gdp_c_t *f_lead = gdp_c_flag(a, "lead");
    const gdp_c_t *f_cont = gdp_c_flag(a, "cont");
    const gdp_c_t *f_last = gdp_c_flag(a, "last_byte");
    const gdp_c_t *f_canon = gdp_c_flag(a, "canonical");

    const gdp_c_t *err_now = or3(a,
                                 and3(a, f_start, gdp_c_not(a, f_ascii), gdp_c_not(a, f_lead)),
                                 and2(a, gdp_c_not(a, f_start), gdp_c_not(a, f_cont)),
                                 and2(a, f_last, gdp_c_not(a, f_canon)));
    const gdp_c_t *emit_now = or2(a, f_ascii, and2(a, f_last, f_canon));
    const gdp_c_t *reset_now = or2(a, emit_now, err_now);

    gdp_rb_add_state(rb, "rem", k0,
                     gdp_e_if(a, and2(a, not_failed, f_lead),
                              gdp_e_if(a, gdp_c_lt(a, b, k224), k1,
                                       gdp_e_if(a, gdp_c_lt(a, b, k240), k2, k3)),
                              gdp_e_if(a, and3(a, not_failed, f_cont, gdp_c_not(a, f_last)),
                                       gdp_e_sub(a, rem, k1),
                                       gdp_e_if(a, and2(a, not_failed, reset_now), k0, rem))));
    gdp_rb_add_state(rb, "code", k0,
                     gdp_e_if(a, and2(a, not_failed, f_lead),
                              gdp_e_if(a, gdp_c_lt(a, b, k224), gdp_e_sub(a, b, k192),
                                       gdp_e_if(a, gdp_c_lt(a, b, k240), gdp_e_sub(a, b, k224),
                                                gdp_e_sub(a, b, k240))),
                              gdp_e_if(a, and3(a, not_failed, f_cont, gdp_c_not(a, f_last)),
                                       next_code,
                                       gdp_e_if(a, and2(a, not_failed, reset_now), k0, code))));
    gdp_rb_add_state(rb, "min_cp", k0,
                     gdp_e_if(a, and2(a, not_failed, f_lead),
                              gdp_e_if(a, gdp_c_lt(a, b, k224), k128,
                                       gdp_e_if(a, gdp_c_lt(a, b, k240), k2048, k65536)),
                              gdp_e_if(a, and2(a, not_failed, reset_now), k0, min_cp)));
    gdp_rb_add_state(rb, "failed", k0,
                     bool_e(a, or2(a, failed, and2(a, not_failed, err_now))));
    gdp_rb_add_state(rb, "count", k0,
                     gdp_e_add(a, count, gdp_e_if(a, and2(a, not_failed, emit_now), k1, k0)));
    gdp_rb_add_state(rb, "last", k0,
                     gdp_e_if(a, and2(a, not_failed, f_ascii), b,
                              gdp_e_if(a, and3(a, not_failed, f_last, f_canon), next_code, last)));

    const gdp_e_t *a_last = gdp_e_next(a, last);
    const gdp_e_t *a_count = gdp_e_next(a, count);
    const gdp_c_t *a_failed = is_true(a, gdp_e_next(a, failed_v));

    gdp_rb_add_law(rb, "a sequence has at most three bytes left", gdp_c_le(a, rem, k3));
    if (variant == UTF8_GOOD || variant == UTF8_SURROGATES) {
        gdp_rb_add_step_law_when(
            rb,
            "every scalar decoded is a Unicode scalar: at most U+10FFFF, never a surrogate",
            and2(a, not_failed, emit_now),
            and2(a, gdp_c_le(a, a_last, k1114111),
                 or2(a, gdp_c_lt(a, a_last, k55296), gdp_c_gt(a, a_last, k57343))),
            1u);
    }
    if (variant == UTF8_GOOD || variant == UTF8_NO_MIN) {
        gdp_rb_add_step_law_when(
            rb,
            "no overlong form: a multi-byte scalar is at least the smallest of its length",
            gdp_c_not(a, f_start),
            gdp_c_implies(a, gdp_c_gt(a, a_count, count), gdp_c_ge(a, a_last, min_cp)),
            1u);
    }
    if (variant == UTF8_GOOD || variant == UTF8_STRAY_ASCII) {
        gdp_rb_add_step_law_when(
            rb,
            "a stray continuation byte fails",
            and4(a, not_failed, gdp_c_eq(a, rem, k0), gdp_c_ge(a, b, k128), gdp_c_le(a, b, k193)),
            a_failed,
            1u);
    }
    if (variant == UTF8_GOOD) {
        gdp_rb_add_step_law_when(
            rb,
            "after a failure nothing more is decoded",
            failed,
            and2(a, gdp_c_eq(a, a_count, count), a_failed),
            1u);
    }
    return rb;
}

static jev_law_agreement_t utf8_held(void) {
    static const uint8_t interesting[20] = {
        0u, 65u, 127u, 128u, 143u, 159u, 160u, 191u, 192u, 193u,
        194u, 223u, 224u, 237u, 239u, 240u, 243u, 244u, 245u, 255u
    };
    size_t checked = 0u;
    jev_buf_t decoded;
    jev_buf_init(&decoded);

    for (uint32_t t = 0u; t < 1500u; t++) {
        jev_law_rng_t r = jev_law_rng_new(31u + t);
        uint64_t rem = 0u, code = 0u, min_cp = 0u, count = 0u, last = 0u;
        bool failed = false;
        uint8_t bytes[16];
        size_t blen = 0u;

        for (size_t step = 0u; step < 10u; step++) {
            uint8_t b = (jev_law_rng_next(&r, 3u) == 0u)
                ? (uint8_t)jev_law_rng_next(&r, 256u)
                : interesting[jev_law_rng_next(&r, 20u)];
            bytes[blen++] = b;

            if (!failed) {
                bool start = (rem == 0u);
                bool ascii = start && b < 128u;
                bool lead = start && b >= 194u && b <= 244u;
                bool cont = !start && b >= 128u && b <= 191u;
                bool last_b = cont && rem == 1u;
                uint64_t nc = code * 64u + (b >= 128u ? (uint64_t)(b - 128u) : 0u);
                bool canon = nc >= min_cp && nc <= 1114111u && (nc < 55296u || nc > 57343u);
                bool err_now = (start && !ascii && !lead) || (!start && !cont) || (last_b && !canon);
                bool emit_now = ascii || (last_b && canon);
                if (err_now) failed = true;
                if (emit_now) count++;
                if (ascii) last = (uint64_t)b;
                else if (last_b && canon) last = nc;
                if (lead) {
                    rem = (b < 224u) ? 1u : ((b < 240u) ? 2u : 3u);
                    code = (b < 224u) ? (uint64_t)(b - 192u)
                                      : ((b < 240u) ? (uint64_t)(b - 224u) : (uint64_t)(b - 240u));
                    min_cp = (b < 224u) ? 128u : ((b < 240u) ? 2048u : 65536u);
                } else if (cont && !last_b) {
                    rem--;
                    code = nc;
                } else if (emit_now || err_now) {
                    rem = 0u;
                    code = 0u;
                    min_cp = 0u;
                }
            }
            checked++;

            jev_buf_clear(&decoded);
            jev_err_t err;
            jev_err_init(&err);
            bool ok = jev_codec_decode_utf8(bytes, blen, &decoded, &err);
            if (ok) {
                jev_err_free(&err);
                size_t cp_cnt = 0u;
                uint32_t last_cp = 0u;
                size_t pos = 0u;
                while (pos < decoded.len) {
                    uint32_t cp = 0u;
                    size_t w = jev_text_utf8_next((const uint8_t *)decoded.data + pos,
                                                  decoded.len - pos, &cp);
                    if (w == 0u) break;
                    last_cp = cp;
                    cp_cnt++;
                    pos += w;
                }
                if (failed || rem != 0u || count != (uint64_t)cp_cnt ||
                    (cp_cnt > 0u && last != (uint64_t)last_cp)) {
                    jev_buf_free(&decoded);
                    return jev_law_agree_failf(checked, "utf8 mismatch (trial %u)", (unsigned)t);
                }
            } else {
                const char *msg = jev_err_msg(&err);
                bool is_trunc = (strcmp(msg, "truncated UTF-8") == 0);
                jev_err_free(&err);
                if (is_trunc) {
                    if (failed) {
                        jev_buf_free(&decoded);
                        return jev_law_agree_failf(checked, "utf8 truncated mismatch (trial %u)",
                                                   (unsigned)t);
                    }
                } else if (!failed) {
                    jev_buf_free(&decoded);
                    return jev_law_agree_failf(checked, "utf8 error mismatch (trial %u)",
                                               (unsigned)t);
                }
            }
        }
    }
    jev_buf_free(&decoded);
    return jev_law_agree_ok(checked);
}

/* ---- Textual scan ------------------------------------------------------ */

enum {
    SC_OPEN = 0,
    SC_CLOSE = 1,
    SC_QUOTE = 2,
    SC_SLASH = 3,
    SC_SPACE = 4,
    SC_OTHER = 5,
};

enum {
    SCAN_GOOD = 0,
    SCAN_COUNT_STRINGS = 1,
    SCAN_IGNORE_ESCAPE = 2,
    SCAN_SATURATE = 3,
};

static char scan_char_ch(int c) {
    switch (c) {
        case SC_OPEN:  return '[';
        case SC_CLOSE: return ']';
        case SC_QUOTE: return '"';
        case SC_SLASH: return '\\';
        case SC_SPACE: return ' ';
        default:       return 'a';
    }
}

static gdp_rule_builder_t *build_scan_rule(gdp_arena_t *a, int variant) {
    static const char *const names[4] = {
        "ScanRule", "ScanCountStrings", "ScanIgnoreEscape", "ScanSaturate"
    };
    gdp_rule_builder_t *rb = (gdp_rule_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*rb));
    gdp_rb_init(rb, a, names[variant]);
    gdp_rb_add_param(rb, "max_d");
    gdp_rb_add_param(rb, "max_w");
    gdp_rb_add_choice_input(rb, "c", 6u);

    const gdp_e_t *max_d = gdp_e_var(a, "max_d");
    const gdp_e_t *max_w = gdp_e_var(a, "max_w");
    const gdp_e_t *quoted_v = gdp_e_var(a, "quoted");
    const gdp_c_t *quoted = is_true(a, quoted_v);
    const gdp_c_t *not_quoted = is_false(a, quoted_v);
    const gdp_e_t *escaped_v = gdp_e_var(a, "escaped");
    const gdp_c_t *escaped = is_true(a, escaped_v);
    const gdp_c_t *not_escaped = is_false(a, escaped_v);
    const gdp_e_t *depth = gdp_e_var(a, "depth");
    const gdp_e_t *work = gdp_e_var(a, "work");
    const gdp_e_t *failed_v = gdp_e_var(a, "failed");
    const gdp_c_t *failed = is_true(a, failed_v);
    const gdp_c_t *not_failed = is_false(a, failed_v);
    const gdp_e_t *k0 = gdp_e_const(a, 0u);
    const gdp_e_t *k1 = gdp_e_const(a, 1u);

    const gdp_c_t *is_open = gdp_c_is_choice(a, "c", SC_OPEN);
    const gdp_c_t *is_close = gdp_c_is_choice(a, "c", SC_CLOSE);
    const gdp_c_t *is_quote = gdp_c_is_choice(a, "c", SC_QUOTE);
    const gdp_c_t *is_slash = gdp_c_is_choice(a, "c", SC_SLASH);
    const gdp_c_t *not_space = gdp_c_not(a, gdp_c_is_choice(a, "c", SC_SPACE));

    if (variant == SCAN_GOOD || variant == SCAN_COUNT_STRINGS) {
        gdp_rb_add_flag(rb, "in_string", quoted);
    }
    const gdp_c_t *ends_c = (variant == SCAN_IGNORE_ESCAPE)
        ? and2(a, quoted, is_quote)
        : and3(a, quoted, not_escaped, is_quote);
    gdp_rb_add_flag(rb, "ends", ends_c);

    if (variant != SCAN_SATURATE) {
        gdp_rb_add_flag(rb, "underflow", and3(a, not_quoted, is_close, gdp_c_eq(a, depth, k0)));
    }

    const gdp_e_t *depth_raw = gdp_e_if(
        a, and2(a, not_quoted, is_open), gdp_e_add(a, depth, k1),
        gdp_e_if(a, and2(a, not_quoted, is_close), gdp_e_sub(a, depth, k1), depth));
    const gdp_c_t *counts_w = (variant == SCAN_COUNT_STRINGS)
        ? not_space
        : and2(a, not_quoted, not_space);
    const gdp_e_t *work_raw = gdp_e_add(a, work, gdp_e_if(a, counts_w, k1, k0));

    gdp_rb_add_state(rb, "quoted", k0,
                     gdp_e_if(a, failed, quoted_v,
                              bool_e(a, gdp_c_or(a, (const gdp_c_t *const[]){
                                  and2(a, quoted, gdp_c_not(a, gdp_c_flag(a, "ends"))),
                                  and2(a, not_quoted, is_quote),
                              }, 2u))));
    gdp_rb_add_state(rb, "escaped", k0,
                     gdp_e_if(a, failed, escaped_v,
                              bool_e(a, and3(a, quoted, not_escaped, is_slash))));
    gdp_rb_add_state(rb, "depth", k0, gdp_e_if(a, failed, depth, depth_raw));
    gdp_rb_add_state(rb, "work", k0, gdp_e_if(a, failed, work, work_raw));

    const gdp_c_t *fail_next = (variant == SCAN_SATURATE)
        ? or3(a, failed, gdp_c_gt(a, depth_raw, max_d), gdp_c_gt(a, work_raw, max_w))
        : or4(a, failed, gdp_c_flag(a, "underflow"),
              gdp_c_gt(a, depth_raw, max_d), gdp_c_gt(a, work_raw, max_w));
    gdp_rb_add_state(rb, "failed", k0, bool_e(a, fail_next));

    gdp_rb_add_law(rb, "depth and work never pass their limits unless the scan failed",
                   or2(a, failed, and2(a, gdp_c_le(a, depth, max_d), gdp_c_le(a, work, max_w))));

    if (variant == SCAN_GOOD || variant == SCAN_COUNT_STRINGS) {
        gdp_rb_add_step_law_when(
            rb,
            "inside a string nothing counts toward depth or work",
            gdp_c_flag(a, "in_string"),
            and2(a, gdp_c_eq(a, gdp_e_next(a, depth), depth),
                 gdp_c_eq(a, gdp_e_next(a, work), work)),
            1u);
    }
    if (variant == SCAN_GOOD || variant == SCAN_IGNORE_ESCAPE) {
        gdp_rb_add_step_law_when(
            rb,
            "an escaped character never ends a string",
            and3(a, not_failed, quoted, escaped),
            is_true(a, gdp_e_next(a, quoted_v)),
            1u);
    }
    if (variant == SCAN_GOOD || variant == SCAN_SATURATE) {
        gdp_rb_add_step_law_when(
            rb,
            "a close at depth 0 fails (no saturating underflow)",
            and3(a, not_quoted, gdp_c_eq(a, depth, k0), is_close),
            is_true(a, gdp_e_next(a, failed_v)),
            1u);
    }
    return rb;
}

typedef struct scan_st {
    uint64_t depth;
    uint64_t work;
    bool quoted;
    bool escaped;
    bool failed;
    uint8_t _pad[5];
} scan_st_t;

static void scan_rule_step(scan_st_t *st, uint64_t max_d, uint64_t max_w, int c) {
    if (st->failed) return;
    bool ends = st->quoted && !st->escaped && c == SC_QUOTE;
    bool underflow = !st->quoted && c == SC_CLOSE && st->depth == 0u;
    bool nq = st->quoted ? !ends : (c == SC_QUOTE);
    bool ne = st->quoted && !st->escaped && c == SC_SLASH;
    uint64_t nd = st->depth;
    if (!st->quoted && c == SC_OPEN) nd = st->depth + 1u;
    else if (!st->quoted && c == SC_CLOSE) nd = st->depth > 0u ? (st->depth - 1u) : 0u;
    uint64_t nw = st->work + ((!st->quoted && c != SC_SPACE) ? 1u : 0u);
    bool nf = underflow || nd > max_d || nw > max_w;
    st->quoted = nq;
    st->escaped = ne;
    st->depth = nd;
    st->work = nw;
    st->failed = nf;
}

static jev_law_agreement_t scan_held(void) {
    size_t checked = 0u;
    for (uint32_t t = 0u; t < 1500u; t++) {
        jev_law_rng_t r = jev_law_rng_new(41u + t);
        uint64_t max_d = 1u + (uint64_t)jev_law_rng_next(&r, 4u);
        uint64_t max_w = 2u + (uint64_t)jev_law_rng_next(&r, 10u);
        scan_st_t st = { .depth = 0u, .work = 0u, .quoted = false, .escaped = false, .failed = false };
        jev_codec_scan_t s;
        jev_codec_scan_init(&s);
        bool stopped = false;

        for (size_t step = 0u; step < 14u; step++) {
            int c = (int)jev_law_rng_next(&r, 6u);
            if (!stopped) {
                jev_codec_scan_step(&s, (uint32_t)(unsigned char)scan_char_ch(c), false);
            }
            bool over = ((uint64_t)s.depth > max_d) || ((uint64_t)s.work > max_w);
            scan_rule_step(&st, max_d, max_w, c);
            checked++;
            if (stopped || over) {
                if (!st.failed) {
                    return jev_law_agree_fail(checked, "scan expected failed=true");
                }
            } else if (st.failed || st.quoted != s.in_str || st.escaped != s.esc ||
                       st.depth != (uint64_t)s.depth || st.work != (uint64_t)s.work) {
                return jev_law_agree_fail(checked, "scan state mismatch");
            }
            stopped = stopped || over;
        }
    }
    return jev_law_agree_ok(checked);
}

static jev_law_agreement_t scan_at_64_held(void) {
    size_t checked = 0u;
    jev_buf_t text;
    jev_buf_init(&text);

    for (uint32_t t = 0u; t < 400u; t++) {
        jev_law_rng_t r = jev_law_rng_new(43u + t);
        scan_st_t st = { .depth = 0u, .work = 0u, .quoted = false, .escaped = false, .failed = false };
        jev_buf_clear(&text);
        for (size_t step = 0u; step < 80u; step++) {
            int c = (jev_law_rng_next(&r, 3u) == 0u) ? (int)jev_law_rng_next(&r, 6u) : SC_OPEN;
            jev_buf_push(&text, scan_char_ch(c));
            jev_err_t err;
            jev_err_init(&err);
            bool ok = jev_codec_scan_text(jev_buf_cstr(&text), text.len, 1u << 20, 32768u, "x", &err);
            jev_err_free(&err);
            scan_rule_step(&st, 64u, 32768u, c);
            checked++;
            if (st.failed != !ok) {
                jev_buf_free(&text);
                return jev_law_agree_fail(checked, "scan_text at 64 mismatch");
            }
            if (!ok) break;
        }
    }
    jev_buf_free(&text);
    return jev_law_agree_ok(checked);
}

/* ---- Number grammar ---------------------------------------------------- */

enum {
    NS_MINUS = 0,
    NS_ZERO = 1,
    NS_INT = 2,
    NS_DOT = 3,
    NS_FRAC = 4,
    NS_EXPE = 5,
    NS_ESIGN = 6,
    NS_EXP = 7,
};

enum {
    NC_ZERO = 0,
    NC_DIGIT = 1,
    NC_MINUS = 2,
    NC_PLUS = 3,
    NC_DOT = 4,
    NC_EXPE = 5,
    NC_END = 6,
};

enum {
    NUM_GOOD = 0,
    NUM_DOT_ENDS = 1,
    NUM_ZERO_GOES_ON = 2,
};

static char nc_char(int c) {
    switch (c) {
        case NC_ZERO:  return '0';
        case NC_DIGIT: return '7';
        case NC_MINUS: return '-';
        case NC_PLUS:  return '+';
        case NC_DOT:   return '.';
        case NC_EXPE:  return 'e';
        default:       return ']';
    }
}

static gdp_rule_builder_t *build_number_grammar(gdp_arena_t *a, int variant) {
    static const char *const names[3] = {
        "NumberGrammar", "NumberDotEnds", "NumberZeroGoesOn"
    };
    gdp_rule_builder_t *rb = (gdp_rule_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*rb));
    gdp_rb_init(rb, a, names[variant]);
    gdp_rb_add_choice_input(rb, "c", 7u);

    const gdp_e_t *st = gdp_e_var(a, "st");
    const gdp_e_t *started_v = gdp_e_var(a, "started");
    const gdp_c_t *started = is_true(a, started_v);
    const gdp_c_t *not_started = is_false(a, started_v);
    const gdp_e_t *done_v = gdp_e_var(a, "done");
    const gdp_c_t *done = is_true(a, done_v);
    const gdp_c_t *not_done = is_false(a, done_v);
    const gdp_e_t *failed_v = gdp_e_var(a, "failed");
    const gdp_c_t *failed = is_true(a, failed_v);
    const gdp_c_t *not_failed = is_false(a, failed_v);

    const gdp_e_t *k0 = gdp_e_const(a, 0u);
    const gdp_e_t *s_minus = gdp_e_const(a, NS_MINUS);
    const gdp_e_t *s_zero = gdp_e_const(a, NS_ZERO);
    const gdp_e_t *s_int = gdp_e_const(a, NS_INT);
    const gdp_e_t *s_dot = gdp_e_const(a, NS_DOT);
    const gdp_e_t *s_frac = gdp_e_const(a, NS_FRAC);
    const gdp_e_t *s_expe = gdp_e_const(a, NS_EXPE);
    const gdp_e_t *s_esign = gdp_e_const(a, NS_ESIGN);
    const gdp_e_t *s_exp = gdp_e_const(a, NS_EXP);

    const gdp_c_t *c_zero = gdp_c_is_choice(a, "c", NC_ZERO);
    const gdp_c_t *c_digit = gdp_c_is_choice(a, "c", NC_DIGIT);
    const gdp_c_t *c_minus = gdp_c_is_choice(a, "c", NC_MINUS);
    const gdp_c_t *c_plus = gdp_c_is_choice(a, "c", NC_PLUS);
    const gdp_c_t *c_dot = gdp_c_is_choice(a, "c", NC_DOT);
    const gdp_c_t *c_expe = gdp_c_is_choice(a, "c", NC_EXPE);

    const gdp_c_t *is_dig = or2(a, c_zero, c_digit);
    gdp_rb_add_flag(rb, "digit", is_dig);

    const gdp_c_t *zero_cont = (variant == NUM_ZERO_GOES_ON)
        ? or4(a, c_dot, c_expe, c_zero, c_digit)
        : or2(a, c_dot, c_expe);

    const gdp_c_t *cont_parts[8] = {
        and2(a, gdp_c_eq(a, st, s_minus), is_dig),
        and2(a, gdp_c_eq(a, st, s_zero), zero_cont),
        and2(a, gdp_c_eq(a, st, s_int), or4(a, c_zero, c_digit, c_dot, c_expe)),
        and2(a, gdp_c_eq(a, st, s_dot), is_dig),
        and2(a, gdp_c_eq(a, st, s_frac), or3(a, c_zero, c_digit, c_expe)),
        and2(a, gdp_c_eq(a, st, s_expe), or4(a, c_zero, c_digit, c_minus, c_plus)),
        and2(a, gdp_c_eq(a, st, s_esign), is_dig),
        and2(a, gdp_c_eq(a, st, s_exp), is_dig),
    };
    gdp_rb_add_flag(rb, "cont", gdp_c_or(a, cont_parts, 8u));

    const gdp_c_t *valid_end_st = or4(a, gdp_c_eq(a, st, s_zero), gdp_c_eq(a, st, s_int),
                                      gdp_c_eq(a, st, s_frac), gdp_c_eq(a, st, s_exp));
    const gdp_c_t *can_end_c = (variant == NUM_DOT_ENDS)
        ? or2(a, valid_end_st, gdp_c_eq(a, st, s_dot))
        : valid_end_st;
    gdp_rb_add_flag(rb, "can_end", can_end_c);

    const gdp_c_t *f_digit = gdp_c_flag(a, "digit");
    const gdp_c_t *f_cont = gdp_c_flag(a, "cont");
    const gdp_c_t *f_can_end = gdp_c_flag(a, "can_end");
    const gdp_c_t *live = and2(a, not_done, not_failed);

    const gdp_e_t *zero_step = (variant == NUM_ZERO_GOES_ON)
        ? gdp_e_if(a, c_dot, s_dot, gdp_e_if(a, f_digit, s_int, s_expe))
        : gdp_e_if(a, c_dot, s_dot, s_expe);

    const gdp_e_t *cont_next = gdp_e_if(
        a, gdp_c_eq(a, st, s_minus), gdp_e_if(a, c_zero, s_zero, s_int),
        gdp_e_if(a, gdp_c_eq(a, st, s_zero), zero_step,
                 gdp_e_if(a, gdp_c_eq(a, st, s_int),
                          gdp_e_if(a, f_digit, s_int, gdp_e_if(a, c_dot, s_dot, s_expe)),
                          gdp_e_if(a, gdp_c_eq(a, st, s_dot), s_frac,
                                   gdp_e_if(a, gdp_c_eq(a, st, s_frac),
                                            gdp_e_if(a, f_digit, s_frac, s_expe),
                                            gdp_e_if(a, gdp_c_eq(a, st, s_expe),
                                                     gdp_e_if(a, f_digit, s_exp, s_esign),
                                                     s_exp))))));

    const gdp_e_t *start_next = gdp_e_if(a, c_minus, s_minus, gdp_e_if(a, c_zero, s_zero, s_int));

    gdp_rb_add_state(rb, "st", s_int,
                     gdp_e_if(a, and2(a, live, not_started), start_next,
                              gdp_e_if(a, and3(a, live, started, f_cont), cont_next, st)));
    gdp_rb_add_state(rb, "started", k0,
                     bool_e(a, or2(a, started, and2(a, live, not_started))));
    gdp_rb_add_state(rb, "done", k0,
                     bool_e(a, or2(a, done, and4(a, live, started, gdp_c_not(a, f_cont), f_can_end))));
    gdp_rb_add_state(rb, "failed", k0,
                     bool_e(a, or3(a, failed,
                                   and4(a, live, started, gdp_c_not(a, f_cont), gdp_c_not(a, f_can_end)),
                                   and3(a, live, not_started, gdp_c_not(a, or2(a, c_minus, f_digit))))));

    if (variant == NUM_GOOD || variant == NUM_DOT_ENDS) {
        gdp_rb_add_law(
            rb,
            "a number ends only in a state that can end it: never after a sign, a dot or an e",
            gdp_c_implies(a, done, valid_end_st));
    }
    if (variant == NUM_GOOD || variant == NUM_ZERO_GOES_ON) {
        gdp_rb_add_step_law_when(
            rb,
            "a leading zero is never followed by a digit",
            and5(a, started, not_done, not_failed, gdp_c_eq(a, st, s_zero), f_digit),
            gdp_c_eq(a, gdp_e_next(a, st), s_zero),
            1u);
    }
    return rb;
}

static jev_law_agreement_t number_held(void) {
    static const int starts[3] = { NC_MINUS, NC_ZERO, NC_DIGIT };
    static const int rest[7] = {
        NC_ZERO, NC_DIGIT, NC_DIGIT, NC_MINUS, NC_PLUS, NC_DOT, NC_EXPE
    };
    jev_law_rng_t r = jev_law_rng_new(53u);

    for (size_t t = 0u; t < 4000u; t++) {
        int tokens[10];
        size_t ntok = 0u;
        tokens[ntok++] = starts[jev_law_rng_next(&r, 3u)];
        size_t extra = jev_law_rng_next(&r, 6u);
        for (size_t j = 0u; j < extra; j++) {
            tokens[ntok++] = rest[jev_law_rng_next(&r, 7u)];
        }
        tokens[ntok++] = NC_END;

        int st = NS_INT;
        bool started = false, done = false, failed = false;
        bool consumed_all = true;

        for (size_t ti = 0u; ti < ntok; ti++) {
            int c = tokens[ti];
            bool before_live = !done && !failed;
            if (before_live) {
                bool dig = (c == NC_ZERO || c == NC_DIGIT);
                if (!started) {
                    st = (c == NC_MINUS) ? NS_MINUS : ((c == NC_ZERO) ? NS_ZERO : NS_INT);
                    started = true;
                    if (!(c == NC_MINUS || dig)) failed = true;
                } else {
                    bool cont = false;
                    switch (st) {
                        case NS_MINUS: cont = dig; break;
                        case NS_ZERO:  cont = (c == NC_DOT || c == NC_EXPE); break;
                        case NS_INT:   cont = dig || c == NC_DOT || c == NC_EXPE; break;
                        case NS_DOT:   cont = dig; break;
                        case NS_FRAC:  cont = dig || c == NC_EXPE; break;
                        case NS_EXPE:  cont = dig || c == NC_MINUS || c == NC_PLUS; break;
                        case NS_ESIGN: cont = dig; break;
                        case NS_EXP:   cont = dig; break;
                    }
                    bool can_end = (st == NS_ZERO || st == NS_INT || st == NS_FRAC || st == NS_EXP);
                    if (cont) {
                        switch (st) {
                            case NS_MINUS: st = (c == NC_ZERO) ? NS_ZERO : NS_INT; break;
                            case NS_ZERO:  st = (c == NC_DOT) ? NS_DOT : NS_EXPE; break;
                            case NS_INT:   st = dig ? NS_INT : ((c == NC_DOT) ? NS_DOT : NS_EXPE); break;
                            case NS_DOT:   st = NS_FRAC; break;
                            case NS_FRAC:  st = dig ? NS_FRAC : NS_EXPE; break;
                            case NS_EXPE:  st = dig ? NS_EXP : NS_ESIGN; break;
                            default:       st = NS_EXP; break;
                        }
                    } else if (can_end) {
                        done = true;
                    } else {
                        failed = true;
                    }
                }
            }
            bool after_ended = done || failed;
            if (c != NC_END && before_live && after_ended) {
                consumed_all = false;
            }
        }

        bool accepts = consumed_all && done;
        char lex[16];
        size_t lex_len = 0u;
        for (size_t ti = 0u; ti < ntok; ti++) {
            if (tokens[ti] != NC_END) lex[lex_len++] = nc_char(tokens[ti]);
        }
        lex[lex_len] = '\0';

        char text[32];
        int tn = snprintf(text, sizeof(text), "[%s]", lex);
        size_t text_len = tn > 0 ? (size_t)tn : 0u;

        jev_json_t *parsed = NULL;
        jev_err_t err;
        jev_err_init(&err);
        bool real_ok = jev_codec_parse(text, text_len, &parsed, &err);
        jev_err_free(&err);
        if (real_ok != accepts) {
            jev_json_free(parsed);
            return jev_law_agree_failf(t, "number: %s is %s by parser, %s by rule",
                                       text, real_ok ? "accepted" : "refused",
                                       accepts ? "accepted" : "refused");
        }
        if (real_ok && parsed && parsed->kind == JEV_JSON_ARR) {
            bool num_ok = (parsed->u.arr.len > 0u &&
                           parsed->u.arr.items[0]->kind == JEV_JSON_NUM &&
                           parsed->u.arr.items[0]->u.s.len == lex_len &&
                           memcmp(parsed->u.arr.items[0]->u.s.ptr, lex, lex_len) == 0);
            jev_json_free(parsed);
            if (!num_ok) {
                return jev_law_agree_failf(t, "number: %s parsed to wrong lexeme", text);
            }
        } else {
            jev_json_free(parsed);
        }
    }
    return jev_law_agree_ok(4000u);
}

/* ---- EncoderFuel ------------------------------------------------------- */

static gdp_rule_builder_t *build_encoder_fuel(gdp_arena_t *a, bool sloppy) {
    gdp_rule_builder_t *rb = (gdp_rule_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*rb));
    gdp_rb_init(rb, a, sloppy ? "EncoderFuelFree" : "EncoderFuel");
    gdp_rb_add_param(rb, "fuel");
    gdp_rb_add_bool_input(rb, "job");

    const gdp_e_t *fuel = gdp_e_var(a, "fuel");
    const gdp_c_t *job = is_true(a, gdp_e_var(a, "job"));
    const gdp_e_t *used = gdp_e_var(a, "used");
    const gdp_e_t *written = gdp_e_var(a, "written");
    const gdp_e_t *failed_v = gdp_e_var(a, "failed");
    const gdp_c_t *failed = is_true(a, failed_v);
    const gdp_c_t *not_failed = is_false(a, failed_v);
    const gdp_e_t *k0 = gdp_e_const(a, 0u);
    const gdp_e_t *k1 = gdp_e_const(a, 1u);

    if (!sloppy) {
        gdp_rb_add_flag(rb, "runs", and3(a, job, not_failed, gdp_c_lt(a, used, fuel)));
        gdp_rb_add_flag(rb, "starves", and3(a, job, not_failed, gdp_c_ge(a, used, fuel)));
    } else {
        gdp_rb_add_flag(rb, "runs", and2(a, job, not_failed));
    }

    const gdp_e_t *inc = gdp_e_if(a, gdp_c_flag(a, "runs"), k1, k0);
    gdp_rb_add_state(rb, "used", k0, gdp_e_add(a, used, inc));
    gdp_rb_add_state(rb, "written", k0, gdp_e_add(a, written, inc));
    gdp_rb_add_state(rb, "failed", k0,
                     sloppy ? failed_v : bool_e(a, or2(a, failed, gdp_c_flag(a, "starves"))));

    gdp_rb_add_law(rb, "encoding_without_fuel_fails: no job runs past the fuel",
                   gdp_c_le(a, used, fuel));
    if (!sloppy) {
        gdp_rb_add_step_law_when(rb, "a job with no fuel left fails the encoding",
                                 and2(a, job, gdp_c_ge(a, used, fuel)),
                                 is_true(a, gdp_e_next(a, failed_v)),
                                 1u);
    }
    return rb;
}

static size_t jobs_of(const jev_json_t *v) {
    if (!v) return 1u;
    if (v->kind == JEV_JSON_ARR) {
        size_t sum = 3u + v->u.arr.len;
        for (size_t i = 0u; i < v->u.arr.len; i++) sum += jobs_of(v->u.arr.items[i]);
        return sum;
    }
    if (v->kind == JEV_JSON_OBJ) {
        size_t sum = 3u + 2u * v->u.obj.len;
        for (size_t i = 0u; i < v->u.obj.len; i++) sum += jobs_of(v->u.obj.fields[i].val);
        return sum;
    }
    return 1u;
}

static jev_json_t *random_json(jev_law_rng_t *r, size_t depth) {
    static const char *const nums[3] = { "0", "-1500", "12" };
    static const char *const strs[3] = { "", "a", "\"\n" };
    size_t k = jev_law_rng_next(r, depth > 3u ? 4u : 6u);
    switch (k) {
        case 0u: return jev_json_null();
        case 1u: return jev_json_bool(jev_law_rng_next(r, 2u) == 0u);
        case 2u: return jev_json_num_c(nums[jev_law_rng_next(r, 3u)]);
        case 3u: return jev_json_str_c(strs[jev_law_rng_next(r, 3u)]);
        case 4u: {
            size_t n = jev_law_rng_next(r, 4u);
            jev_json_t *arr = jev_json_arr();
            for (size_t i = 0u; i < n; i++) jev_json_arr_push(arr, random_json(r, depth + 1u));
            return arr;
        }
        default: {
            size_t n = jev_law_rng_next(r, 4u);
            jev_json_t *obj = jev_json_obj();
            for (size_t i = 0u; i < n; i++) {
                char key[16];
                snprintf(key, sizeof(key), "k%zu", i);
                jev_json_obj_push_c(obj, key, random_json(r, depth + 1u));
            }
            return obj;
        }
    }
}

static jev_law_agreement_t fuel_held(void) {
    size_t checked = 0u;
    jev_buf_t out;
    jev_buf_init(&out);

    for (uint32_t t = 0u; t < 800u; t++) {
        jev_law_rng_t r = jev_law_rng_new(61u + t);
        jev_json_t *v = random_json(&r, 0u);
        size_t jobs = jobs_of(v);
        int64_t raw_f = (int64_t)jobs + (int64_t)jev_law_rng_next(&r, 5u) - 2;
        uint64_t fuel = raw_f > 0 ? (uint64_t)raw_f : 0u;

        uint64_t used = 0u;
        bool failed = false;
        for (size_t j = 0u; j < jobs; j++) {
            if (!failed) {
                if (used < fuel) used++;
                else failed = true;
            }
            checked++;
        }

        jev_buf_clear(&out);
        jev_err_t err;
        jev_err_init(&err);
        bool ok = jev_codec_write_with_fuel((uint32_t)fuel, v, &out, &err);
        jev_json_free(v);
        if (ok) {
            jev_err_free(&err);
            if (failed) {
                jev_buf_free(&out);
                return jev_law_agree_failf(checked,
                    "fuel %llu for %zu jobs: writer wrote, rule failed",
                    (unsigned long long)fuel, jobs);
            }
            jev_json_t *back = NULL;
            bool reparsed = jev_codec_parse(jev_buf_cstr(&out), out.len, &back, NULL);
            jev_json_free(back);
            if (!reparsed) {
                jev_buf_free(&out);
                return jev_law_agree_fail(checked, "encoder fuel: output that does not parse back");
            }
        } else {
            const char *msg = jev_err_msg(&err);
            bool right_msg = (strcmp(msg, "JSON encoding work limit") == 0);
            jev_law_agreement_t fail_res = { NULL, 0u, false, { 0u } };
            bool bad = false;
            if (!failed) {
                fail_res = jev_law_agree_failf(checked,
                    "fuel %llu for %zu jobs: writer failed, rule wrote",
                    (unsigned long long)fuel, jobs);
                bad = true;
            } else if (!right_msg) {
                fail_res = jev_law_agree_failf(checked, "encoder fuel: %s", msg);
                bad = true;
            }
            jev_err_free(&err);
            if (bad) {
                jev_buf_free(&out);
                return fail_res;
            }
        }
    }
    jev_buf_free(&out);
    return jev_law_agree_ok(checked);
}

/* ---- Exact probability mass tolerance ---------------------------------- */

static gdp_rule_builder_t *build_prob_mass(gdp_arena_t *a, bool sloppy) {
    gdp_rule_builder_t *rb = (gdp_rule_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*rb));
    gdp_rb_init(rb, a, sloppy ? "ProbabilityMassLoose" : "ProbabilityMass");
    gdp_rb_add_param(rb, "unit");
    gdp_rb_add_input(rb, "total");
    gdp_rb_add_bool_input(rb, "all_le_unit");

    const gdp_e_t *unit = gdp_e_var(a, "unit");
    const gdp_e_t *total = gdp_e_var(a, "total");
    const gdp_c_t *all_le = is_true(a, gdp_e_var(a, "all_le_unit"));
    const gdp_e_t *taken = gdp_e_var(a, "taken");
    const gdp_e_t *k0 = gdp_e_const(a, 0u);
    const gdp_e_t *k1 = gdp_e_const(a, 1u);

    const gdp_e_t *tot100 = gdp_e_mul(a, 100u, total);
    const gdp_e_t *u98 = gdp_e_mul(a, 98u, unit);
    const gdp_e_t *u102 = gdp_e_mul(a, 102u, unit);
    const gdp_e_t *u_hi = gdp_e_mul(a, sloppy ? 103u : 102u, unit);

    gdp_rb_add_flag(rb, "ok", and3(a, all_le, gdp_c_ge(a, tot100, u98), gdp_c_le(a, tot100, u_hi)));
    gdp_rb_add_state(rb, "taken", k0, gdp_e_add(a, taken, gdp_e_if(a, gdp_c_flag(a, "ok"), k1, k0)));

    const gdp_c_t *took = gdp_c_gt(a, gdp_e_next(a, taken), taken);
    gdp_rb_add_step_law(
        rb,
        "a distribution is taken only with its mass within [0.98, 1.02]",
        gdp_c_implies(a, took, and2(a, gdp_c_ge(a, tot100, u98), gdp_c_le(a, tot100, u102))));
    if (!sloppy) {
        gdp_rb_add_step_law(rb, "no probability above 1 is taken",
                            gdp_c_implies(a, took, all_le));
    }
    return rb;
}

static void append_prob_lex(jev_buf_t *out, uint64_t p, jev_law_rng_t *r) {
    const uint64_t unit = UINT64_C(1000000);
    uint64_t whole = p / unit;
    uint64_t frac = p % unit;
    size_t style = jev_law_rng_next(r, 3u);
    if (style == 0u) {
        jev_buf_append_fmt(out, "%llu.%06llu",
                           (unsigned long long)whole, (unsigned long long)frac);
    } else if (style == 1u) {
        jev_buf_append_fmt(out, "%llue-6", (unsigned long long)p);
    } else {
        jev_buf_append_fmt(out, "%llu.%06llu",
                           (unsigned long long)whole, (unsigned long long)frac);
        size_t zeros = jev_law_rng_next(r, 20u);
        for (size_t i = 0u; i < zeros; i++) jev_buf_push(out, '0');
    }
}

static jev_law_agreement_t mass_held(void) {
    static const int64_t targets[6] = {
        980000, 979999, 1020000, 1020001, 1000000, 500000
    };
    const uint64_t unit = UINT64_C(1000000);
    size_t checked = 0u;
    jev_buf_t req_buf, resp_buf;
    jev_buf_init(&req_buf);
    jev_buf_init(&resp_buf);

    for (uint32_t t = 0u; t < 600u; t++) {
        jev_law_rng_t r = jev_law_rng_new(71u + t);
        for (size_t inner = 0u; inner < 4u; inner++) {
            size_t n = 1u + jev_law_rng_next(&r, 4u);
            int64_t target = targets[jev_law_rng_next(&r, 6u)];
            uint64_t ps[4] = { 0u, 0u, 0u, 0u };
            for (size_t j = 0u; j < n; j++) {
                ps[j] = (uint64_t)jev_law_rng_next(&r, (size_t)(unit / (uint64_t)n));
            }
            int64_t rest_sum = 0;
            for (size_t j = 1u; j < n; j++) rest_sum += (int64_t)ps[j];
            int64_t fix = target - rest_sum;
            int64_t jitter = (jev_law_rng_next(&r, 4u) == 0u)
                ? ((int64_t)jev_law_rng_next(&r, 3u) - 1)
                : 0;
            ps[0] = (fix + jitter > 0) ? (uint64_t)(fix + jitter) : 0u;
            if (jev_law_rng_next(&r, 8u) == 0u) {
                ps[0] = unit + 1u;
            }

            jev_buf_clear(&req_buf);
            jev_buf_append_c(&req_buf,
                "{\"state\":{},\"questions\":{\"q\":{\"type\":\"choice\",\"instructions\":\"x\",\"criteria\":{");
            for (size_t j = 0u; j < n; j++) {
                if (j > 0u) jev_buf_push(&req_buf, ',');
                jev_buf_append_fmt(&req_buf, "\"k%zu\":null", j);
            }
            jev_buf_append_c(&req_buf, "}}}}");

            jev_buf_clear(&resp_buf);
            jev_buf_append_c(&resp_buf,
                "{\"model\":\"jev\",\"answers\":{\"q\":{\"type\":\"choice\",\"choice\":\"k0\",\"confidence\":1,\"probabilities\":{");
            for (size_t j = 0u; j < n; j++) {
                if (j > 0u) jev_buf_push(&resp_buf, ',');
                jev_buf_append_fmt(&resp_buf, "\"k%zu\":", j);
                append_prob_lex(&resp_buf, ps[j], &r);
            }
            jev_buf_append_c(&resp_buf, "}}},\"usage\":{\"input_tokens\":0,\"output_tokens\":0}}");

            jev_json_t *parsed_req = NULL;
            jev_err_t err;
            jev_err_init(&err);
            bool req_ok = jev_wire_request(jev_buf_cstr(&req_buf), req_buf.len, &parsed_req, &err);
            jev_err_free(&err);
            if (!req_ok || !parsed_req) {
                jev_json_free(parsed_req);
                jev_buf_free(&req_buf);
                jev_buf_free(&resp_buf);
                return jev_law_agree_fail(checked, "mass test request invalid");
            }

            jev_json_t *parsed_resp = NULL;
            jev_err_init(&err);
            bool real_ok = jev_wire_response(jev_buf_cstr(&resp_buf), resp_buf.len,
                                             parsed_req, &parsed_resp, &err);
            jev_err_free(&err);
            jev_json_free(parsed_resp);
            jev_json_free(parsed_req);

            uint64_t total = 0u;
            bool all_le = true;
            for (size_t j = 0u; j < n; j++) {
                total += ps[j];
                if (ps[j] > unit) all_le = false;
            }
            bool taken = all_le && (total * 100u >= unit * 98u) && (total * 100u <= unit * 102u);
            checked++;
            if (taken != real_ok) {
                jev_buf_free(&req_buf);
                jev_buf_free(&resp_buf);
                return jev_law_agree_failf(checked, "mass mismatch: total=%llu real=%d rule=%d",
                                           (unsigned long long)total, (int)real_ok, (int)taken);
            }
        }
    }
    jev_buf_free(&req_buf);
    jev_buf_free(&resp_buf);
    return jev_law_agree_ok(checked);
}

/* ---- Registration ------------------------------------------------------ */

void jev_laws_register_codec(gdp_arena_t *arena, jev_law_entries_t *out) {
    /* 1. strict UTF-8 */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 3u, sizeof(*br));
        br[0].what = "surrogates decoded";
        br[0].rule = build_utf8_rule(arena, UTF8_SURROGATES);
        br[0].is_decision = false;
        br[0].has_steps = true;

        br[1].what = "no minimum per sequence length (overlong forms)";
        br[1].rule = build_utf8_rule(arena, UTF8_NO_MIN);
        br[1].is_decision = false;
        br[1].has_steps = true;

        br[2].what = "a stray continuation byte taken as a character";
        br[2].rule = build_utf8_rule(arena, UTF8_STRAY_ASCII);
        br[2].is_decision = false;
        br[2].has_steps = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "Codec.decodeUtf8 on every prefix of random bytes";
        hl[0].run = utf8_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "strict UTF-8",
            .name = "utf-8",
            .rule = build_utf8_rule(arena, UTF8_GOOD),
            .fun = NULL,
            .broken = br,
            .n_broken = 3u,
            .held = hl,
            .n_held = 1u,
            .is_decision = false,
            .has_steps = true,
        };
        jev_law_entries_push(out, e);
    }

    /* 2. the textual scan */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 3u, sizeof(*br));
        br[0].what = "work counted inside strings";
        br[0].rule = build_scan_rule(arena, SCAN_COUNT_STRINGS);
        br[0].is_decision = false;
        br[0].has_steps = true;

        br[1].what = "an escaped quote ends the string";
        br[1].rule = build_scan_rule(arena, SCAN_IGNORE_ESCAPE);
        br[1].is_decision = false;
        br[1].has_steps = true;

        br[2].what = "a saturating close at depth 0";
        br[2].rule = build_scan_rule(arena, SCAN_SATURATE);
        br[2].is_decision = false;
        br[2].has_steps = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 2u, sizeof(*hl));
        hl[0].against = "Codec.scanStep and Codec.scanText";
        hl[0].run = scan_held;
        hl[0].exhaustive = false;
        hl[1].against = "Codec.scanText at depth 64 and work 32768";
        hl[1].run = scan_at_64_held;
        hl[1].exhaustive = false;

        jev_law_entry_t e = {
            .area = "the textual scan",
            .name = "scan",
            .rule = build_scan_rule(arena, SCAN_GOOD),
            .fun = NULL,
            .broken = br,
            .n_broken = 3u,
            .held = hl,
            .n_held = 2u,
            .is_decision = false,
            .has_steps = true,
        };
        jev_law_entries_push(out, e);
    }

    /* 3. the number grammar */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 2u, sizeof(*br));
        br[0].what = "a number ended after its dot";
        br[0].rule = build_number_grammar(arena, NUM_DOT_ENDS);
        br[0].is_decision = false;
        br[0].has_steps = false;

        br[1].what = "a leading zero followed by digits";
        br[1].rule = build_number_grammar(arena, NUM_ZERO_GOES_ON);
        br[1].is_decision = false;
        br[1].has_steps = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "json.parse on random lexemes";
        hl[0].run = number_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "the number grammar",
            .name = "number",
            .rule = build_number_grammar(arena, NUM_GOOD),
            .fun = NULL,
            .broken = br,
            .n_broken = 2u,
            .held = hl,
            .n_held = 1u,
            .is_decision = false,
            .has_steps = true,
        };
        jev_law_entries_push(out, e);
    }

    /* 4. the encoder */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "an encoder that runs without fuel";
        br[0].rule = build_encoder_fuel(arena, true);
        br[0].is_decision = false;
        br[0].has_steps = false;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "json.writeWithFuel (its job count, exactly)";
        hl[0].run = fuel_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "the encoder",
            .name = "encoder fuel",
            .rule = build_encoder_fuel(arena, false),
            .fun = NULL,
            .broken = br,
            .n_broken = 1u,
            .held = hl,
            .n_held = 1u,
            .is_decision = false,
            .has_steps = true,
        };
        jev_law_entries_push(out, e);
    }

    /* 5. exact probability mass */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "a tolerance of 1.03";
        br[0].rule = build_prob_mass(arena, true);
        br[0].is_decision = false;
        br[0].has_steps = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "Wire.response (exact decimals)";
        hl[0].run = mass_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "exact probability mass",
            .name = "probability mass",
            .rule = build_prob_mass(arena, false),
            .fun = NULL,
            .broken = br,
            .n_broken = 1u,
            .held = hl,
            .n_held = 1u,
            .is_decision = false,
            .has_steps = true,
        };
        jev_law_entries_push(out, e);
    }
}
