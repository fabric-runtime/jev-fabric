#include "kit.h"
#include "jev_text.h"
#include "jev_time_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Time & deadline laws (1:1 port of crates/jev-laws/src/time.rs)
 * ========================================================================= */

static const gdp_c_t *and2(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y) {
    const gdp_c_t *xs[2] = { x, y };
    return gdp_c_and(a, xs, 2u);
}

static const gdp_c_t *and3(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y, const gdp_c_t *z) {
    const gdp_c_t *xs[3] = { x, y, z };
    return gdp_c_and(a, xs, 3u);
}

static const gdp_c_t *or2(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y) {
    const gdp_c_t *xs[2] = { x, y };
    return gdp_c_or(a, xs, 2u);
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

/* ---- ParsedTimeout ----------------------------------------------------- */

static gdp_fun_builder_t *build_parsed_timeout(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, sloppy ? "ParsedTimeoutSloppy" : "ParsedTimeout");
    gdp_fb_add_param(fb, "max");
    gdp_fb_add_bool_input(fb, "given");
    gdp_fb_add_input(fb, "ms");

    const gdp_e_t *max_e = gdp_e_var(a, "max");
    const gdp_c_t *given = is_true(a, gdp_e_var(a, "given"));
    const gdp_e_t *ms = gdp_e_var(a, "ms");
    const gdp_e_t *k0 = gdp_e_const(a, 0u);
    const gdp_e_t *k1 = gdp_e_const(a, 1u);

    const gdp_c_t *ok_c = sloppy
        ? and2(a, given, gdp_c_le(a, ms, max_e))
        : and3(a, given, gdp_c_ge(a, ms, k1), gdp_c_le(a, ms, max_e));

    gdp_fb_add_return(fb, "ok", bool_e(a, ok_c));
    gdp_fb_add_return(fb, "limit", gdp_e_if(a, ok_c, ms, k0));

    const gdp_c_t *out_ok = is_true(a, gdp_e_var(a, "ok"));
    const gdp_e_t *out_limit = gdp_e_var(a, "limit");

    gdp_fb_add_law(fb, "denied_timeout_never_becomes_a_limit: no limit outside 1..max",
                   gdp_c_implies(a, out_ok,
                                 and2(a, gdp_c_ge(a, out_limit, k1),
                                      gdp_c_le(a, out_limit, max_e))));
    if (!sloppy) {
        gdp_fb_add_law(fb, "a value not given is refused",
                       gdp_c_implies(a, gdp_c_not(a, given), gdp_c_not(a, out_ok)));
    }
    return fb;
}

static jev_law_agreement_t parsed_held(void) {
    jev_law_rng_t r = jev_law_rng_new(29u);
    const uint64_t max_ms = UINT64_C(3600000);
    size_t checked = 0u;
    for (size_t i = 0u; i < 4000u; i++) {
        bool given = jev_law_rng_next(&r, 4u) != 0u;
        uint64_t ms_pool[9] = {
            0u, 1u, 2u, 3599999u, 3600000u, 3600001u, 86400000u, 86400001u,
            (uint64_t)jev_law_rng_next(&r, 5000000u),
        };
        uint64_t ms = ms_pool[jev_law_rng_next(&r, 9u)];
        bool want_ok = given && ms >= 1u && ms <= max_ms;
        uint64_t want_limit = want_ok ? ms : 0u;

        char buf[32];
        size_t len = 0u;
        if (given) {
            int n = snprintf(buf, sizeof(buf), "%llu", (unsigned long long)ms);
            len = n > 0 ? (size_t)n : 0u;
        } else {
            buf[0] = '\0';
        }
        uint64_t got_limit = 0u;
        jev_err_t err;
        jev_err_init(&err);
        bool got_ok = jev_time_parse(buf, len, max_ms, &got_limit, &err);
        jev_err_free(&err);
        if (!got_ok) got_limit = 0u;
        if (got_ok != want_ok || got_limit != want_limit) {
            return jev_law_agree_failf(checked, "parsed(%d, %llu): got (%d, %llu) vs (%d, %llu)",
                                       (int)given, (unsigned long long)ms,
                                       (int)got_ok, (unsigned long long)got_limit,
                                       (int)want_ok, (unsigned long long)want_limit);
        }
        checked++;
    }
    return jev_law_agree_ok(checked);
}

static jev_law_agreement_t parse_held(void) {
    static const char *const pieces[15] = {
        "0", "00", "1", "5", "60", "3600000", "3600001", "86400000", "4294967297",
        "-1", "1.5", "+", " ", "x", "\xd9\xa3", /* U+0663 Arabic-Indic digit 3 */
    };
    static const uint64_t maxes[4] = { 100u, 300000u, 3600000u, JEV_TIME_JOB_MAX };

    jev_law_rng_t r = jev_law_rng_new(31u);
    size_t checked = 0u;
    jev_buf_t raw;
    jev_buf_init(&raw);

    for (size_t i = 0u; i < 5000u; i++) {
        jev_buf_clear(&raw);
        size_t len = jev_law_rng_next(&r, 4u);
        for (size_t j = 0u; j < len; j++) {
            jev_buf_append_c(&raw, pieces[jev_law_rng_next(&r, 15u)]);
        }
        for (size_t mi = 0u; mi < 4u; mi++) {
            uint64_t max_ms = maxes[mi];
            jev_str_t trimmed = jev_text_strip_leading_zeros(jev_buf_cstr(&raw), raw.len);
            bool has_val = false;
            uint32_t v32 = 0u;
            if (jev_text_cp_length(trimmed.ptr, trimmed.len) <= 8u) {
                has_val = jev_time_read_u32(trimmed.ptr, trimmed.len, &v32);
            }
            uint64_t ms = has_val ? (uint64_t)v32 : 0u;
            bool want_ok = has_val && ms >= 1u && ms <= max_ms;
            uint64_t want_limit = want_ok ? ms : 0u;

            uint64_t got_val = 0u;
            jev_err_t err;
            jev_err_init(&err);
            bool got_ok = jev_time_parse(jev_buf_cstr(&raw), raw.len, max_ms, &got_val, &err);
            if (got_ok) {
                jev_err_free(&err);
                if (!want_ok || got_val != want_limit) {
                    jev_law_agreement_t fail = jev_law_agree_failf(
                        checked, "parse(%s, %llu) = Ok(%llu)",
                        jev_buf_cstr(&raw), (unsigned long long)max_ms,
                        (unsigned long long)got_val);
                    jev_buf_free(&raw);
                    return fail;
                }
            } else {
                int32_t code = err.code;
                jev_err_free(&err);
                if (want_ok) {
                    jev_law_agreement_t fail = jev_law_agree_failf(
                        checked, "parse(%s, %llu) = Err(%d)",
                        jev_buf_cstr(&raw), (unsigned long long)max_ms, (int)code);
                    jev_buf_free(&raw);
                    return fail;
                }
                if (code != 2) {
                    jev_law_agreement_t fail = jev_law_agree_failf(
                        checked, "parse(%s) refused with %d", jev_buf_cstr(&raw), (int)code);
                    jev_buf_free(&raw);
                    return fail;
                }
            }
            checked++;
        }
    }
    jev_buf_free(&raw);
    return jev_law_agree_ok(checked);
}

/* ---- ConfigTimeout ----------------------------------------------------- */

static gdp_fun_builder_t *build_config_timeout(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, sloppy ? "ConfigTimeoutSloppy" : "ConfigTimeout");
    gdp_fb_add_param(fb, "max");
    gdp_fb_add_bool_input(fb, "set");
    gdp_fb_add_bool_input(fb, "parsed_ok");
    gdp_fb_add_input(fb, "parsed_ms");
    gdp_fb_add_input(fb, "fallback");

    const gdp_c_t *set_c = is_true(a, gdp_e_var(a, "set"));
    const gdp_c_t *not_set = is_false(a, gdp_e_var(a, "set"));
    const gdp_c_t *parsed_ok = is_true(a, gdp_e_var(a, "parsed_ok"));
    const gdp_e_t *parsed_ms = gdp_e_var(a, "parsed_ms");
    const gdp_e_t *fallback = gdp_e_var(a, "fallback");

    gdp_fb_add_return(fb, "ok", bool_e(a, or2(a, not_set, parsed_ok)));
    if (!sloppy) {
        gdp_fb_add_return(fb, "limit", gdp_e_if(a, not_set, fallback, parsed_ms));
    } else {
        gdp_fb_add_return(fb, "limit",
                          gdp_e_if(a, not_set,
                                   gdp_e_if(a, parsed_ok, parsed_ms, fallback),
                                   parsed_ms));
    }
    (void)set_c;

    gdp_fb_add_law(fb, "omitted_configuration_uses_default: an unset setting is the default",
                   gdp_c_implies(a, not_set,
                                 and2(a, is_true(a, gdp_e_var(a, "ok")),
                                      gdp_c_eq(a, gdp_e_var(a, "limit"), fallback))));
    return fb;
}

static jev_law_agreement_t config_held(void) {
    jev_law_rng_t r = jev_law_rng_new(37u);
    const uint64_t max_ms = UINT64_C(3600000);
    size_t checked = 0u;
    for (size_t i = 0u; i < 3000u; i++) {
        bool set = jev_law_rng_next(&r, 2u) == 0u;
        uint64_t parsed_ms = 1u + (uint64_t)jev_law_rng_next(&r, 3600000u);
        bool parsed_ok = set ? (jev_law_rng_next(&r, 2u) == 0u) : false;
        uint64_t fallback = (uint64_t)jev_law_rng_next(&r, 4000000u);

        char raw[32];
        size_t raw_len = 0u;
        if (!set) {
            raw[0] = '\0';
        } else if (parsed_ok && parsed_ms >= 1u && parsed_ms <= max_ms) {
            int n = snprintf(raw, sizeof(raw), "%llu", (unsigned long long)parsed_ms);
            raw_len = n > 0 ? (size_t)n : 0u;
        } else {
            memcpy(raw, "junk", 5u);
            raw_len = 4u;
        }

        bool want_ok = !set || parsed_ok;
        uint64_t want_limit = !set ? fallback : parsed_ms;

        uint64_t got_val = 0u;
        jev_err_t err;
        jev_err_init(&err);
        bool got_ok = jev_time_config(raw, raw_len, fallback, max_ms, &got_val, &err);
        jev_err_free(&err);
        uint64_t got_limit = got_ok ? got_val : parsed_ms;
        if (got_ok != want_ok || got_limit != want_limit) {
            return jev_law_agree_failf(checked,
                                       "config(%s, %llu, %llu): got (%d, %llu) vs (%d, %llu)",
                                       raw, (unsigned long long)fallback, (unsigned long long)max_ms,
                                       (int)got_ok, (unsigned long long)got_limit,
                                       (int)want_ok, (unsigned long long)want_limit);
        }
        checked++;
    }
    return jev_law_agree_ok(checked);
}

/* ---- BudgetRule -------------------------------------------------------- */

static gdp_rule_builder_t *build_budget_rule(gdp_arena_t *a, bool sloppy) {
    gdp_rule_builder_t *rb = (gdp_rule_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*rb));
    gdp_rb_init(rb, a, sloppy ? "BudgetRuleSloppy" : "BudgetRule");
    gdp_rb_add_param(rb, "duration");
    gdp_rb_add_input(rb, "dt");
    gdp_rb_add_bool_input(rb, "renew");

    const gdp_e_t *duration = gdp_e_var(a, "duration");
    const gdp_e_t *dt = gdp_e_var(a, "dt");
    const gdp_c_t *renew = is_true(a, gdp_e_var(a, "renew"));
    const gdp_e_t *elapsed = gdp_e_var(a, "elapsed");
    const gdp_e_t *left = gdp_e_var(a, "left");
    const gdp_e_t *k0 = gdp_e_const(a, 0u);

    const gdp_e_t *next_elapsed = sloppy
        ? gdp_e_if(a, renew, k0, gdp_e_add(a, elapsed, dt))
        : gdp_e_add(a, elapsed, dt);

    gdp_rb_add_state(rb, "elapsed", k0, next_elapsed);
    gdp_rb_add_state(rb, "left", duration, gdp_e_sub(a, duration, next_elapsed));

    gdp_rb_add_law(rb, "what is left is the duration less the time elapsed",
                   gdp_c_eq(a, left, gdp_e_sub(a, duration, elapsed)));
    gdp_rb_add_law(rb, "what is left never passes the duration",
                   gdp_c_le(a, left, duration));
    gdp_rb_add_step_law(rb, "elapsed_time_is_subtracted_not_renewed: what is left never grows",
                        gdp_c_le(a, gdp_e_next(a, left), left));
    return rb;
}

static jev_law_agreement_t budget_held(void) {
    jev_law_rng_t r = jev_law_rng_new(41u);
    size_t checked = 0u;
    for (size_t trial = 0u; trial < 400u; trial++) {
        uint64_t duration = (uint64_t)jev_law_rng_next(&r, 200u);
        uint64_t st_elapsed = 0u;
        uint64_t st_left = duration;

        uint64_t elapsed = 0u;
        jev_time_budget_t b = { .started = 1000u, .duration = duration };
        uint64_t left = jev_time_remaining(b, 1000u);
        if (st_elapsed != elapsed || st_left != left) {
            return jev_law_agree_fail(checked, "budget init mismatch");
        }
        for (size_t step = 0u; step < 12u; step++) {
            uint64_t dt = (uint64_t)jev_law_rng_next(&r, 50u);
            (void)jev_law_rng_next(&r, 2u); /* renew */

            st_elapsed = st_elapsed + dt;
            st_left = duration > st_elapsed ? (duration - st_elapsed) : 0u;

            uint64_t now = 1000u + elapsed + dt;
            elapsed = now - 1000u;
            left = jev_time_remaining(b, now);
            checked++;
            if (st_elapsed != elapsed || st_left != left) {
                return jev_law_agree_failf(checked, "budget mismatch: rule=(%llu, %llu) real=(%llu, %llu)",
                                           (unsigned long long)st_elapsed, (unsigned long long)st_left,
                                           (unsigned long long)elapsed, (unsigned long long)left);
            }
        }
    }
    return jev_law_agree_ok(checked);
}

/* ---- LocalCap ---------------------------------------------------------- */

static gdp_fun_builder_t *build_local_cap(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, sloppy ? "LocalCapSloppy" : "LocalCap");
    gdp_fb_add_input(fb, "left");
    gdp_fb_add_input(fb, "local");

    const gdp_e_t *left = gdp_e_var(a, "left");
    const gdp_e_t *local = gdp_e_var(a, "local");

    gdp_fb_add_return(fb, "ms", sloppy ? left : gdp_e_min(a, left, local));

    const gdp_e_t *out_ms = gdp_e_var(a, "ms");
    gdp_fb_add_law(fb, "local_cap_is_applied_before_narrowing: never above the local cap",
                   gdp_c_le(a, out_ms, local));
    if (!sloppy) {
        gdp_fb_add_law(fb, "never above what is left", gdp_c_le(a, out_ms, left));
    }
    return fb;
}

static jev_law_agreement_t cap_held(void) {
    jev_law_rng_t r = jev_law_rng_new(43u);
    size_t checked = 0u;
    for (size_t i = 0u; i < 4000u; i++) {
        uint64_t left_pool[8] = {
            0u, 1u, 99u, 100u, 101u,
            (UINT64_C(1) << 32) - 1u,
            (UINT64_C(1) << 32) + 1u,
            (uint64_t)jev_law_rng_next(&r, 1000000000u) * UINT64_C(1000),
        };
        uint64_t local_pool[5] = { 0u, 1u, 100u, 3600000u, (UINT64_C(1) << 32) - 1u };
        uint64_t left = left_pool[jev_law_rng_next(&r, 8u)];
        uint64_t local = local_pool[jev_law_rng_next(&r, 5u)];
        uint64_t want = left < local ? left : local;
        uint64_t got = (uint64_t)jev_time_cap(left, local);
        if (got != want) {
            return jev_law_agree_failf(checked, "cap(%llu, %llu) = %llu vs %llu",
                                       (unsigned long long)left, (unsigned long long)local,
                                       (unsigned long long)got, (unsigned long long)want);
        }
        checked++;
    }
    return jev_law_agree_ok(checked);
}

/* ---- Registration ------------------------------------------------------ */

void jev_laws_register_time(gdp_arena_t *arena, jev_law_entries_t *out) {
    /* 1. parsed timeout */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "a zero timeout admitted as a limit";
        br[0].fun = build_parsed_timeout(arena, true);
        br[0].is_decision = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 2u, sizeof(*hl));
        hl[0].against = "TimeCore.parsed";
        hl[0].run = parsed_held;
        hl[0].exhaustive = false;
        hl[1].against = "TimeCore.parse on padded, oversized and junk text";
        hl[1].run = parse_held;
        hl[1].exhaustive = false;

        jev_law_entry_t e = {
            .area = "time",
            .name = "parsed timeout",
            .rule = NULL,
            .fun = build_parsed_timeout(arena, false),
            .broken = br,
            .n_broken = 1u,
            .held = hl,
            .n_held = 2u,
            .is_decision = true,
            .has_steps = false,
        };
        jev_law_entries_push(out, e);
    }

    /* 2. configured timeout */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "an unset setting that still takes a parsed value";
        br[0].fun = build_config_timeout(arena, true);
        br[0].is_decision = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "TimeCore.config";
        hl[0].run = config_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "time",
            .name = "configured timeout",
            .rule = NULL,
            .fun = build_config_timeout(arena, false),
            .broken = br,
            .n_broken = 1u,
            .held = hl,
            .n_held = 1u,
            .is_decision = true,
            .has_steps = false,
        };
        jev_law_entries_push(out, e);
    }

    /* 3. budget */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "a budget renewed mid-way";
        br[0].rule = build_budget_rule(arena, true);
        br[0].is_decision = false;
        br[0].has_steps = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "TimeCore.remaining on a moving clock";
        hl[0].run = budget_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "time",
            .name = "budget",
            .rule = build_budget_rule(arena, false),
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

    /* 4. local cap */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "a cap that narrows what is left without the local cap";
        br[0].fun = build_local_cap(arena, true);
        br[0].is_decision = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "TimeCore.cap past 2^32";
        hl[0].run = cap_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "time",
            .name = "local cap",
            .rule = NULL,
            .fun = build_local_cap(arena, false),
            .broken = br,
            .n_broken = 1u,
            .held = hl,
            .n_held = 1u,
            .is_decision = true,
            .has_steps = false,
        };
        jev_law_entries_push(out, e);
    }
}
