#if !defined(_POSIX_C_SOURCE) && (defined(__linux__) || defined(__APPLE__) || defined(__unix__))
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "kit.h"
#include "jev_jobs_core.h"
#include "jev_text.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* =========================================================================
 * Durable jobs laws (1:1 port of crates/jev-laws/src/jobs.rs)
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

static const gdp_e_t *bool_e(gdp_arena_t *a, const gdp_c_t *c) {
    return gdp_e_if(a, c, gdp_e_const(a, 1u), gdp_e_const(a, 0u));
}

/* ---- EventRing --------------------------------------------------------- */

static gdp_rule_builder_t *build_event_ring(gdp_arena_t *a, bool sloppy) {
    gdp_rule_builder_t *rb = (gdp_rule_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*rb));
    gdp_rb_init(rb, a, sloppy ? "EventRingSloppy" : "EventRing");
    gdp_rb_add_input(rb, "tick");

    const gdp_e_t *next = gdp_e_var(a, "next");
    const gdp_e_t *kept = gdp_e_var(a, "kept");
    const gdp_e_t *k0 = gdp_e_const(a, 0u);
    const gdp_e_t *k1 = gdp_e_const(a, 1u);
    const gdp_e_t *k64 = gdp_e_const(a, 64u);

    gdp_rb_add_state(rb, "next", k1, gdp_e_add(a, next, k1));
    gdp_rb_add_state(rb, "kept", k0,
                     sloppy ? gdp_e_add(a, kept, k1)
                            : gdp_e_if(a, gdp_c_lt(a, kept, k64), gdp_e_add(a, kept, k1), kept));

    gdp_rb_add_law(rb, "at most 64 events are retained", gdp_c_le(a, kept, k64));
    if (!sloppy) {
        gdp_rb_add_law(rb, "only events made are retained",
                       gdp_c_le(a, gdp_e_add(a, kept, k1), next));
        gdp_rb_add_step_law(rb, "a sequence number is never reused: the next one only grows",
                            gdp_c_eq(a, gdp_e_next(a, next), gdp_e_add(a, next, k1)));
    }
    return rb;
}

static jev_law_agreement_t ring_held(void) {
    size_t checked = 0u;
    for (size_t trial = 0u; trial < 200u; trial++) {
        uint64_t st_next = 1u;
        uint64_t st_kept = 0u;
        jev_jobs_ring_t ring;
        jev_jobs_ring_init(&ring);

        for (size_t step = 0u; step < 150u; step++) {
            jev_jobs_ring_event(&ring, "x", 1u, "{}", 2u);
            st_next += 1u;
            if (st_kept < 64u) st_kept += 1u;
            checked++;

            if (st_next != (uint64_t)ring.next || st_kept != (uint64_t)ring.newest.len) {
                jev_law_agreement_t fail = jev_law_agree_failf(
                    checked, "ring mismatch: rule=(%llu,%llu) real=(%u,%zu)",
                    (unsigned long long)st_next, (unsigned long long)st_kept,
                    (unsigned)ring.next, ring.newest.len);
                jev_jobs_ring_free(&ring);
                return fail;
            }
            /* newest is stored newest-first; oldest-to-newest is reverse order */
            size_t cnt = ring.newest.len;
            for (size_t j = 0u; j < cnt; j++) {
                size_t idx = cnt - 1u - j;
                uint32_t seq = 0u;
                (void)jev_jobs_sequence(ring.newest.items[idx], ring.newest.lens[idx], &seq);
                uint32_t expected = ring.next - (uint32_t)cnt + (uint32_t)j;
                if (seq != expected) {
                    jev_jobs_ring_free(&ring);
                    return jev_law_agree_fail(checked, "retained sequences are not the newest");
                }
            }
        }
        jev_jobs_ring_free(&ring);
    }
    return jev_law_agree_ok(checked);
}

/* ---- SaveCadence ------------------------------------------------------- */

enum {
    CAD_GOOD = 0,
    CAD_LATE = 1,
    CAD_IDLE = 2,
    CAD_DEAF = 3,
};

static gdp_rule_builder_t *build_save_cadence(gdp_arena_t *a, int variant) {
    static const char *const names[4] = {
        "SaveCadence", "SaveCadenceLate", "SaveCadenceIdle", "SaveCadenceDeaf"
    };
    gdp_rule_builder_t *rb = (gdp_rule_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*rb));
    gdp_rb_init(rb, a, names[variant]);
    gdp_rb_add_bool_input(rb, "changed");
    gdp_rb_add_bool_input(rb, "finished");
    gdp_rb_add_bool_input(rb, "announced");

    const gdp_c_t *changed = is_true(a, gdp_e_var(a, "changed"));
    const gdp_c_t *finished = is_true(a, gdp_e_var(a, "finished"));
    const gdp_c_t *announced = is_true(a, gdp_e_var(a, "announced"));

    const gdp_e_t *unsaved_v = gdp_e_var(a, "unsaved");
    const gdp_c_t *unsaved = is_true(a, unsaved_v);
    const gdp_e_t *age = gdp_e_var(a, "age");
    const gdp_e_t *saved_v = gdp_e_var(a, "saved");
    const gdp_e_t *quiet = gdp_e_var(a, "quiet");
    const gdp_e_t *rest = gdp_e_var(a, "rest");

    const gdp_e_t *k0 = gdp_e_const(a, 0u);
    const gdp_e_t *k1 = gdp_e_const(a, 1u);
    const gdp_e_t *k2 = gdp_e_const(a, 2u);
    const gdp_e_t *k4 = gdp_e_const(a, 4u);
    const gdp_e_t *k25 = gdp_e_const(a, 25u);
    const gdp_e_t *k50 = gdp_e_const(a, 50u);
    const gdp_e_t *k100 = gdp_e_const(a, 100u);

    const gdp_c_t *has_change = or2(a, unsaved, changed);
    const gdp_c_t *age_ready = (variant == CAD_LATE) ? gdp_c_gt(a, age, k4) : gdp_c_ge(a, age, k4);
    const gdp_c_t *due_c = and3(a, has_change, gdp_c_not(a, finished), age_ready);
    gdp_rb_add_flag(rb, "due", due_c);

    const gdp_c_t *f_due = gdp_c_flag(a, "due");
    const gdp_c_t *next_unsaved = and2(a, has_change, gdp_c_not(a, f_due));
    const gdp_e_t *next_quiet = gdp_e_if(a, changed, k0, gdp_e_min(a, gdp_e_add(a, quiet, k1), k2));

    const gdp_c_t *rung_c = (variant == CAD_DEAF)
        ? and2(a, gdp_c_not(a, next_unsaved), gdp_c_eq(a, next_quiet, k2))
        : and3(a, announced, gdp_c_not(a, next_unsaved), gdp_c_eq(a, next_quiet, k2));
    const gdp_c_t *fast_c = (variant == CAD_IDLE)
        ? gdp_c_eq(a, next_quiet, k0)
        : or2(a, next_unsaved, gdp_c_eq(a, next_quiet, k0));

    const gdp_e_t *next_rest = gdp_e_if(
        a, rung_c, k0,
        gdp_e_if(a, fast_c, k25,
                 gdp_e_if(a, gdp_c_eq(a, next_quiet, k1), k50, k100)));

    gdp_rb_add_state(rb, "unsaved", k0, bool_e(a, next_unsaved));
    gdp_rb_add_state(rb, "age", k4, gdp_e_if(a, f_due, k1, gdp_e_min(a, gdp_e_add(a, age, k1), k4)));
    gdp_rb_add_state(rb, "saved", k0, bool_e(a, f_due));
    gdp_rb_add_state(rb, "quiet", k0, next_quiet);
    gdp_rb_add_state(rb, "rest", k25, next_rest);

    const gdp_c_t *a_saved = is_true(a, gdp_e_next(a, saved_v));
    const gdp_c_t *a_unsaved = is_true(a, gdp_e_next(a, unsaved_v));
    const gdp_e_t *a_age = gdp_e_next(a, age);
    const gdp_e_t *a_rest = gdp_e_next(a, rest);

    if (variant == CAD_GOOD || variant == CAD_LATE) {
        gdp_rb_add_law(rb, "the ticks since the last save are counted up to one interval",
                       and2(a, gdp_c_ge(a, age, k1), gdp_c_le(a, age, k4)));
    }
    if (variant == CAD_GOOD) {
        gdp_rb_add_law(rb, "a timed rest is one tick (25 ms) at least and 100 ms at most",
                       or2(a, gdp_c_eq(a, rest, k0),
                           and2(a, gdp_c_ge(a, rest, k25), gdp_c_le(a, rest, k100))));
    }
    if (variant == CAD_GOOD || variant == CAD_IDLE) {
        gdp_rb_add_law(rb,
                       "a change waiting to be saved rests only one tick, so it is on disk within 75 ms",
                       gdp_c_implies(a, unsaved, gdp_c_eq(a, rest, k25)));
    }
    if (variant == CAD_GOOD) {
        gdp_rb_add_law(rb, "only a quiet job rests until rung",
                       gdp_c_implies(a, gdp_c_eq(a, rest, k0), gdp_c_eq(a, quiet, k2)));
    }
    if (variant == CAD_GOOD || variant == CAD_LATE) {
        gdp_rb_add_step_law_when(
            rb,
            "a pending change one interval old is saved on the next tick that does not finish",
            and3(a, has_change, gdp_c_not(a, finished), gdp_c_ge(a, age, k4)),
            and3(a, a_saved, gdp_c_not(a, a_unsaved), gdp_c_eq(a, a_age, k1)),
            1u);
    }
    if (variant == CAD_GOOD) {
        gdp_rb_add_step_law(rb, "saves come at most once an interval",
                            gdp_c_implies(a, a_saved, gdp_c_ge(a, age, k4)));
        gdp_rb_add_step_law(rb, "a change is never forgotten unsaved",
                            gdp_c_implies(a, changed, or2(a, a_saved, a_unsaved)));
        gdp_rb_add_step_law(
            rb,
            "a tick that saw output rests one tick: output keeps the 25 ms cadence",
            gdp_c_implies(a, changed, gdp_c_eq(a, a_rest, k25)));
    }
    if (variant == CAD_GOOD || variant == CAD_DEAF) {
        gdp_rb_add_step_law_when(
            rb,
            "a worker that polls its stop marker and owner never rests until rung: a stop is seen within 100 ms",
            gdp_c_not(a, announced),
            gdp_c_gt(a, a_rest, k0),
            1u);
    }
    return rb;
}

typedef struct cadence_st {
    uint64_t age;
    uint64_t quiet;
    uint64_t rest;
    bool unsaved;
    bool saved;
    uint8_t _pad[6];
} cadence_st_t;

static void cadence_step(cadence_st_t *st, bool changed, bool finished, bool announced) {
    bool due = (st->unsaved || changed) && !finished && st->age >= 4u;
    bool nu = (st->unsaved || changed) && !due;
    uint64_t na = due ? 1u : ((st->age + 1u < 4u) ? (st->age + 1u) : 4u);
    uint64_t nq = changed ? 0u : ((st->quiet + 1u < 2u) ? (st->quiet + 1u) : 2u);
    uint64_t nr = 100u;
    if (announced && !nu && nq == 2u) nr = 0u;
    else if (nu || nq == 0u) nr = 25u;
    else if (nq == 1u) nr = 50u;
    st->unsaved = nu;
    st->age = na;
    st->saved = due;
    st->quiet = nq;
    st->rest = nr;
}

static jev_law_agreement_t cadence_held(void) {
    jev_law_rng_t r = jev_law_rng_new(41u);
    size_t checked = 0u;
    for (size_t trial = 0u; trial < 500u; trial++) {
        cadence_st_t st = { .unsaved = false, .age = 4u, .saved = false, .quiet = 0u, .rest = 25u };
        jev_jobs_pending_t p = { .age = JEV_JOBS_SAVE_INTERVAL, .quiet = 0u, .unsaved = false };
        for (size_t step = 0u; step < 24u; step++) {
            bool changed = jev_law_rng_next(&r, 2u) == 0u;
            bool finished = jev_law_rng_next(&r, 2u) == 0u;
            bool announced = jev_law_rng_next(&r, 2u) == 0u;

            bool due = jev_jobs_save_due(p, changed, finished);
            p = jev_jobs_after_tick(p, changed, due);
            uint64_t rest = 0u;
            if (!jev_jobs_rest_for(p, announced, &rest)) rest = 0u;

            cadence_step(&st, changed, finished, announced);
            checked++;
            if (st.unsaved != p.unsaved || st.age != (uint64_t)p.age || st.saved != due ||
                st.quiet != (uint64_t)p.quiet || st.rest != rest) {
                return jev_law_agree_fail(checked, "cadence mismatch");
            }
        }
    }
    return jev_law_agree_ok(checked);
}

static jev_law_agreement_t cadence_runs(void) {
    jev_law_rng_t r = jev_law_rng_new(47u);
    size_t checked = 0u;
    for (size_t trial = 0u; trial < 300u; trial++) {
        cadence_st_t st = { .unsaved = false, .age = 4u, .saved = false, .quiet = 0u, .rest = 25u };
        jev_jobs_pending_t p = { .age = JEV_JOBS_SAVE_INTERVAL, .quiet = 0u, .unsaved = false };
        bool announced = jev_law_rng_next(&r, 2u) == 0u;
        for (size_t step = 0u; step < 40u; step++) {
            bool changed = jev_law_rng_next(&r, 3u) == 0u;
            bool finished = jev_law_rng_next(&r, 10u) == 0u;

            bool due = jev_jobs_save_due(p, changed, finished);
            p = jev_jobs_after_tick(p, changed, due);
            uint64_t rest = 0u;
            if (!jev_jobs_rest_for(p, announced, &rest)) rest = 0u;

            cadence_step(&st, changed, finished, announced);
            checked++;
            if (st.unsaved != p.unsaved || st.age != (uint64_t)p.age || st.saved != due ||
                st.quiet != (uint64_t)p.quiet || st.rest != rest) {
                return jev_law_agree_fail(checked, "cadence 40-tick run mismatch");
            }
        }
    }
    return jev_law_agree_ok(checked);
}

/* ---- FollowCursor ------------------------------------------------------ */

static gdp_rule_builder_t *build_follow_cursor(gdp_arena_t *a, bool sloppy) {
    gdp_rule_builder_t *rb = (gdp_rule_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*rb));
    gdp_rb_init(rb, a, sloppy ? "FollowCursorSloppy" : "FollowCursor");
    gdp_rb_add_param(rb, "after_seq");
    gdp_rb_add_bool_input(rb, "has");
    gdp_rb_add_input(rb, "next_seq");

    const gdp_e_t *after_seq = gdp_e_var(a, "after_seq");
    const gdp_c_t *has = is_true(a, gdp_e_var(a, "has"));
    const gdp_e_t *next_seq = gdp_e_var(a, "next_seq");
    const gdp_e_t *cursor = gdp_e_var(a, "cursor");
    const gdp_e_t *printed = gdp_e_var(a, "printed");
    const gdp_e_t *losses = gdp_e_var(a, "losses");
    const gdp_e_t *k0 = gdp_e_const(a, 0u);
    const gdp_e_t *k1 = gdp_e_const(a, 1u);

    const gdp_c_t *fresh_c = sloppy
        ? and2(a, has, gdp_c_ge(a, next_seq, cursor))
        : and2(a, has, gdp_c_gt(a, next_seq, cursor));
    gdp_rb_add_flag(rb, "fresh", fresh_c);
    const gdp_c_t *f_fresh = gdp_c_flag(a, "fresh");

    gdp_rb_add_state(rb, "cursor", after_seq, gdp_e_if(a, f_fresh, next_seq, cursor));
    gdp_rb_add_state(rb, "printed", k0, gdp_e_if(a, f_fresh, gdp_e_add(a, printed, k1), printed));
    gdp_rb_add_state(rb, "losses", k0,
                     gdp_e_if(a, and2(a, f_fresh, gdp_c_gt(a, next_seq, gdp_e_add(a, cursor, k1))),
                              gdp_e_add(a, losses, k1), losses));

    gdp_rb_add_law(rb, "the cursor never goes back past where it started",
                   gdp_c_ge(a, cursor, after_seq));
    gdp_rb_add_step_law_when(
        rb,
        "followed_event_is_never_repeated: nothing at or before the cursor prints",
        gdp_c_le(a, next_seq, cursor),
        gdp_c_eq(a, gdp_e_next(a, printed), printed),
        1u);
    if (!sloppy) {
        gdp_rb_add_step_law(rb, "the cursor never goes back",
                            gdp_c_ge(a, gdp_e_next(a, cursor), cursor));
        gdp_rb_add_step_law_when(
            rb,
            "a gap is disclosed before the event past it",
            and2(a, has, gdp_c_gt(a, next_seq, gdp_e_add(a, cursor, k1))),
            gdp_c_eq(a, gdp_e_next(a, losses), gdp_e_add(a, losses, k1)),
            1u);
    }
    return rb;
}

static jev_law_agreement_t follow_held(void) {
    jev_law_rng_t r = jev_law_rng_new(51u);
    size_t checked = 0u;
    for (size_t trial = 0u; trial < 500u; trial++) {
        uint64_t after_seq = (uint64_t)jev_law_rng_next(&r, 10u);
        uint64_t st_cursor = after_seq, st_printed = 0u, st_losses = 0u;
        uint32_t cursor = (uint32_t)after_seq;
        uint64_t printed = 0u, losses = 0u;

        for (size_t step = 0u; step < 16u; step++) {
            bool has = jev_law_rng_next(&r, 2u) == 0u;
            uint64_t next_seq = (uint64_t)jev_law_rng_next(&r, 20u);
            char line[64];
            size_t len = 0u;
            if (has) {
                int n = snprintf(line, sizeof(line), "{\"sequence\":%llu,\"type\":\"x\",\"data\":{}}",
                                 (unsigned long long)next_seq);
                len = n > 0 ? (size_t)n : 0u;
            } else {
                memcpy(line, "not an event", 13u);
                len = 12u;
            }
            jev_strvec_t outs;
            jev_strvec_init(&outs);
            cursor = jev_jobs_follow_line(line, len, cursor, &outs);
            uint64_t step_losses = 0u;
            for (size_t oi = 0u; oi < outs.len; oi++) {
                if (jev_str_starts_with(jev_str_make(outs.items[oi], outs.lens[oi]),
                                        "{\"type\":\"follow.loss\"")) {
                    step_losses++;
                }
            }
            printed += (uint64_t)outs.len - step_losses;
            losses += step_losses;
            jev_strvec_free(&outs);

            bool fresh = has && next_seq > st_cursor;
            if (fresh) {
                if (next_seq > st_cursor + 1u) st_losses++;
                st_cursor = next_seq;
                st_printed++;
            }
            checked++;
            if (st_cursor != (uint64_t)cursor || st_printed != printed || st_losses != losses) {
                return jev_law_agree_fail(checked, "follow_line mismatch");
            }
        }
    }
    return jev_law_agree_ok(checked);
}

/* ---- FollowEnd --------------------------------------------------------- */

static gdp_fun_builder_t *build_follow_end(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, sloppy ? "FollowEndSloppy" : "FollowEnd");
    gdp_fb_add_bool_input(fb, "finished");
    gdp_fb_add_bool_input(fb, "expired");

    const gdp_c_t *finished = is_true(a, gdp_e_var(a, "finished"));
    const gdp_c_t *expired = is_true(a, gdp_e_var(a, "expired"));

    if (!sloppy) {
        gdp_fb_add_return(fb, "finish", bool_e(a, finished));
        gdp_fb_add_return(fb, "timeout", bool_e(a, and2(a, gdp_c_not(a, finished), expired)));
    } else {
        gdp_fb_add_return(fb, "finish", bool_e(a, and2(a, finished, gdp_c_not(a, expired))));
        gdp_fb_add_return(fb, "timeout", bool_e(a, expired));
    }

    const gdp_c_t *o_fin = is_true(a, gdp_e_var(a, "finish"));
    const gdp_c_t *o_to = is_true(a, gdp_e_var(a, "timeout"));
    gdp_fb_add_law(fb, "receipt_finishes_follow: even at its ceiling",
                   gdp_c_implies(a, finished, and2(a, o_fin, gdp_c_not(a, o_to))));
    if (!sloppy) {
        gdp_fb_add_law(fb, "expired_follow_without_receipt_times_out",
                       gdp_c_implies(a, and2(a, gdp_c_not(a, finished), expired), o_to));
    }
    return fb;
}

static jev_law_agreement_t end_held(void) {
    size_t checked = 0u;
    for (int f = 0; f < 2; f++) {
        for (int e = 0; e < 2; e++) {
            bool finished = (f != 0);
            bool expired = (e != 0);
            bool want_fin = finished;
            bool want_to = !finished && expired;
            jev_jobs_follow_decision_t d = jev_jobs_follow_decision(finished, expired);
            bool got_fin = (d == JEV_JOBS_FOLLOW_FINISHED);
            bool got_to = (d == JEV_JOBS_FOLLOW_EXPIRED);
            if (got_fin != want_fin || got_to != want_to) {
                return jev_law_agree_failf(checked, "follow_decision(%d, %d)", f, e);
            }
            checked++;
        }
    }
    return jev_law_agree_exhaustive(checked);
}

/* ---- InputQueue -------------------------------------------------------- */

enum {
    Q_OP_WRITE = 0,
    Q_OP_CLOSE = 1,
    Q_OP_DRAIN = 2,
};

static gdp_rule_builder_t *build_input_queue(gdp_arena_t *a, bool sloppy) {
    gdp_rule_builder_t *rb = (gdp_rule_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*rb));
    gdp_rb_init(rb, a, sloppy ? "InputQueueSloppy" : "InputQueue");
    gdp_rb_add_param(rb, "max");
    gdp_rb_add_choice_input(rb, "op", 3u);
    gdp_rb_add_input(rb, "bytes");

    const gdp_e_t *max_e = gdp_e_var(a, "max");
    const gdp_e_t *bytes = gdp_e_var(a, "bytes");
    const gdp_e_t *pending = gdp_e_var(a, "pending");
    const gdp_e_t *closed_v = gdp_e_var(a, "closed");
    const gdp_c_t *closed = is_true(a, closed_v);
    const gdp_e_t *start = gdp_e_var(a, "start");
    const gdp_e_t *k0 = gdp_e_const(a, 0u);

    const gdp_c_t *is_close = gdp_c_is_choice(a, "op", Q_OP_CLOSE);
    const gdp_c_t *is_drain = gdp_c_is_choice(a, "op", Q_OP_DRAIN);
    const gdp_c_t *not_drain = gdp_c_not(a, is_drain);

    const gdp_c_t *admit_c = sloppy
        ? and2(a, not_drain, gdp_c_le(a, gdp_e_add(a, pending, bytes), max_e))
        : and3(a, not_drain, gdp_c_not(a, closed), gdp_c_le(a, gdp_e_add(a, pending, bytes), max_e));
    gdp_rb_add_flag(rb, "admitted", admit_c);
    const gdp_c_t *f_admitted = gdp_c_flag(a, "admitted");

    gdp_rb_add_state(rb, "pending", k0,
                     gdp_e_if(a, f_admitted, gdp_e_add(a, pending, bytes),
                              gdp_e_if(a, is_drain, k0, pending)));
    gdp_rb_add_state(rb, "closed", k0,
                     bool_e(a, or2(a, closed, and2(a, f_admitted, is_close))));
    gdp_rb_add_state(rb, "start", k0, gdp_e_if(a, f_admitted, pending, start));

    gdp_rb_add_law(rb, "the queue never holds more than its bound", gdp_c_le(a, pending, max_e));
    gdp_rb_add_step_law_when(
        rb,
        "closed_queue_refuses_writes",
        closed,
        and2(a, gdp_c_le(a, gdp_e_next(a, pending), pending),
             is_true(a, gdp_e_next(a, closed_v))),
        1u);
    if (!sloppy) {
        gdp_rb_add_step_law_when(
            rb,
            "queue_keeps_arrival_order: a write lands after everything before it",
            f_admitted,
            and2(a, gdp_c_eq(a, gdp_e_next(a, start), pending),
                 gdp_c_eq(a, gdp_e_next(a, pending), gdp_e_add(a, pending, bytes))),
            1u);
        gdp_rb_add_step_law_when(
            rb,
            "draining_empties_the_queue",
            is_drain,
            gdp_c_eq(a, gdp_e_next(a, pending), k0),
            1u);
    }
    return rb;
}

static bool posix_queue_closed(const char *closed_path) {
    struct stat st;
    return stat(closed_path, &st) == 0;
}

static int posix_enqueue(const char *q_path, const char *closed_path,
                         const uint8_t *data, size_t len, bool close_after,
                         size_t limit, size_t *out_total) {
    int fd = open(q_path, O_RDWR | O_CREAT, 0600);
    if (fd < 0) return errno;
    if (posix_queue_closed(closed_path)) {
        close(fd);
        return EPIPE;
    }
    struct stat st;
    if (fstat(fd, &st) < 0) {
        int e = errno;
        close(fd);
        return e;
    }
    size_t sz = st.st_size > 0 ? (size_t)st.st_size : 0u;
    if (!jev_jobs_admit(false, sz + len, limit)) {
        close(fd);
        return ENOSPC;
    }
    size_t off = 0u;
    while (off < len) {
        ssize_t w = pwrite(fd, data + off, len - off, (off_t)(sz + off));
        if (w < 0) {
            if (errno == EINTR) continue;
            int e = errno;
            close(fd);
            return e;
        }
        off += (size_t)w;
    }
    if (close_after) {
        int cfd = open(closed_path, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (cfd >= 0) close(cfd);
        else if (errno != EEXIST) {
            int e = errno;
            close(fd);
            return e;
        }
    }
    close(fd);
    *out_total = sz + len;
    return 0;
}

static int posix_dequeue(const char *q_path, const char *closed_path,
                         size_t limit, uint8_t **out_raw, size_t *out_len) {
    int fd = open(q_path, O_RDWR | O_CREAT, 0600);
    if (fd < 0) return errno;
    struct stat st;
    if (fstat(fd, &st) < 0) {
        int e = errno;
        close(fd);
        return e;
    }
    size_t sz = st.st_size > 0 ? (size_t)st.st_size : 0u;
    if (sz > limit) {
        close(fd);
        return EFBIG;
    }
    uint8_t *buf = (uint8_t *)jev_xmalloc(sz + 1u);
    buf[0] = posix_queue_closed(closed_path) ? (uint8_t)'C' : (uint8_t)'O';
    size_t used = 0u;
    while (used < sz) {
        ssize_t rd = pread(fd, buf + 1u + used, sz - used, (off_t)used);
        if (rd < 0) {
            if (errno == EINTR) continue;
            int e = errno;
            free(buf);
            close(fd);
            return e;
        }
        if (rd == 0) {
            free(buf);
            close(fd);
            return EIO;
        }
        used += (size_t)rd;
    }
    if (sz > 0u) {
        if (ftruncate(fd, 0) < 0) {
            int e = errno;
            free(buf);
            close(fd);
            return e;
        }
    }
    close(fd);
    *out_raw = buf;
    *out_len = sz + 1u;
    return 0;
}

static jev_law_agreement_t queue_host_held(void) {
    char dir_tmpl[128];
    snprintf(dir_tmpl, sizeof(dir_tmpl), "/tmp/jev-laws-queue-%ld-XXXXXX", (long)getpid());
    char *base = mkdtemp(dir_tmpl);
    if (!base) {
        return jev_law_agree_fail(0u, "mkdtemp failed");
    }

    char q_path[256], c_path[256];
    snprintf(q_path, sizeof(q_path), "%s/input", base);
    snprintf(c_path, sizeof(c_path), "%s/input.closed", base);

    static const int ops[4] = { Q_OP_WRITE, Q_OP_WRITE, Q_OP_CLOSE, Q_OP_DRAIN };
    jev_law_rng_t r = jev_law_rng_new(53u);
    size_t checked = 0u;
    uint8_t payload[16];
    memset(payload, 'x', sizeof(payload));

    for (size_t trial = 1u; trial <= 40u; trial++) {
        unlink(q_path);
        unlink(c_path);

        uint64_t max_b = 1u + (uint64_t)jev_law_rng_next(&r, 40u);
        uint64_t st_pending = 0u, st_start = 0u;
        bool st_closed = false;

        uint64_t pending = 0u, start = 0u;
        bool closed = false;

        for (size_t step = 0u; step < 24u; step++) {
            int op = ops[jev_law_rng_next(&r, 4u)];
            uint64_t bytes = (op == Q_OP_DRAIN) ? 0u : (uint64_t)jev_law_rng_next(&r, 12u);

            if (op == Q_OP_DRAIN) {
                uint8_t *raw = NULL;
                size_t raw_len = 0u;
                int rc = posix_dequeue(q_path, c_path, JEV_JOBS_QUEUE_MAX, &raw, &raw_len);
                if (rc != 0) {
                    unlink(q_path);
                    unlink(c_path);
                    rmdir(base);
                    return jev_law_agree_failf(checked, "dequeue: %d", rc);
                }
                jev_jobs_queue_t q = jev_jobs_taken_bytes(raw, raw_len);
                free(raw);
                bool ok = (q.closed == closed && (uint64_t)q.len == pending);
                size_t qlen = q.len;
                bool qclosed = q.closed;
                jev_jobs_queue_free(&q);
                if (!ok) {
                    unlink(q_path);
                    unlink(c_path);
                    rmdir(base);
                    return jev_law_agree_failf(
                        checked, "dequeue gave (closed=%d, len=%zu) with %llu pending",
                        (int)qclosed, qlen, (unsigned long long)pending);
                }
                pending = 0u;
            } else {
                bool close_after = (op == Q_OP_CLOSE);
                size_t total = 0u;
                int rc = posix_enqueue(q_path, c_path, payload, (size_t)bytes,
                                       close_after, (size_t)max_b, &total);
                if (rc == 0) {
                    start = (uint64_t)total - bytes;
                    pending = (uint64_t)total;
                    closed = closed || close_after;
                } else {
                    int expected = closed ? EPIPE : ENOSPC;
                    if (rc != expected) {
                        unlink(q_path);
                        unlink(c_path);
                        rmdir(base);
                        return jev_law_agree_failf(checked, "enqueue failed with %d", rc);
                    }
                }
            }

            bool admitted = (op != Q_OP_DRAIN) && !st_closed && (st_pending + bytes <= max_b);
            if (admitted) {
                st_start = st_pending;
                st_pending += bytes;
                if (op == Q_OP_CLOSE) st_closed = true;
            } else if (op == Q_OP_DRAIN) {
                st_pending = 0u;
            }
            checked++;
            if (st_pending != pending || st_closed != closed || st_start != start) {
                unlink(q_path);
                unlink(c_path);
                rmdir(base);
                return jev_law_agree_failf(
                    checked, "queue mismatch (trial %zu): rule=(%llu,%d,%llu) real=(%llu,%d,%llu)",
                    trial, (unsigned long long)st_pending, (int)st_closed,
                    (unsigned long long)st_start, (unsigned long long)pending,
                    (int)closed, (unsigned long long)start);
            }
        }
    }

    unlink(q_path);
    unlink(c_path);
    rmdir(base);
    return jev_law_agree_ok(checked);
}

/* ---- QueueAdmit -------------------------------------------------------- */

static gdp_fun_builder_t *build_queue_admit(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, sloppy ? "QueueAdmitSloppy" : "QueueAdmit");
    gdp_fb_add_bool_input(fb, "closed");
    gdp_fb_add_input(fb, "total");
    gdp_fb_add_input(fb, "max");

    const gdp_c_t *closed = is_true(a, gdp_e_var(a, "closed"));
    const gdp_e_t *total = gdp_e_var(a, "total");
    const gdp_e_t *max_e = gdp_e_var(a, "max");

    const gdp_c_t *ok_c = sloppy
        ? and2(a, gdp_c_not(a, closed), gdp_c_le(a, total, gdp_e_add(a, max_e, gdp_e_const(a, 1u))))
        : and2(a, gdp_c_not(a, closed), gdp_c_le(a, total, max_e));
    gdp_fb_add_return(fb, "ok", bool_e(a, ok_c));

    const gdp_c_t *o_ok = is_true(a, gdp_e_var(a, "ok"));
    if (!sloppy) {
        gdp_fb_add_law(fb, "queue_admits_up_to_its_bound: a queue filled exactly",
                       gdp_c_implies(a, and2(a, gdp_c_not(a, closed), gdp_c_eq(a, total, max_e)),
                                     o_ok));
    }
    gdp_fb_add_law(fb, "queue_refuses_past_its_bound: one byte more is refused",
                   gdp_c_implies(a, gdp_c_gt(a, total, max_e), gdp_c_not(a, o_ok)));
    if (!sloppy) {
        gdp_fb_add_law(fb, "closed_queue_refuses_writes: whatever the size",
                       gdp_c_implies(a, closed, gdp_c_not(a, o_ok)));
    }
    return fb;
}

static jev_law_agreement_t admit_held(void) {
    jev_law_rng_t r = jev_law_rng_new(55u);
    size_t checked = 0u;
    for (size_t i = 0u; i < 4000u; i++) {
        uint64_t max_b = (jev_law_rng_next(&r, 3u) == 0u)
            ? (uint64_t)JEV_JOBS_QUEUE_MAX
            : (uint64_t)jev_law_rng_next(&r, 100u);
        bool closed = jev_law_rng_next(&r, 2u) == 0u;
        int64_t delta = (int64_t)jev_law_rng_next(&r, 5u) - 2;
        int64_t raw = (int64_t)max_b + delta;
        uint64_t total = raw > 0 ? (uint64_t)raw : 0u;
        bool want = !closed && total <= max_b;
        bool got = jev_jobs_admit(closed, (size_t)total, (size_t)max_b);
        if (got != want) {
            return jev_law_agree_failf(checked, "admit(%d, %llu, %llu)",
                                       (int)closed, (unsigned long long)total,
                                       (unsigned long long)max_b);
        }
        checked++;
    }
    return jev_law_agree_ok(checked);
}

/* ---- ListClassify ------------------------------------------------------ */

enum {
    RS_UNREADABLE = 0,
    RS_EMPTY = 1,
    RS_PRESENT = 2,
};

static gdp_fun_builder_t *build_list_classify(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, sloppy ? "ListClassifySloppy" : "ListClassify");
    gdp_fb_add_choice_input(fb, "meta", 3u);
    gdp_fb_add_choice_input(fb, "receipt", 3u);
    gdp_fb_add_choice_input(fb, "ready", 3u);
    gdp_fb_add_bool_input(fb, "session");
    gdp_fb_add_bool_input(fb, "sessions");

    const gdp_c_t *m_unr = gdp_c_is_choice(a, "meta", RS_UNREADABLE);
    const gdp_c_t *m_emp = gdp_c_is_choice(a, "meta", RS_EMPTY);
    const gdp_c_t *m_pre = gdp_c_is_choice(a, "meta", RS_PRESENT);
    const gdp_c_t *r_unr = gdp_c_is_choice(a, "receipt", RS_UNREADABLE);
    const gdp_c_t *r_emp = gdp_c_is_choice(a, "receipt", RS_EMPTY);
    const gdp_c_t *r_pre = gdp_c_is_choice(a, "receipt", RS_PRESENT);
    const gdp_c_t *d_unr = gdp_c_is_choice(a, "ready", RS_UNREADABLE);
    const gdp_c_t *d_emp = gdp_c_is_choice(a, "ready", RS_EMPTY);
    const gdp_c_t *d_pre = gdp_c_is_choice(a, "ready", RS_PRESENT);
    const gdp_c_t *session = is_true(a, gdp_e_var(a, "session"));
    const gdp_c_t *sessions = is_true(a, gdp_e_var(a, "sessions"));

    const gdp_c_t *any_unr = or3(a, m_unr, r_unr, d_unr);
    const gdp_c_t *all_emp = and3(a, m_emp, r_emp, d_emp);
    const gdp_c_t *is_sess_meta = and2(a, session, m_pre);
    const gdp_c_t *skip_c = or4(a, any_unr, all_emp,
                                and2(a, is_sess_meta, gdp_c_not(a, sessions)),
                                and2(a, gdp_c_not(a, is_sess_meta), sessions));
    const gdp_c_t *not_skip = gdp_c_not(a, skip_c);
    const gdp_c_t *lease_c = sloppy
        ? and2(a, not_skip, r_emp)
        : and3(a, not_skip, r_emp, d_pre);

    gdp_fb_add_return(fb, "skip", bool_e(a, skip_c));
    gdp_fb_add_return(fb, "lease", bool_e(a, lease_c));
    if (!sloppy) {
        gdp_fb_add_return(fb, "known",
                          bool_e(a, and2(a, not_skip, gdp_c_not(a, and2(a, r_emp, d_pre)))));
    }

    const gdp_c_t *o_skip = is_true(a, gdp_e_var(a, "skip"));
    const gdp_c_t *o_lease = is_true(a, gdp_e_var(a, "lease"));

    gdp_fb_add_law(fb, "a job still starting is never lease-probed",
                   gdp_c_implies(a, d_emp, gdp_c_not(a, o_lease)));
    if (!sloppy) {
        gdp_fb_add_law(fb, "any unreadable or unsafe job file leaves the directory out",
                       gdp_c_implies(a, any_unr, o_skip));
        gdp_fb_add_law(fb, "the store's list leaves out session children",
                       gdp_c_implies(a, and2(a, is_sess_meta, gdp_c_not(a, sessions)), o_skip));
        gdp_fb_add_law(fb, "a terminal receipt is reported without a probe",
                       gdp_c_implies(a, r_pre, gdp_c_not(a, o_lease)));
    }
    return fb;
}

static jev_law_agreement_t classify_held(void) {
    static const char id[33] = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    static const char receipt_json[] = "{\"state\":\"exited\",\"exitCode\":0}";
    size_t checked = 0u;

    for (int meta = 0; meta < 3; meta++) {
        for (int receipt = 0; receipt < 3; receipt++) {
            for (int ready = 0; ready < 3; ready++) {
                for (int s = 0; s < 2; s++) {
                    for (int ss = 0; ss < 2; ss++) {
                        bool session = (s != 0);
                        bool sessions = (ss != 0);
                        const char *life = session ? "session" : "durable";
                        size_t m_len = 0u;
                        char *m = jev_jobs_meta("", 0u, "1", 1u, life, strlen(life), false, &m_len);

                        bool m_ok = (meta != RS_UNREADABLE);
                        const char *m_ptr = (meta == RS_PRESENT) ? m : "";
                        size_t m_plen = (meta == RS_PRESENT) ? m_len : 0u;

                        bool r_ok = (receipt != RS_UNREADABLE);
                        const char *r_ptr = (receipt == RS_PRESENT) ? receipt_json : "";
                        size_t r_plen = (receipt == RS_PRESENT) ? (sizeof(receipt_json) - 1u) : 0u;

                        bool d_ok = (ready != RS_UNREADABLE);
                        const char *d_ptr = (ready == RS_PRESENT) ? "ready" : "";
                        size_t d_plen = (ready == RS_PRESENT) ? 5u : 0u;

                        jev_jobs_probe_t p = jev_jobs_classify(
                            id, 32u, m_ok, m_ptr, m_plen, r_ok, r_ptr, r_plen,
                            d_ok, d_ptr, d_plen, sessions);
                        free(m);

                        bool any_unr = (meta == RS_UNREADABLE) || (receipt == RS_UNREADABLE) ||
                                       (ready == RS_UNREADABLE);
                        bool all_emp = (meta == RS_EMPTY) && (receipt == RS_EMPTY) &&
                                       (ready == RS_EMPTY);
                        bool is_sess_meta = session && (meta == RS_PRESENT);
                        bool w_skip = any_unr || all_emp || (is_sess_meta && !sessions) ||
                                      (!is_sess_meta && sessions);
                        bool w_lease = !w_skip && (receipt == RS_EMPTY) && (ready == RS_PRESENT);
                        bool w_known = !w_skip && !((receipt == RS_EMPTY) && (ready == RS_PRESENT));

                        bool g_skip = (p.kind == JEV_JOBS_PROBE_SKIP);
                        bool g_lease = (p.kind == JEV_JOBS_PROBE_LEASE);
                        bool g_known = (p.kind == JEV_JOBS_PROBE_KNOWN);
                        jev_jobs_probe_free(&p);

                        if (g_skip != w_skip || g_lease != w_lease || g_known != w_known) {
                            return jev_law_agree_fail(checked, "classify mismatch");
                        }
                        checked++;
                    }
                }
            }
        }
    }
    return jev_law_agree_exhaustive(checked);
}

/* ---- LabelRule --------------------------------------------------------- */

static gdp_fun_builder_t *build_label_rule(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, sloppy ? "LabelRuleSloppy" : "LabelRule");
    gdp_fb_add_input(fb, "length");
    gdp_fb_add_bool_input(fb, "printable");

    const gdp_e_t *length = gdp_e_var(a, "length");
    const gdp_c_t *printable = is_true(a, gdp_e_var(a, "printable"));
    const gdp_e_t *k0 = gdp_e_const(a, 0u);
    const gdp_e_t *k1 = gdp_e_const(a, 1u);
    const gdp_e_t *k120 = gdp_e_const(a, 120u);
    const gdp_e_t *lim = gdp_e_const(a, sloppy ? 121u : 120u);

    gdp_fb_add_return(fb, "ok",
                      bool_e(a, and3(a, gdp_c_ge(a, length, k1), gdp_c_le(a, length, lim), printable)));

    const gdp_c_t *o_ok = is_true(a, gdp_e_var(a, "ok"));
    if (!sloppy) {
        gdp_fb_add_law(fb, "rejected_label_is_never_stored: an unprintable one",
                       gdp_c_implies(a, gdp_c_not(a, printable), gdp_c_not(a, o_ok)));
    }
    gdp_fb_add_law(fb, "nor one past 120 characters, nor an empty one",
                   gdp_c_implies(a, or2(a, gdp_c_gt(a, length, k120), gdp_c_eq(a, length, k0)),
                                 gdp_c_not(a, o_ok)));
    return fb;
}

static bool cp_printable(uint32_t n) {
    return n >= 32u && n != 127u && !(n >= 128u && n <= 159u) && n != 8232u && n != 8233u;
}

static jev_law_agreement_t label_held(void) {
    static const uint32_t chars[12] = {
        'a', 0x00e9u, 0x1f642u, ' ', '\t', '\n', 0x007fu, 0x0085u, 0x2028u, 0x2029u, 'Z', 0x00a0u
    };
    jev_law_rng_t r = jev_law_rng_new(61u);
    size_t checked = 0u;
    jev_buf_t text;
    jev_buf_init(&text);

    for (size_t i = 0u; i < 4000u; i++) {
        size_t n_pool[6] = { 0u, 1u, 119u, 120u, 121u, jev_law_rng_next(&r, 130u) };
        size_t n = n_pool[jev_law_rng_next(&r, 6u)];
        jev_buf_clear(&text);
        bool printable = true;
        for (size_t j = 0u; j < n; j++) {
            uint32_t cp = (jev_law_rng_next(&r, 8u) == 0u)
                ? chars[jev_law_rng_next(&r, 12u)]
                : chars[jev_law_rng_next(&r, 2u)];
            if (!cp_printable(cp)) printable = false;
            uint8_t enc[4];
            size_t w = jev_text_utf8_encode(cp, enc);
            jev_buf_append(&text, enc, w);
        }
        bool want = (n >= 1u && n <= 120u && printable);
        char *out_lbl = NULL;
        size_t out_len = 0u;
        jev_err_t err;
        jev_err_init(&err);
        bool got = jev_jobs_label_checked(jev_buf_cstr(&text), text.len, &out_lbl, &out_len, &err);
        free(out_lbl);
        jev_err_free(&err);
        if (got != want) {
            jev_buf_free(&text);
            return jev_law_agree_failf(checked, "label_checked mismatch (n=%zu, printable=%d)",
                                       n, (int)printable);
        }
        checked++;
    }
    jev_buf_free(&text);
    return jev_law_agree_ok(checked);
}

/* ---- ReachWorker ------------------------------------------------------- */

static gdp_fun_builder_t *build_reach_worker(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, sloppy ? "ReachWorkerSloppy" : "ReachWorker");
    gdp_fb_add_input(fb, "longest");
    gdp_fb_add_bool_input(fb, "nul");

    const gdp_e_t *longest = gdp_e_var(a, "longest");
    const gdp_c_t *nul = is_true(a, gdp_e_var(a, "nul"));
    const gdp_e_t *k4096 = gdp_e_const(a, 4096u);
    const gdp_e_t *lim = gdp_e_const(a, sloppy ? 4097u : 4096u);

    gdp_fb_add_return(fb, "starts",
                      bool_e(a, and2(a, gdp_c_le(a, longest, lim), gdp_c_not(a, nul))));

    const gdp_c_t *o_starts = is_true(a, gdp_e_var(a, "starts"));
    gdp_fb_add_law(fb, "a command with an entry past 4096 bytes never starts",
                   gdp_c_implies(a, gdp_c_gt(a, longest, k4096), gdp_c_not(a, o_starts)));
    if (!sloppy) {
        gdp_fb_add_law(fb, "nor one with a NUL in an entry",
                       gdp_c_implies(a, nul, gdp_c_not(a, o_starts)));
        gdp_fb_add_law(fb, "every other command starts",
                       gdp_c_implies(a, and2(a, gdp_c_le(a, longest, k4096), gdp_c_not(a, nul)),
                                     o_starts));
    }
    return fb;
}

static jev_law_agreement_t reach_held(void) {
    static const char *const chars[4] = { "a", "\xc3\xa9", "\xe2\x82\xac", "\xf0\x9f\x99\x82" };
    static const size_t clens[4] = { 1u, 2u, 3u, 4u };

    jev_law_rng_t r = jev_law_rng_new(67u);
    size_t checked = 0u;
    jev_buf_t arg_bufs[4];
    for (size_t i = 0u; i < 4u; i++) jev_buf_init(&arg_bufs[i]);

    for (size_t i = 0u; i < 3000u; i++) {
        size_t count = 1u + jev_law_rng_next(&r, 4u);
        const char *argv[4];
        size_t lens[4];
        size_t longest = 0u;
        bool nul = false;

        for (size_t a_idx = 0u; a_idx < count; a_idx++) {
            jev_buf_clear(&arg_bufs[a_idx]);
            size_t ci = jev_law_rng_next(&r, 4u);
            size_t per = clens[ci];
            size_t sz_pool[6] = { 0u, 1u, 4095u, 4096u, 4097u, jev_law_rng_next(&r, 5000u) };
            size_t n = sz_pool[jev_law_rng_next(&r, 6u)] / per;
            jev_buf_reserve(&arg_bufs[a_idx], n * per + 1u);
            for (size_t k = 0u; k < n; k++) {
                jev_buf_append(&arg_bufs[a_idx], chars[ci], per);
            }
            if (jev_law_rng_next(&r, 40u) == 0u) {
                jev_buf_push(&arg_bufs[a_idx], '\0');
                nul = true;
            }
            argv[a_idx] = jev_buf_cstr(&arg_bufs[a_idx]);
            lens[a_idx] = arg_bufs[a_idx].len;
            if (lens[a_idx] > longest) longest = lens[a_idx];
        }

        bool want = (longest <= 4096u) && !nul;
        bool got = jev_jobs_reaches_worker(argv, lens, count);
        if (got != want) {
            for (size_t k = 0u; k < 4u; k++) jev_buf_free(&arg_bufs[k]);
            return jev_law_agree_fail(checked, "reaches_worker mismatch");
        }
        checked++;
    }
    for (size_t k = 0u; k < 4u; k++) jev_buf_free(&arg_bufs[k]);
    return jev_law_agree_ok(checked);
}

/* ---- Registration ------------------------------------------------------ */

void jev_laws_register_jobs(gdp_arena_t *arena, jev_law_entries_t *out) {
    /* 1. event ring */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "a ring that keeps every event";
        br[0].rule = build_event_ring(arena, true);
        br[0].is_decision = false;
        br[0].has_steps = false;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "Core.event (the real ring, 150 events a run)";
        hl[0].run = ring_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "jobs",
            .name = "event ring",
            .rule = build_event_ring(arena, false),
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

    /* 2. save cadence */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 3u, sizeof(*br));
        br[0].what = "a cadence that waits past its interval";
        br[0].rule = build_save_cadence(arena, CAD_LATE);
        br[0].is_decision = false;
        br[0].has_steps = true;

        br[1].what = "a worker that rests longer while a change waits to be saved";
        br[1].rule = build_save_cadence(arena, CAD_IDLE);
        br[1].is_decision = false;
        br[1].has_steps = false;

        br[2].what = "a worker process that rests until rung, though nothing rings it for a stop";
        br[2].rule = build_save_cadence(arena, CAD_DEAF);
        br[2].is_decision = false;
        br[2].has_steps = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 2u, sizeof(*hl));
        hl[0].against = "Core.saveDue, Core.afterTick and Core.restFor (rule.compare)";
        hl[0].run = cadence_held;
        hl[0].exhaustive = false;
        hl[1].against = "Core.saveDue, Core.afterTick and Core.restFor over 40-tick runs, polled and announced";
        hl[1].run = cadence_runs;
        hl[1].exhaustive = false;

        jev_law_entry_t e = {
            .area = "jobs",
            .name = "save cadence",
            .rule = build_save_cadence(arena, CAD_GOOD),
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

    /* 3. follow cursor */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "a follow that prints the event at its cursor again";
        br[0].rule = build_follow_cursor(arena, true);
        br[0].is_decision = false;
        br[0].has_steps = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "Core.followLine (rule.compare)";
        hl[0].run = follow_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "jobs",
            .name = "follow cursor",
            .rule = build_follow_cursor(arena, false),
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

    /* 4. follow end */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "a follow that times out with its receipt in hand";
        br[0].fun = build_follow_end(arena, true);
        br[0].is_decision = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "Core.followDecision on every combination";
        hl[0].run = end_held;
        hl[0].exhaustive = true;

        jev_law_entry_t e = {
            .area = "jobs",
            .name = "follow end",
            .rule = NULL,
            .fun = build_follow_end(arena, false),
            .broken = br,
            .n_broken = 1u,
            .held = hl,
            .n_held = 1u,
            .is_decision = true,
            .has_steps = false,
        };
        jev_law_entries_push(out, e);
    }

    /* 5. input queue */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "a queue that takes writes after input ended";
        br[0].rule = build_input_queue(arena, true);
        br[0].is_decision = false;
        br[0].has_steps = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "Host.enqueue and Host.dequeue on real queue files";
        hl[0].run = queue_host_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "jobs",
            .name = "input queue",
            .rule = build_input_queue(arena, false),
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

    /* 6. queue admit */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "an admit one byte past its bound";
        br[0].fun = build_queue_admit(arena, true);
        br[0].is_decision = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "Core.admit at its bound (fun.compare)";
        hl[0].run = admit_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "jobs",
            .name = "queue admit",
            .rule = NULL,
            .fun = build_queue_admit(arena, false),
            .broken = br,
            .n_broken = 1u,
            .held = hl,
            .n_held = 1u,
            .is_decision = true,
            .has_steps = false,
        };
        jev_law_entries_push(out, e);
    }

    /* 7. list classify */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "list probing the lease of a job still starting";
        br[0].fun = build_list_classify(arena, true);
        br[0].is_decision = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "Core.classify on every combination";
        hl[0].run = classify_held;
        hl[0].exhaustive = true;

        jev_law_entry_t e = {
            .area = "jobs",
            .name = "list classify",
            .rule = NULL,
            .fun = build_list_classify(arena, false),
            .broken = br,
            .n_broken = 1u,
            .held = hl,
            .n_held = 1u,
            .is_decision = true,
            .has_steps = false,
        };
        jev_law_entries_push(out, e);
    }

    /* 8. label */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "a 121-character label accepted";
        br[0].fun = build_label_rule(arena, true);
        br[0].is_decision = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "Core.labelChecked on random text";
        hl[0].run = label_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "jobs",
            .name = "label",
            .rule = NULL,
            .fun = build_label_rule(arena, false),
            .broken = br,
            .n_broken = 1u,
            .held = hl,
            .n_held = 1u,
            .is_decision = true,
            .has_steps = false,
        };
        jev_law_entries_push(out, e);
    }

    /* 9. session child reaches its worker */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "a 4097-byte entry let through";
        br[0].fun = build_reach_worker(arena, true);
        br[0].is_decision = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "Core.reachesWorker on random argv around the bound";
        hl[0].run = reach_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "jobs",
            .name = "session child reaches its worker",
            .rule = NULL,
            .fun = build_reach_worker(arena, false),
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
