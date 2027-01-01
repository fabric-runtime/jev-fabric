#include "kit.h"
#include "jev_codec.h"
#include "jev_monitor_core.h"
#include "jev_print.h"
#include "jev_text.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Monitor laws (1:1 port of crates/jev-laws/src/monitor.rs)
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

static const gdp_c_t *or2(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y) {
    const gdp_c_t *xs[2] = { x, y };
    return gdp_c_or(a, xs, 2u);
}

static const gdp_c_t *or3(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y, const gdp_c_t *z) {
    const gdp_c_t *xs[3] = { x, y, z };
    return gdp_c_or(a, xs, 3u);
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

/* ---- WatchStop --------------------------------------------------------- */

static gdp_fun_builder_t *build_watch_stop(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, sloppy ? "WatchStopSloppy" : "WatchStop");
    gdp_fb_add_bool_input(fb, "finished");
    gdp_fb_add_bool_input(fb, "receipt");
    gdp_fb_add_input(fb, "lines");
    gdp_fb_add_input(fb, "elapsed");
    gdp_fb_add_input(fb, "duration");

    const gdp_c_t *finished = is_true(a, gdp_e_var(a, "finished"));
    const gdp_c_t *receipt = is_true(a, gdp_e_var(a, "receipt"));
    const gdp_e_t *lines = gdp_e_var(a, "lines");
    const gdp_e_t *elapsed = gdp_e_var(a, "elapsed");
    const gdp_e_t *duration = gdp_e_var(a, "duration");
    const gdp_e_t *k1024 = gdp_e_const(a, 1024u);

    const gdp_c_t *fin = or2(a, finished, receipt);
    const gdp_c_t *not_fin = gdp_c_not(a, fin);
    const gdp_c_t *at_lim = gdp_c_ge(a, lines, k1024);
    const gdp_c_t *not_lim = gdp_c_not(a, at_lim);
    const gdp_c_t *at_dead = sloppy ? gdp_c_gt(a, elapsed, duration) : gdp_c_ge(a, elapsed, duration);
    const gdp_c_t *not_dead = gdp_c_not(a, at_dead);

    gdp_fb_add_return(fb, "finish", bool_e(a, fin));
    gdp_fb_add_return(fb, "limit", bool_e(a, and2(a, not_fin, at_lim)));
    gdp_fb_add_return(fb, "deadline", bool_e(a, and3(a, not_fin, not_lim, at_dead)));
    gdp_fb_add_return(fb, "terminal", bool_e(a, fin));
    gdp_fb_add_return(fb, "poll", bool_e(a, and3(a, not_fin, not_lim, not_dead)));

    const gdp_c_t *o_finish = is_true(a, gdp_e_var(a, "finish"));
    const gdp_c_t *o_limit = is_true(a, gdp_e_var(a, "limit"));
    const gdp_c_t *o_deadline = is_true(a, gdp_e_var(a, "deadline"));
    const gdp_c_t *o_terminal = is_true(a, gdp_e_var(a, "terminal"));
    const gdp_c_t *o_poll = is_true(a, gdp_e_var(a, "poll"));

    if (!sloppy) {
        gdp_fb_add_law(fb,
                       "terminal_monitor_never_polls: a finished job stops the watch as terminal",
                       gdp_c_implies(a, fin, and3(a, o_finish, o_terminal, gdp_c_not(a, o_poll))));
        gdp_fb_add_law(fb,
                       "limited_monitor_never_polls: 1024 lines stop a running watch, not terminal",
                       gdp_c_implies(a, and2(a, not_fin, at_lim),
                                     and3(a, o_limit, gdp_c_not(a, o_terminal), gdp_c_not(a, o_poll))));
    }
    gdp_fb_add_law(fb, "expired_monitor_never_polls: at its deadline a watch stops",
                   gdp_c_implies(a, gdp_c_ge(a, elapsed, duration), gdp_c_not(a, o_poll)));
    if (!sloppy) {
        gdp_fb_add_law(fb,
                       "a watch polls only while running, under its limit and before its deadline",
                       gdp_c_implies(a, o_poll,
                                     and3(a, not_fin, gdp_c_lt(a, lines, k1024),
                                          gdp_c_lt(a, elapsed, duration))));
        gdp_fb_add_law(fb, "one stop reason at a time",
                       and4(a,
                            gdp_c_not(a, and2(a, o_finish, o_limit)),
                            gdp_c_not(a, and2(a, o_finish, o_deadline)),
                            gdp_c_not(a, and2(a, o_limit, o_deadline)),
                            gdp_c_implies(a, o_poll,
                                          gdp_c_not(a, or3(a, o_finish, o_limit, o_deadline)))));
    }
    return fb;
}

static jev_law_agreement_t stop_held(void) {
    jev_law_rng_t r = jev_law_rng_new(71u);
    size_t checked = 0u;
    for (size_t i = 0u; i < 6000u; i++) {
        uint64_t d_pool[5] = { 1u, 25u, 5000u, 300000u, (uint64_t)jev_law_rng_next(&r, 400000u) };
        uint64_t duration = d_pool[jev_law_rng_next(&r, 5u)];
        bool finished = jev_law_rng_next(&r, 3u) == 0u;
        bool receipt = jev_law_rng_next(&r, 3u) == 0u;
        uint64_t l_pool[7] = { 0u, 1u, 1023u, 1024u, 1025u, 2048u, (uint64_t)jev_law_rng_next(&r, 3000u) };
        uint64_t lines = l_pool[jev_law_rng_next(&r, 7u)];
        uint64_t e_pool[5] = {
            0u,
            duration > 0u ? (duration - 1u) : 0u,
            duration,
            duration + 1u,
            (uint64_t)jev_law_rng_next(&r, 400000u),
        };
        uint64_t elapsed = e_pool[jev_law_rng_next(&r, 5u)];

        bool w_finish = finished || receipt;
        bool w_limit = !w_finish && lines >= 1024u;
        bool w_deadline = !w_finish && !w_limit && elapsed >= duration;
        bool w_terminal = w_finish;
        bool w_poll = !w_finish && !w_limit && !w_deadline;

        jev_monitor_summary_t summary = { .lines = (size_t)lines, .batches = 0u, .finished = finished };
        const char *receipt_str = receipt ? "{\"state\":\"exited\"}" : "";
        size_t receipt_len = receipt ? strlen(receipt_str) : 0u;
        jev_monitor_decision_t d = jev_monitor_decide(&summary, receipt_str, receipt_len, elapsed, duration);

        bool g_finish = d.should_stop && d.reason == JEV_MONITOR_STOP_FINISHED;
        bool g_limit = d.should_stop && d.reason == JEV_MONITOR_STOP_OUTPUT_LIMIT;
        bool g_deadline = d.should_stop && d.reason == JEV_MONITOR_STOP_DEADLINE;
        bool g_terminal = d.should_stop && d.terminal;
        bool g_poll = !d.should_stop;

        if (g_finish != w_finish || g_limit != w_limit || g_deadline != w_deadline ||
            g_terminal != w_terminal || g_poll != w_poll) {
            return jev_law_agree_failf(checked, "decide(%d, %d, %llu, %llu, %llu) mismatch",
                                       (int)finished, (int)receipt, (unsigned long long)lines,
                                       (unsigned long long)elapsed, (unsigned long long)duration);
        }
        checked++;
    }
    return jev_law_agree_ok(checked);
}

/* ---- WatchChannel ------------------------------------------------------ */

enum {
    CH_OP_LINE = 0,
    CH_OP_FLUSH = 1,
};

static gdp_rule_builder_t *build_watch_channel(gdp_arena_t *a, bool sloppy) {
    gdp_rule_builder_t *rb = (gdp_rule_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*rb));
    gdp_rb_init(rb, a, sloppy ? "WatchChannelSloppy" : "WatchChannel");
    gdp_rb_add_choice_input(rb, "op", 2u);
    gdp_rb_add_bool_input(rb, "hit");
    gdp_rb_add_bool_input(rb, "clipped");

    const gdp_c_t *is_line = gdp_c_is_choice(a, "op", CH_OP_LINE);
    const gdp_c_t *is_flush = gdp_c_is_choice(a, "op", CH_OP_FLUSH);
    const gdp_c_t *hit = is_true(a, gdp_e_var(a, "hit"));
    const gdp_c_t *clipped = is_true(a, gdp_e_var(a, "clipped"));

    const gdp_e_t *emitted = gdp_e_var(a, "emitted");
    const gdp_e_t *pending = gdp_e_var(a, "pending");
    const gdp_e_t *clips = gdp_e_var(a, "clips");
    const gdp_e_t *batches = gdp_e_var(a, "batches");
    const gdp_e_t *k0 = gdp_e_const(a, 0u);
    const gdp_e_t *k1 = gdp_e_const(a, 1u);
    const gdp_e_t *k32 = gdp_e_const(a, 32u);
    const gdp_e_t *k1024 = gdp_e_const(a, 1024u);

    const gdp_c_t *take_c = sloppy
        ? and2(a, is_line, hit)
        : and3(a, is_line, hit, gdp_c_lt(a, emitted, k1024));
    const gdp_c_t *full_c = sloppy
        ? and3(a, is_line, hit, gdp_c_ge(a, gdp_e_add(a, pending, k1), k32))
        : and4(a, is_line, hit, gdp_c_lt(a, emitted, k1024),
               gdp_c_ge(a, gdp_e_add(a, pending, k1), k32));
    const gdp_c_t *flushing_c = and2(a, is_flush, gdp_c_gt(a, pending, k0));

    gdp_rb_add_flag(rb, "take", take_c);
    gdp_rb_add_flag(rb, "full", full_c);
    gdp_rb_add_flag(rb, "flushing", flushing_c);

    const gdp_c_t *f_take = gdp_c_flag(a, "take");
    const gdp_c_t *f_emit_batch = or2(a, gdp_c_flag(a, "full"), gdp_c_flag(a, "flushing"));

    gdp_rb_add_state(rb, "emitted", k0, gdp_e_if(a, f_take, gdp_e_add(a, emitted, k1), emitted));
    gdp_rb_add_state(rb, "pending", k0,
                     gdp_e_if(a, f_emit_batch, k0,
                              gdp_e_if(a, f_take, gdp_e_add(a, pending, k1), pending)));
    gdp_rb_add_state(rb, "clips", k0,
                     gdp_e_if(a, f_emit_batch, k0,
                              gdp_e_if(a, and2(a, f_take, clipped), gdp_e_add(a, clips, k1), clips)));
    gdp_rb_add_state(rb, "batches", k0,
                     gdp_e_if(a, f_emit_batch, gdp_e_add(a, batches, k1), batches));

    gdp_rb_add_law(rb, "at most 1024 lines a stream are emitted", gdp_c_le(a, emitted, k1024));
    if (!sloppy) {
        gdp_rb_add_law(rb, "a pending batch holds fewer than 32 lines", gdp_c_lt(a, pending, k32));
        gdp_rb_add_law(rb, "pending lines were emitted; clipped ones are among them",
                       and2(a, gdp_c_le(a, clips, pending), gdp_c_le(a, pending, emitted)));
        gdp_rb_add_law(rb, "every batch and pending line came from lines emitted",
                       gdp_c_le(a, gdp_e_add(a, batches, pending), emitted));

        const gdp_e_t *a_emitted = gdp_e_next(a, emitted);
        const gdp_e_t *a_pending = gdp_e_next(a, pending);
        const gdp_e_t *a_clips = gdp_e_next(a, clips);
        const gdp_e_t *a_batches = gdp_e_next(a, batches);

        gdp_rb_add_step_law_when(
            rb,
            "full_channel_cannot_emit: a stream at 1024 lines emits nothing more",
            and2(a, is_line, gdp_c_ge(a, emitted, k1024)),
            and3(a, gdp_c_eq(a, a_emitted, emitted),
                 gdp_c_eq(a, a_pending, pending),
                 gdp_c_eq(a, a_batches, batches)),
            1u);
        gdp_rb_add_step_law_when(
            rb,
            "disabled_filter_emits_nothing: an unmatched line changes nothing",
            and2(a, is_line, gdp_c_not(a, hit)),
            and4(a, gdp_c_eq(a, a_emitted, emitted),
                 gdp_c_eq(a, a_pending, pending),
                 gdp_c_eq(a, a_clips, clips),
                 gdp_c_eq(a, a_batches, batches)),
            1u);
        gdp_rb_add_step_law_when(
            rb,
            "a flush empties the pending batch",
            is_flush,
            and2(a, gdp_c_eq(a, a_pending, k0), gdp_c_eq(a, a_clips, k0)),
            1u);
        gdp_rb_add_step_law(
            rb,
            "a batch is emitted only full, or by a flush with lines pending",
            and2(a,
                 gdp_c_implies(a, gdp_c_gt(a, a_batches, batches), gdp_c_eq(a, a_pending, k0)),
                 gdp_c_le(a, a_batches, gdp_e_add(a, batches, k1))));
    }
    return rb;
}

static jev_law_agreement_t channel_held(void) {
    static const char *const words[10] = {
        "", " ", "m", "mm", "x", " m ", "m 1", "m 2", "abc", "\tm"
    };
    jev_law_rng_t r = jev_law_rng_new(71u);
    size_t checked = 0u;

    for (size_t trial = 0u; trial < 40u; trial++) {
        uint64_t st_emitted = 0u, st_pending = 0u, st_clips = 0u, st_batches = 0u;
        jev_monitor_channel_t ch;
        jev_monitor_channel_init(&ch);

        for (uint32_t i = 0u; i < 1400u; i++) {
            int op = (jev_law_rng_next(&r, 40u) == 0u) ? CH_OP_FLUSH : CH_OP_LINE;
            char text_buf[64];
            const char *text = NULL;
            size_t text_len = 0u;
            if (jev_law_rng_next(&r, 3u) == 0u) {
                text = words[jev_law_rng_next(&r, 10u)];
                text_len = strlen(text);
            } else {
                int n = snprintf(text_buf, sizeof(text_buf), "m %zu", jev_law_rng_next(&r, 1u << 20));
                text = text_buf;
                text_len = n > 0 ? (size_t)n : 0u;
            }
            bool clipped = jev_law_rng_next(&r, 5u) == 0u;
            bool hit = jev_monitor_limited_match(text, text_len, "m", 1u,
                                                 ch.previous, ch.previous_len, true, NULL, NULL);

            jev_strvec_t outs;
            jev_strvec_init(&outs);
            if (op == CH_OP_FLUSH) {
                jev_monitor_flush("stdout", 6u, &ch, &outs);
            } else {
                jev_monitor_line_t ln = {
                    .text = jev_xstrndup(text, text_len),
                    .text_len = text_len,
                    .clipped = clipped,
                };
                jev_monitor_push("stdout", 6u, &ch, ln, i + 1u, "m", 1u, JEV_MONITOR_BATCH_MAX, &outs);
            }

            size_t batch_outs = 0u;
            for (size_t oi = 0u; oi < outs.len; oi++) {
                if (jev_str_starts_with(jev_str_make(outs.items[oi], outs.lens[oi]),
                                        "{\"type\":\"monitor.batch\"")) {
                    batch_outs++;
                }
            }
            if (outs.len != batch_outs) {
                jev_strvec_free(&outs);
                jev_monitor_channel_free(&ch);
                return jev_law_agree_fail(checked, "push printed something other than batches");
            }
            if (batch_outs > 0u) {
                jev_json_t *v = NULL;
                if (jev_codec_parse(outs.items[0], outs.lens[0], &v, NULL) && v) {
                    const jev_json_t *lines = jev_json_field(v, "lines");
                    if (lines && lines->kind == JEV_JSON_ARR &&
                        lines->u.arr.len > JEV_MONITOR_BATCH_MAX) {
                        jev_json_free(v);
                        jev_strvec_free(&outs);
                        jev_monitor_channel_free(&ch);
                        return jev_law_agree_fail(checked, "a batch of more than 32 lines");
                    }
                    jev_json_free(v);
                }
            }
            jev_strvec_free(&outs);

            bool f_take = (op == CH_OP_LINE) && hit && st_emitted < 1024u;
            bool f_full = f_take && (st_pending + 1u >= 32u);
            bool f_flushing = (op == CH_OP_FLUSH) && st_pending > 0u;
            if (f_take) st_emitted++;
            if (f_full || f_flushing) {
                st_pending = 0u;
                st_clips = 0u;
                st_batches++;
            } else if (f_take) {
                st_pending++;
                if (clipped) st_clips++;
            }

            checked++;
            if (st_emitted != (uint64_t)ch.emitted ||
                st_pending != (uint64_t)ch.pending.lines.len ||
                st_clips != (uint64_t)ch.pending.clipped ||
                st_batches != (uint64_t)ch.batches) {
                jev_law_agreement_t fail = jev_law_agree_failf(
                    checked, "channel mismatch: rule=(%llu,%llu,%llu,%llu) real=(%zu,%zu,%zu,%zu)",
                    (unsigned long long)st_emitted, (unsigned long long)st_pending,
                    (unsigned long long)st_clips, (unsigned long long)st_batches,
                    ch.emitted, ch.pending.lines.len, ch.pending.clipped, ch.batches);
                jev_monitor_channel_free(&ch);
                return fail;
            }
        }
        jev_monitor_channel_free(&ch);
    }
    return jev_law_agree_ok(checked);
}

/* ---- WatchFilter ------------------------------------------------------- */

static gdp_fun_builder_t *build_watch_filter(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, sloppy ? "WatchFilterSloppy" : "WatchFilter");
    gdp_fb_add_bool_input(fb, "allowed");
    gdp_fb_add_bool_input(fb, "blank");
    gdp_fb_add_bool_input(fb, "contains");
    gdp_fb_add_bool_input(fb, "same");

    const gdp_c_t *allowed = is_true(a, gdp_e_var(a, "allowed"));
    const gdp_c_t *blank = is_true(a, gdp_e_var(a, "blank"));
    const gdp_c_t *contains = is_true(a, gdp_e_var(a, "contains"));
    const gdp_c_t *same = is_true(a, gdp_e_var(a, "same"));

    const gdp_c_t *emit_c = sloppy
        ? and3(a, allowed, gdp_c_not(a, blank), contains)
        : and4(a, allowed, gdp_c_not(a, blank), contains, gdp_c_not(a, same));
    gdp_fb_add_return(fb, "emit", bool_e(a, emit_c));

    const gdp_c_t *o_emit = is_true(a, gdp_e_var(a, "emit"));
    gdp_fb_add_law(fb, "a consecutive duplicate is never emitted twice",
                   gdp_c_implies(a, same, gdp_c_not(a, o_emit)));
    if (!sloppy) {
        gdp_fb_add_law(fb, "a blank line, or one without the literal, is never emitted",
                       gdp_c_implies(a, or2(a, blank, gdp_c_not(a, contains)),
                                     gdp_c_not(a, o_emit)));
        gdp_fb_add_law(fb, "disabled_filter_emits_nothing",
                       gdp_c_implies(a, gdp_c_not(a, allowed), gdp_c_not(a, o_emit)));
    }
    return fb;
}

static bool slice_contains(jev_str_t hay, const char *needle, size_t nlen) {
    if (nlen == 0u) return true;
    if (nlen > hay.len) return false;
    for (size_t i = 0u; i + nlen <= hay.len; i++) {
        if (memcmp(hay.ptr + i, needle, nlen) == 0) return true;
    }
    return false;
}

static jev_law_agreement_t filter_held(void) {
    static const char *const pieces[10] = {
        "", " ", "\t", "ab", "a", "b", "\xc3\xa9", "\xf0\x9f\x99\x82", "x\n", "\x0b"
    };
    static const char *const literals[5] = {
        "a", "ab", "\xc3\xa9", "\xf0\x9f\x99\x82", " "
    };

    jev_law_rng_t r = jev_law_rng_new(73u);
    size_t checked = 0u;
    jev_buf_t text;
    jev_buf_init(&text);

    for (size_t i = 0u; i < 8000u; i++) {
        jev_buf_clear(&text);
        size_t n = jev_law_rng_next(&r, 4u);
        for (size_t j = 0u; j < n; j++) {
            jev_buf_append_c(&text, pieces[jev_law_rng_next(&r, 10u)]);
        }
        const char *lit = literals[jev_law_rng_next(&r, 5u)];
        size_t lit_len = strlen(lit);
        jev_str_t trimmed = jev_text_trim(jev_buf_cstr(&text), text.len);

        const char *prev_ptr = NULL;
        size_t prev_len = 0u;
        if (jev_law_rng_next(&r, 2u) == 0u) {
            prev_ptr = trimmed.ptr;
            prev_len = trimmed.len;
        } else {
            prev_ptr = pieces[jev_law_rng_next(&r, 10u)];
            prev_len = strlen(prev_ptr);
        }
        bool allowed = jev_law_rng_next(&r, 5u) != 0u;
        bool want_emit = allowed && (trimmed.len > 0u) &&
                         slice_contains(trimmed, lit, lit_len) &&
                         !jev_str_eq(trimmed, jev_str_make(prev_ptr, prev_len));

        char *got = NULL;
        size_t got_len = 0u;
        bool matched = jev_monitor_limited_match(jev_buf_cstr(&text), text.len, lit, lit_len,
                                                 prev_ptr, prev_len, allowed, &got, &got_len);
        bool ok = (matched == want_emit) &&
                  (!matched || jev_str_eq(jev_str_make(got, got_len), trimmed));
        free(got);
        if (!ok) {
            jev_buf_free(&text);
            return jev_law_agree_fail(checked, "limited_match mismatch");
        }
        checked++;
    }
    jev_buf_free(&text);
    return jev_law_agree_ok(checked);
}

/* ---- WatchFrame -------------------------------------------------------- */

static gdp_rule_builder_t *build_watch_frame(gdp_arena_t *a, bool sloppy) {
    gdp_rule_builder_t *rb = (gdp_rule_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*rb));
    gdp_rb_init(rb, a, sloppy ? "WatchFrameSloppy" : "WatchFrame");
    gdp_rb_add_input(rb, "add");
    gdp_rb_add_bool_input(rb, "ends");

    const gdp_e_t *add = gdp_e_var(a, "add");
    const gdp_c_t *ends = is_true(a, gdp_e_var(a, "ends"));
    const gdp_c_t *not_ends = is_false(a, gdp_e_var(a, "ends"));
    const gdp_e_t *len = gdp_e_var(a, "len");
    const gdp_e_t *clipped_v = gdp_e_var(a, "clipped");
    const gdp_c_t *clipped = is_true(a, clipped_v);
    const gdp_e_t *line = gdp_e_var(a, "line");
    const gdp_e_t *k0 = gdp_e_const(a, 0u);
    const gdp_e_t *k4096 = gdp_e_const(a, 4096u);
    const gdp_e_t *cap_e = gdp_e_const(a, sloppy ? 4097u : 4096u);

    gdp_rb_add_flag(rb, "clips", or2(a, clipped, gdp_c_gt(a, gdp_e_add(a, len, add), k4096)));

    const gdp_e_t *clamped = gdp_e_min(a, gdp_e_add(a, len, add), cap_e);
    gdp_rb_add_state(rb, "len", k0,
                     gdp_e_if(a, ends, k0, gdp_e_if(a, clipped, len, clamped)));
    gdp_rb_add_state(rb, "clipped", k0,
                     bool_e(a, and2(a, gdp_c_flag(a, "clips"), not_ends)));
    gdp_rb_add_state(rb, "line", k0,
                     gdp_e_if(a, ends, gdp_e_if(a, clipped, len, clamped), line));

    gdp_rb_add_law(rb, "a partial line never passes 4096 characters", gdp_c_le(a, len, k4096));
    if (!sloppy) {
        gdp_rb_add_law(rb, "nor does a completed one", gdp_c_le(a, line, k4096));
        gdp_rb_add_step_law_when(
            rb,
            "a clipped partial line ignores further input",
            and2(a, clipped, not_ends),
            and2(a, gdp_c_eq(a, gdp_e_next(a, len), len), is_true(a, gdp_e_next(a, clipped_v))),
            1u);
        gdp_rb_add_step_law_when(
            rb,
            "a completed line starts the next one empty",
            ends,
            and2(a, gdp_c_eq(a, gdp_e_next(a, len), k0), is_false(a, gdp_e_next(a, clipped_v))),
            1u);
    }
    return rb;
}

static jev_law_agreement_t frame_held(void) {
    static const char *const chars[4] = { "a", "\xc3\xa9", "\xf0\x9f\x99\x82", " " };
    static const size_t clens[4] = { 1u, 2u, 4u, 1u };

    jev_law_rng_t r = jev_law_rng_new(79u);
    size_t checked = 0u;
    jev_buf_t chunk;
    jev_buf_init(&chunk);

    for (size_t trial = 0u; trial < 300u; trial++) {
        uint64_t st_len = 0u, st_line = 0u;
        bool st_clipped = false;
        jev_monitor_frame_t fr;
        jev_monitor_frame_init(&fr);
        uint64_t line = 0u;

        for (size_t step = 0u; step < 30u; step++) {
            size_t n_pool[8] = {
                0u, 1u, 7u, 1000u, 4095u, 4096u, 4097u, jev_law_rng_next(&r, 9000u)
            };
            size_t n = n_pool[jev_law_rng_next(&r, 8u)];
            size_t ci = jev_law_rng_next(&r, 4u);
            bool ends = jev_law_rng_next(&r, 3u) == 0u;

            jev_buf_clear(&chunk);
            jev_buf_reserve(&chunk, n * clens[ci] + 1u);
            for (size_t k = 0u; k < n; k++) {
                jev_buf_append(&chunk, chars[ci], clens[ci]);
            }
            if (ends) jev_buf_push(&chunk, '\n');

            jev_monitor_frame_t next_fr;
            jev_monitor_linevec_t lines;
            jev_monitor_frame_chunk(&fr, jev_buf_cstr(&chunk), chunk.len, false,
                                    JEV_MONITOR_LINE_MAX, &next_fr, &lines);
            if (lines.len != (ends ? 1u : 0u)) {
                size_t got_n = lines.len;
                jev_monitor_linevec_free(&lines);
                jev_monitor_frame_free(&next_fr);
                jev_monitor_frame_free(&fr);
                jev_buf_free(&chunk);
                return jev_law_agree_failf(checked, "frame_chunk completed %zu lines", got_n);
            }
            if (lines.len > 0u) {
                line = (uint64_t)jev_text_cp_length(lines.items[0].text, lines.items[0].text_len);
            }
            jev_monitor_linevec_free(&lines);
            jev_monitor_frame_free(&fr);
            fr = next_fr;

            uint64_t add = (uint64_t)n;
            bool f_clips = st_clipped || (st_len + add > 4096u);
            uint64_t clamped = (st_len + add < 4096u) ? (st_len + add) : 4096u;
            uint64_t new_line = ends ? (st_clipped ? st_len : clamped) : st_line;
            uint64_t new_len = ends ? 0u : (st_clipped ? st_len : clamped);
            bool new_clipped = f_clips && !ends;
            st_len = new_len;
            st_clipped = new_clipped;
            st_line = new_line;

            checked++;
            uint64_t real_len = (uint64_t)jev_text_cp_length(fr.partial ? fr.partial : "",
                                                             fr.partial_len);
            if (st_len != real_len || st_clipped != fr.clipped || st_line != line) {
                jev_law_agreement_t fail = jev_law_agree_failf(
                    checked, "frame mismatch: rule=(%llu,%d,%llu) real=(%llu,%d,%llu)",
                    (unsigned long long)st_len, (int)st_clipped, (unsigned long long)st_line,
                    (unsigned long long)real_len, (int)fr.clipped, (unsigned long long)line);
                jev_monitor_frame_free(&fr);
                jev_buf_free(&chunk);
                return fail;
            }
        }
        jev_monitor_frame_free(&fr);
    }
    jev_buf_free(&chunk);
    return jev_law_agree_ok(checked);
}

/* ---- WatchCursor ------------------------------------------------------- */

enum {
    EV_OUTPUT = 0,
    EV_LOSSY_OUTPUT = 1,
    EV_SPOOL = 2,
    EV_FINISHED = 3,
    EV_OTHER = 4,
    EV_INVALID = 5,
};

static gdp_rule_builder_t *build_watch_cursor(gdp_arena_t *a, bool sloppy) {
    gdp_rule_builder_t *rb = (gdp_rule_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*rb));
    gdp_rb_init(rb, a, sloppy ? "WatchCursorSloppy" : "WatchCursor");
    gdp_rb_add_input(rb, "seq");
    gdp_rb_add_choice_input(rb, "kind", 6u);

    const gdp_e_t *seq = gdp_e_var(a, "seq");
    const gdp_e_t *last = gdp_e_var(a, "last");
    const gdp_e_t *losses = gdp_e_var(a, "losses");
    const gdp_e_t *notices = gdp_e_var(a, "notices");
    const gdp_e_t *finished_v = gdp_e_var(a, "finished");
    const gdp_c_t *finished = is_true(a, finished_v);
    const gdp_e_t *k0 = gdp_e_const(a, 0u);
    const gdp_e_t *k1 = gdp_e_const(a, 1u);

    const gdp_c_t *is_inv = gdp_c_is_choice(a, "kind", EV_INVALID);
    const gdp_c_t *not_inv = gdp_c_not(a, is_inv);
    const gdp_c_t *is_lossy_kind = or2(a, gdp_c_is_choice(a, "kind", EV_LOSSY_OUTPUT),
                                       gdp_c_is_choice(a, "kind", EV_SPOOL));
    const gdp_c_t *is_fin_kind = gdp_c_is_choice(a, "kind", EV_FINISHED);

    gdp_rb_add_flag(rb, "fresh", and2(a, not_inv, gdp_c_gt(a, seq, last)));
    gdp_rb_add_flag(rb, "gap", and2(a, not_inv, gdp_c_gt(a, seq, gdp_e_add(a, last, k1))));
    gdp_rb_add_flag(rb, "lossy", and3(a, not_inv, gdp_c_gt(a, seq, last), is_lossy_kind));

    const gdp_c_t *f_fresh = gdp_c_flag(a, "fresh");
    const gdp_c_t *f_gap = gdp_c_flag(a, "gap");
    const gdp_c_t *f_lossy = gdp_c_flag(a, "lossy");

    const gdp_e_t *loss_add = gdp_e_if(
        a, is_inv, k1,
        gdp_e_add(a, gdp_e_if(a, f_gap, k1, k0), gdp_e_if(a, f_lossy, k1, k0)));
    const gdp_e_t *notice_add = sloppy
        ? gdp_e_if(a, f_gap, k0,
                   gdp_e_if(a, is_inv, k1, gdp_e_if(a, f_lossy, k1, k0)))
        : loss_add;

    gdp_rb_add_state(rb, "last", k0, gdp_e_if(a, f_fresh, seq, last));
    gdp_rb_add_state(rb, "losses", k0, gdp_e_add(a, losses, loss_add));
    gdp_rb_add_state(rb, "notices", k0, gdp_e_add(a, notices, notice_add));
    gdp_rb_add_state(rb, "finished", k0,
                     bool_e(a, or2(a, finished, and2(a, f_fresh, is_fin_kind))));

    gdp_rb_add_law(rb, "every counted loss is disclosed by exactly one monitor.loss record",
                   gdp_c_eq(a, losses, notices));
    if (!sloppy) {
        const gdp_e_t *a_last = gdp_e_next(a, last);
        const gdp_e_t *a_losses = gdp_e_next(a, losses);
        const gdp_c_t *a_fin = is_true(a, gdp_e_next(a, finished_v));

        gdp_rb_add_step_law(rb, "the cursor never goes back", gdp_c_ge(a, a_last, last));
        gdp_rb_add_step_law_when(
            rb,
            "a replay at or before the cursor changes nothing",
            and2(a, not_inv, gdp_c_le(a, seq, last)),
            and4(a,
                 gdp_c_eq(a, a_last, last),
                 gdp_c_eq(a, a_losses, losses),
                 gdp_c_implies(a, a_fin, finished),
                 gdp_c_implies(a, finished, a_fin)),
            1u);
        gdp_rb_add_step_law_when(
            rb,
            "a sequence gap counts one loss before the event past it",
            and2(a, not_inv, gdp_c_gt(a, seq, gdp_e_add(a, last, k1))),
            gdp_c_ge(a, a_losses, gdp_e_add(a, losses, k1)),
            1u);
    }
    return rb;
}

static void build_event_line(jev_buf_t *out, uint64_t seq, int kind) {
    jev_buf_clear(out);
    switch (kind) {
        case EV_OUTPUT:
            jev_buf_append_fmt(out,
                "{\"sequence\":%llu,\"type\":\"process.output\",\"data\":"
                "{\"stream\":\"stdout\",\"offset\":0,\"bytes\":0,\"omittedBytes\":0,\"text\":",
                (unsigned long long)seq);
            jev_print_quote_into(out, "m line\nm ", 9u);
            jev_buf_append_c(out, "}}");
            break;
        case EV_LOSSY_OUTPUT:
            jev_buf_append_fmt(out,
                "{\"sequence\":%llu,\"type\":\"process.output\",\"data\":"
                "{\"stream\":\"stdout\",\"offset\":0,\"bytes\":0,\"omittedBytes\":%llu,\"text\":",
                (unsigned long long)seq, (unsigned long long)(1u + (seq % 9u)));
            jev_print_quote_into(out, "m\n", 2u);
            jev_buf_append_c(out, "}}");
            break;
        case EV_SPOOL:
            jev_buf_append_fmt(out,
                "{\"sequence\":%llu,\"type\":\"process.spool_limit\",\"data\":{\"stream\":\"stderr\"}}",
                (unsigned long long)seq);
            break;
        case EV_FINISHED:
            jev_buf_append_fmt(out,
                "{\"sequence\":%llu,\"type\":\"job.finished\",\"data\":{\"receiptAvailable\":true}}",
                (unsigned long long)seq);
            break;
        case EV_OTHER:
            jev_buf_append_fmt(out,
                "{\"sequence\":%llu,\"type\":\"job.started\",\"data\":{}}",
                (unsigned long long)seq);
            break;
        default:
            jev_buf_append_fmt(out, "{\"sequence\":%llu,", (unsigned long long)seq);
            break;
    }
}

static jev_law_agreement_t cursor_held(void) {
    static const int kinds[6] = {
        EV_OUTPUT, EV_LOSSY_OUTPUT, EV_SPOOL, EV_FINISHED, EV_OTHER, EV_INVALID
    };
    static const int64_t deltas[8] = { -2, -1, 0, 1, 1, 1, 2, 5 };

    jev_law_rng_t r = jev_law_rng_new(83u);
    size_t checked = 0u;
    jev_buf_t line;
    jev_buf_init(&line);

    for (size_t trial = 0u; trial < 300u; trial++) {
        uint64_t st_last = 0u, st_losses = 0u, st_notices = 0u;
        bool st_finished = false;
        jev_monitor_model_t m;
        jev_monitor_model_init(&m);
        uint64_t notices = 0u;

        for (size_t step = 0u; step < 40u; step++) {
            int kind = kinds[jev_law_rng_next(&r, 6u)];
            int64_t delta = deltas[jev_law_rng_next(&r, 8u)];
            int64_t raw_seq = (int64_t)m.last + delta;
            uint64_t seq = raw_seq > 0 ? (uint64_t)raw_seq : 0u;

            build_event_line(&line, seq, kind);
            jev_strvec_t outs;
            jev_strvec_init(&outs);
            jev_monitor_consume_line(jev_buf_cstr(&line), line.len, &m, "m", 1u,
                                     JEV_MONITOR_BATCH_MAX, &outs);
            for (size_t oi = 0u; oi < outs.len; oi++) {
                if (jev_str_starts_with(jev_str_make(outs.items[oi], outs.lens[oi]),
                                        "{\"type\":\"monitor.loss\"")) {
                    notices++;
                }
            }
            jev_strvec_free(&outs);

            bool f_fresh = (kind != EV_INVALID) && (seq > st_last);
            bool f_gap = (kind != EV_INVALID) && (seq > st_last + 1u);
            bool f_lossy = f_fresh && (kind == EV_LOSSY_OUTPUT || kind == EV_SPOOL);
            uint64_t delta_l = (kind == EV_INVALID)
                ? 1u
                : ((f_gap ? 1u : 0u) + (f_lossy ? 1u : 0u));
            if (f_fresh) st_last = seq;
            st_losses += delta_l;
            st_notices += delta_l;
            st_finished = st_finished || (f_fresh && kind == EV_FINISHED);

            checked++;
            if (st_last != (uint64_t)m.last || st_losses != (uint64_t)m.losses ||
                st_notices != notices || st_finished != m.finished) {
                jev_law_agreement_t fail = jev_law_agree_failf(
                    checked, "cursor mismatch: rule=(%llu,%llu,%llu,%d) real=(%u,%zu,%llu,%d)",
                    (unsigned long long)st_last, (unsigned long long)st_losses,
                    (unsigned long long)st_notices, (int)st_finished,
                    (unsigned)m.last, m.losses, (unsigned long long)notices, (int)m.finished);
                jev_monitor_model_free(&m);
                jev_buf_free(&line);
                return fail;
            }
        }
        jev_monitor_model_free(&m);
    }
    jev_buf_free(&line);
    return jev_law_agree_ok(checked);
}

/* ---- Registration ------------------------------------------------------ */

void jev_laws_register_monitor(gdp_arena_t *arena, jev_law_entries_t *out) {
    /* 1. watch stop */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "a watch that polls at its deadline";
        br[0].fun = build_watch_stop(arena, true);
        br[0].is_decision = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "MonitorCore.decide (fun.compare)";
        hl[0].run = stop_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "monitor",
            .name = "watch stop",
            .rule = NULL,
            .fun = build_watch_stop(arena, false),
            .broken = br,
            .n_broken = 1u,
            .held = hl,
            .n_held = 1u,
            .is_decision = true,
            .has_steps = false,
        };
        jev_law_entries_push(out, e);
    }

    /* 2. watch channel */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "a stream without its 1024-line cap";
        br[0].rule = build_watch_channel(arena, true);
        br[0].is_decision = false;
        br[0].has_steps = false;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "MonitorCore.push and flush (1400-line runs through the real filter)";
        hl[0].run = channel_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "monitor",
            .name = "watch channel",
            .rule = build_watch_channel(arena, false),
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

    /* 3. watch filter */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "a filter that repeats a consecutive duplicate";
        br[0].fun = build_watch_filter(arena, true);
        br[0].is_decision = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "MonitorCore.limited_match / Core.monitor on random text";
        hl[0].run = filter_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "monitor",
            .name = "watch filter",
            .rule = NULL,
            .fun = build_watch_filter(arena, false),
            .broken = br,
            .n_broken = 1u,
            .held = hl,
            .n_held = 1u,
            .is_decision = true,
            .has_steps = false,
        };
        jev_law_entries_push(out, e);
    }

    /* 4. watch frame */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "framing that clips one character late";
        br[0].rule = build_watch_frame(arena, true);
        br[0].is_decision = false;
        br[0].has_steps = false;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "MonitorCore.frame_chunk on random chunks";
        hl[0].run = frame_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "monitor",
            .name = "watch frame",
            .rule = build_watch_frame(arena, false),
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

    /* 5. watch cursor */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "an eviction counted without its monitor.loss record";
        br[0].rule = build_watch_cursor(arena, true);
        br[0].is_decision = false;
        br[0].has_steps = false;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "MonitorCore.consume_line on random event streams";
        hl[0].run = cursor_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "monitor",
            .name = "watch cursor",
            .rule = build_watch_cursor(arena, false),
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
