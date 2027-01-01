#include "kit.h"
#include "jev_spool_core.h"

#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Spool laws (1:1 port of crates/jev-laws/src/spool.rs)
 * ========================================================================= */

#define SPOOL_RING UINT64_C(1048576)

static const gdp_c_t *and2(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y) {
    const gdp_c_t *xs[2] = { x, y };
    return gdp_c_and(a, xs, 2u);
}

static const gdp_c_t *or3(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y, const gdp_c_t *z) {
    const gdp_c_t *xs[3] = { x, y, z };
    return gdp_c_or(a, xs, 3u);
}

static const gdp_c_t *or2(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y) {
    const gdp_c_t *xs[2] = { x, y };
    return gdp_c_or(a, xs, 2u);
}

static const gdp_c_t *is_true(gdp_arena_t *a, const gdp_e_t *e) {
    return gdp_c_ne(a, e, gdp_e_const(a, 0u));
}

static const gdp_e_t *bool_e(gdp_arena_t *a, const gdp_c_t *c) {
    return gdp_e_if(a, c, gdp_e_const(a, 1u), gdp_e_const(a, 0u));
}

static uint64_t sat_sub(uint64_t a, uint64_t b) {
    return a > b ? (a - b) : 0u;
}

static uint64_t u64_min(uint64_t a, uint64_t b) {
    return a < b ? a : b;
}

static uint64_t big(jev_law_rng_t *r) {
    uint64_t pool[14] = {
        0u,
        1u,
        2u,
        3u,
        15u,
        16u,
        2048u,
        65535u,
        65536u,
        1048575u,
        1048576u,
        1048577u,
        2097152u,
        (uint64_t)jev_law_rng_next(r, 5000000u),
    };
    return pool[jev_law_rng_next(r, 14u)];
}

/* ---- ReadSpan ---------------------------------------------------------- */

static gdp_fun_builder_t *build_read_span(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, sloppy ? "ReadSpanSloppy" : "ReadSpan");
    gdp_fb_add_input(fb, "retained");
    gdp_fb_add_input(fb, "count");
    gdp_fb_add_input(fb, "offset");
    gdp_fb_add_input(fb, "max");

    const gdp_e_t *retained = gdp_e_var(a, "retained");
    const gdp_e_t *count = gdp_e_var(a, "count");
    const gdp_e_t *offset = gdp_e_var(a, "offset");
    const gdp_e_t *max_e = gdp_e_var(a, "max");
    const gdp_e_t *k0 = gdp_e_const(a, 0u);

    if (!sloppy) {
        const gdp_e_t *start_e = gdp_e_if(a, gdp_c_lt(a, offset, retained), retained, offset);
        const gdp_e_t *len_e = gdp_e_min(a, max_e, gdp_e_sub(a, count, start_e));
        const gdp_e_t *omit_e = gdp_e_sub(a, start_e, offset);
        gdp_fb_add_return(fb, "start", start_e);
        gdp_fb_add_return(fb, "length", len_e);
        gdp_fb_add_return(fb, "omitted", omit_e);
    } else {
        gdp_fb_add_return(fb, "start", offset);
        gdp_fb_add_return(fb, "length", gdp_e_min(a, max_e, gdp_e_sub(a, count, offset)));
        gdp_fb_add_return(fb, "omitted", k0);
    }

    const gdp_e_t *out_start = gdp_e_var(a, "start");
    const gdp_e_t *out_len = gdp_e_var(a, "length");
    const gdp_e_t *out_omit = gdp_e_var(a, "omitted");

    gdp_fb_add_law(fb, "a read never starts below the oldest retained byte",
                   gdp_c_ge(a, out_start, retained));
    if (!sloppy) {
        gdp_fb_add_law(fb, "read_from_start_discloses_loss",
                       gdp_c_implies(a, gdp_c_eq(a, offset, k0), gdp_c_eq(a, out_omit, retained)));
        gdp_fb_add_law(fb, "nothing_lost_nothing_omitted",
                       gdp_c_implies(a, gdp_c_eq(a, retained, k0), gdp_c_eq(a, out_omit, k0)));
        gdp_fb_add_law(fb,
                       "loss is disclosed exactly: the read starts at the offset plus what it omits",
                       gdp_c_eq(a, out_start, gdp_e_add(a, offset, out_omit)));
        gdp_fb_add_law(fb, "a read returns at most max bytes",
                       gdp_c_le(a, out_len, max_e));
        gdp_fb_add_law(fb, "a read never passes the bytes written",
                       gdp_c_implies(a, gdp_c_gt(a, out_len, k0),
                                     gdp_c_le(a, gdp_e_add(a, out_start, out_len), count)));
    }
    return fb;
}

static jev_law_agreement_t span_held(void) {
    jev_law_rng_t r = jev_law_rng_new(37u);
    size_t checked = 0u;
    for (size_t i = 0u; i < 6000u; i++) {
        uint64_t retained = big(&r);
        uint64_t count = big(&r);
        uint64_t offset = big(&r);
        uint64_t max_pool[5] = { 0u, 1u, 2048u, 65536u, (uint64_t)jev_law_rng_next(&r, 70000u) };
        uint64_t max_b = max_pool[jev_law_rng_next(&r, 5u)];

        uint64_t want_start = offset < retained ? retained : offset;
        uint64_t want_len = u64_min(max_b, sat_sub(count, want_start));
        uint64_t want_omit = sat_sub(want_start, offset);

        jev_spool_span_t got = jev_spool_span(retained, count, offset, max_b);
        if (got.start != want_start || got.length != want_len || got.omitted != want_omit) {
            return jev_law_agree_failf(checked, "span(%llu, %llu, %llu, %llu) mismatch",
                                       (unsigned long long)retained, (unsigned long long)count,
                                       (unsigned long long)offset, (unsigned long long)max_b);
        }
        checked++;
    }
    return jev_law_agree_ok(checked);
}

/* ---- RingSlices -------------------------------------------------------- */

static gdp_fun_builder_t *build_ring_slices(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, sloppy ? "RingSlicesSloppy" : "RingSlices");
    gdp_fb_add_param(fb, "ring");
    gdp_fb_add_input(fb, "start");
    gdp_fb_add_input(fb, "length");

    const gdp_e_t *ring = gdp_e_var(a, "ring");
    const gdp_e_t *start = gdp_e_var(a, "start");
    const gdp_e_t *length = gdp_e_var(a, "length");

    gdp_fb_conjoin_pre(fb, gdp_c_eq(a, ring, gdp_e_const(a, SPOOL_RING)));
    gdp_fb_conjoin_assume(fb, gdp_c_le(a, length, ring));

    const gdp_e_t *mod_start = gdp_fb_mod(fb, start, SPOOL_RING);
    const gdp_e_t *first_e = gdp_e_min(a, length, gdp_e_sub(a, ring, mod_start));

    gdp_fb_add_return(fb, "at", gdp_e_add(a, mod_start, gdp_e_const(a, 16u)));
    gdp_fb_add_return(fb, "first", first_e);
    gdp_fb_add_return(fb, "second", sloppy ? length : gdp_e_sub(a, length, first_e));

    const gdp_e_t *out_at = gdp_e_var(a, "at");
    const gdp_e_t *out_first = gdp_e_var(a, "first");
    const gdp_e_t *out_second = gdp_e_var(a, "second");

    gdp_fb_add_law(fb, "the slices cover the span exactly once",
                   gdp_c_eq(a, gdp_e_add(a, out_first, out_second), length));
    if (!sloppy) {
        gdp_fb_add_law(fb, "the first slice stays inside the ring",
                       gdp_c_le(a, gdp_e_add(a, out_at, out_first), gdp_e_const(a, 1048592u)));
        gdp_fb_add_law(fb, "the wrapped slice never reaches back to where the first began",
                       gdp_c_le(a, out_second, gdp_e_sub(a, out_at, gdp_e_const(a, 16u))));
    }
    return fb;
}

static jev_law_agreement_t slices_held(void) {
    jev_law_rng_t r = jev_law_rng_new(41u);
    size_t checked = 0u;
    for (size_t i = 0u; i < 5000u; i++) {
        uint64_t start = big(&r) + (uint64_t)jev_law_rng_next(&r, 3u) * SPOOL_RING;
        uint64_t len_pool[7] = { 0u, 1u, 6u, 16u, 65536u, SPOOL_RING - 1u, SPOOL_RING };
        uint64_t length = len_pool[jev_law_rng_next(&r, 7u)];

        uint64_t mod_s = start % SPOOL_RING;
        uint64_t want_at = mod_s + 16u;
        uint64_t want_first = u64_min(length, SPOOL_RING - mod_s);
        uint64_t want_second = sat_sub(length, want_first);

        jev_spool_slices_t got = jev_spool_slices(start, length);
        uint64_t second = (got.count >= 2u) ? got.items[1].length : 0u;
        bool second_at_ok = (got.count < 2u) || (got.items[1].at == 16u);
        if (got.count < 1u || got.items[0].at != want_at || got.items[0].length != want_first ||
            second != want_second || !second_at_ok) {
            return jev_law_agree_failf(checked, "slices(%llu, %llu) mismatch",
                                       (unsigned long long)start, (unsigned long long)length);
        }
        checked++;
    }
    return jev_law_agree_ok(checked);
}

/* ---- OverwrittenRead --------------------------------------------------- */

static gdp_fun_builder_t *build_overwritten_read(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, sloppy ? "OverwrittenReadSloppy" : "OverwrittenRead");
    gdp_fb_add_input(fb, "start");
    gdp_fb_add_input(fb, "length");
    gdp_fb_add_input(fb, "after");

    const gdp_e_t *start = gdp_e_var(a, "start");
    const gdp_e_t *length = gdp_e_var(a, "length");
    const gdp_e_t *after = gdp_e_var(a, "after");
    const gdp_e_t *oldest = gdp_e_sub(a, after, gdp_e_const(a, SPOOL_RING));
    const gdp_e_t *lost_base = gdp_e_min(a, length, gdp_e_sub(a, oldest, start));

    gdp_fb_add_return(fb, "lost", sloppy ? gdp_e_sub(a, lost_base, gdp_e_const(a, 1u)) : lost_base);

    const gdp_e_t *out_lost = gdp_e_var(a, "lost");
    if (!sloppy) {
        gdp_fb_add_law(fb, "no more is lost than was read", gdp_c_le(a, out_lost, length));
    }
    gdp_fb_add_law(fb, "what is kept is still in the ring",
                   gdp_c_implies(a, gdp_c_lt(a, out_lost, length),
                                 gdp_c_ge(a, gdp_e_add(a, start, out_lost), oldest)));
    return fb;
}

static jev_law_agreement_t lost_held(void) {
    jev_law_rng_t r = jev_law_rng_new(43u);
    size_t checked = 0u;
    for (size_t i = 0u; i < 5000u; i++) {
        uint64_t start = big(&r);
        uint64_t len_pool[4] = { 0u, 1u, 2048u, 65536u };
        uint64_t length = len_pool[jev_law_rng_next(&r, 4u)];
        uint64_t after = big(&r) + (uint64_t)jev_law_rng_next(&r, 2u) * SPOOL_RING;

        uint64_t want = u64_min(length, sat_sub(sat_sub(after, SPOOL_RING), start));
        uint64_t got = jev_spool_overwritten(start, length, after);
        if (got != want) {
            return jev_law_agree_failf(checked, "overwritten(%llu, %llu, %llu) = %llu vs %llu",
                                       (unsigned long long)start, (unsigned long long)length,
                                       (unsigned long long)after, (unsigned long long)got,
                                       (unsigned long long)want);
        }
        checked++;
    }
    return jev_law_agree_ok(checked);
}

/* ---- KeptBytes --------------------------------------------------------- */

static gdp_fun_builder_t *build_kept_bytes(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, sloppy ? "KeptBytesSloppy" : "KeptBytes");
    gdp_fb_add_input(fb, "length");
    gdp_fb_add_input(fb, "held");
    gdp_fb_add_bool_input(fb, "ended");

    const gdp_e_t *length = gdp_e_var(a, "length");
    const gdp_e_t *held = gdp_e_var(a, "held");
    const gdp_c_t *ended = is_true(a, gdp_e_var(a, "ended"));

    gdp_fb_conjoin_assume(fb, gdp_c_le(a, held, gdp_e_const(a, 3u)));
    gdp_fb_conjoin_assume(fb, gdp_c_le(a, held, length));

    const gdp_e_t *diff = gdp_e_sub(a, length, held);
    gdp_fb_add_return(fb, "kept", sloppy ? diff : gdp_e_if(a, ended, length, diff));

    const gdp_e_t *out_kept = gdp_e_var(a, "kept");
    gdp_fb_add_law(fb, "ended_stream_holds_nothing_back",
                   gdp_c_implies(a, ended, gdp_c_eq(a, out_kept, length)));
    if (!sloppy) {
        gdp_fb_add_law(fb, "a live read holds back at most three bytes",
                       and2(a, gdp_c_ge(a, gdp_e_add(a, out_kept, gdp_e_const(a, 3u)), length),
                            gdp_c_le(a, out_kept, length)));
    }
    return fb;
}

static jev_law_agreement_t kept_held(void) {
    static const uint8_t p0[] = { 0x41 };
    static const uint8_t p1[] = { 0xc3, 0xa9 };
    static const uint8_t p2[] = { 0xe2, 0x82, 0xac };
    static const uint8_t p3[] = { 0xf0, 0x9f, 0x99, 0x82 };
    static const uint8_t p4[] = { 0xff };
    static const uint8_t p5[] = { 0x80 };
    static const uint8_t p6[] = { 0xc3 };
    static const uint8_t p7[] = { 0xf0, 0x9f };
    static const uint8_t p8[] = { 0xe2 };
    static const uint8_t *const pieces[9] = { p0, p1, p2, p3, p4, p5, p6, p7, p8 };
    static const size_t plens[9] = { 1u, 2u, 3u, 4u, 1u, 1u, 1u, 2u, 1u };

    jev_law_rng_t r = jev_law_rng_new(43u);
    size_t checked = 0u;
    uint8_t bytes[32];
    for (size_t i = 0u; i < 5000u; i++) {
        size_t n = jev_law_rng_next(&r, 6u);
        size_t blen = 0u;
        for (size_t j = 0u; j < n; j++) {
            size_t idx = jev_law_rng_next(&r, 9u);
            memcpy(bytes + blen, pieces[idx], plens[idx]);
            blen += plens[idx];
        }
        size_t h = jev_spool_held(bytes, blen);
        if (h > 3u || h > blen) {
            return jev_law_agree_failf(checked, "held(len=%zu) = %zu", blen, h);
        }
        for (int e = 0; e < 2; e++) {
            bool ended = (e != 0);
            uint64_t want = ended ? (uint64_t)blen : (uint64_t)(blen - h);
            uint64_t got_len = (uint64_t)jev_spool_kept_len(bytes, blen, ended);
            if (got_len != want) {
                return jev_law_agree_failf(checked, "kept(len=%zu, ended=%d) = %llu vs %llu",
                                           blen, e, (unsigned long long)got_len,
                                           (unsigned long long)want);
            }
            if (!ended && got_len < (uint64_t)blen && h == 0u) {
                return jev_law_agree_fail(checked, "kept held back bytes unexpectedly");
            }
            checked++;
        }
    }
    return jev_law_agree_ok(checked);
}

/* ---- LongPollAnswer ---------------------------------------------------- */

static gdp_fun_builder_t *build_long_poll_answer(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, sloppy ? "LongPollAnswerSloppy" : "LongPollAnswer");
    gdp_fb_add_bool_input(fb, "expired");
    gdp_fb_add_bool_input(fb, "returned");
    gdp_fb_add_bool_input(fb, "eof");

    const gdp_c_t *expired = is_true(a, gdp_e_var(a, "expired"));
    const gdp_c_t *returned = is_true(a, gdp_e_var(a, "returned"));
    const gdp_c_t *eof = is_true(a, gdp_e_var(a, "eof"));

    const gdp_c_t *ans = sloppy ? or2(a, returned, eof) : or3(a, expired, returned, eof);
    gdp_fb_add_return(fb, "answer", bool_e(a, ans));

    gdp_fb_add_law(fb, "long_poll_answers_at_its_ceiling",
                   gdp_c_implies(a, expired, is_true(a, gdp_e_var(a, "answer"))));
    return fb;
}

static jev_law_agreement_t answer_held(void) {
    size_t checked = 0u;
    for (int ex = 0; ex < 2; ex++) {
        for (int ret = 0; ret < 2; ret++) {
            for (int eof = 0; eof < 2; eof++) {
                bool want = (ex != 0) || (ret != 0) || (eof != 0);
                bool got = jev_spool_answer_now(ex != 0, ret != 0, eof != 0);
                if (got != want) {
                    return jev_law_agree_failf(checked, "answer_now(%d, %d, %d) = %d vs %d",
                                               ex, ret, eof, (int)got, (int)want);
                }
                checked++;
            }
        }
    }
    return jev_law_agree_exhaustive(checked);
}

/* ---- Registration ------------------------------------------------------ */

void jev_laws_register_spool(gdp_arena_t *arena, jev_law_entries_t *out) {
    /* 1. read span */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "a read from below the oldest retained byte";
        br[0].fun = build_read_span(arena, true);
        br[0].is_decision = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "SpoolCore.span";
        hl[0].run = span_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "spool",
            .name = "read span",
            .rule = NULL,
            .fun = build_read_span(arena, false),
            .broken = br,
            .n_broken = 1u,
            .held = hl,
            .n_held = 1u,
            .is_decision = true,
            .has_steps = false,
        };
        jev_law_entries_push(out, e);
    }

    /* 2. ring slices */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "a wrapped read that does not split at the ring end";
        br[0].fun = build_ring_slices(arena, true);
        br[0].is_decision = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "SpoolCore.slices, every lap of the ring";
        hl[0].run = slices_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "spool",
            .name = "ring slices",
            .rule = NULL,
            .fun = build_ring_slices(arena, false),
            .broken = br,
            .n_broken = 1u,
            .held = hl,
            .n_held = 1u,
            .is_decision = true,
            .has_steps = false,
        };
        jev_law_entries_push(out, e);
    }

    /* 3. overwritten while read */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "one overwritten byte passed off as read";
        br[0].fun = build_overwritten_read(arena, true);
        br[0].is_decision = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "SpoolCore.overwritten";
        hl[0].run = lost_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "spool",
            .name = "overwritten while read",
            .rule = NULL,
            .fun = build_overwritten_read(arena, false),
            .broken = br,
            .n_broken = 1u,
            .held = hl,
            .n_held = 1u,
            .is_decision = true,
            .has_steps = false,
        };
        jev_law_entries_push(out, e);
    }

    /* 4. kept bytes */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "an ended stream that still holds back a partial character";
        br[0].fun = build_kept_bytes(arena, true);
        br[0].is_decision = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "SpoolCore.kept and held on UTF-8 and malformed bytes";
        hl[0].run = kept_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "spool",
            .name = "kept bytes",
            .rule = NULL,
            .fun = build_kept_bytes(arena, false),
            .broken = br,
            .n_broken = 1u,
            .held = hl,
            .n_held = 1u,
            .is_decision = true,
            .has_steps = false,
        };
        jev_law_entries_push(out, e);
    }

    /* 5. long poll answer */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "a long poll that outlives its ceiling";
        br[0].fun = build_long_poll_answer(arena, true);
        br[0].is_decision = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "SpoolCore.answerNow on every combination";
        hl[0].run = answer_held;
        hl[0].exhaustive = true;

        jev_law_entry_t e = {
            .area = "spool",
            .name = "long poll answer",
            .rule = NULL,
            .fun = build_long_poll_answer(arena, false),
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
