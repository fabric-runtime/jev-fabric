/*
 * `serve` (`c/core/serve.c`, `c/core/jev_core.c`, `c/core/cli.c`):
 * every accepted request is answered exactly once, and before the session
 * exits; no request is answered twice; nothing is accepted once the session
 * is ending; a connection runs at most 16 session children and queues at most
 * 64 requests per child; the one Jev client is held by one evaluation at a
 * time, in arrival order, so a session has one budget; ids are echoed
 * verbatim; argv is bounded; and no CLI child or session child is given more
 * time than the session has left less the receipt grace; and every child's
 * process group is reaped at most once, a child leaves supervision only once
 * its group is reaped, and no child survives the session's conclusion.
 *
 * 1:1 C23 port of `crates/jev-laws/src/serve.rs`.
 */

#include "kit.h"
#include "jev_cli_core.h"
#include "jev_codec.h"
#include "jev_jev_core.h"
#include "jev_serve_core.h"
#include "jev_sys.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const uint64_t K_GRACE        = 2000u;
static const uint64_t K_CHILDREN_MAX = 16u;
static const uint64_t K_PENDING_MAX  = 64u;

static inline const gdp_c_t *c_and2(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y) {
    const gdp_c_t *xs[2] = { x, y };
    return gdp_c_and(a, xs, 2u);
}

static inline const gdp_c_t *c_and3(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y,
                                    const gdp_c_t *z) {
    const gdp_c_t *xs[3] = { x, y, z };
    return gdp_c_and(a, xs, 3u);
}

static inline const gdp_c_t *c_and4(gdp_arena_t *a, const gdp_c_t *w, const gdp_c_t *x,
                                    const gdp_c_t *y, const gdp_c_t *z) {
    const gdp_c_t *xs[4] = { w, x, y, z };
    return gdp_c_and(a, xs, 4u);
}

static inline const gdp_c_t *c_and5(gdp_arena_t *a, const gdp_c_t *v, const gdp_c_t *w,
                                    const gdp_c_t *x, const gdp_c_t *y, const gdp_c_t *z) {
    const gdp_c_t *xs[5] = { v, w, x, y, z };
    return gdp_c_and(a, xs, 5u);
}

static inline const gdp_c_t *c_or2(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y) {
    const gdp_c_t *xs[2] = { x, y };
    return gdp_c_or(a, xs, 2u);
}

static inline const gdp_c_t *c_or3(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y,
                                   const gdp_c_t *z) {
    const gdp_c_t *xs[3] = { x, y, z };
    return gdp_c_or(a, xs, 3u);
}

static inline const gdp_c_t *c_or4(gdp_arena_t *a, const gdp_c_t *w, const gdp_c_t *x,
                                   const gdp_c_t *y, const gdp_c_t *z) {
    const gdp_c_t *xs[4] = { w, x, y, z };
    return gdp_c_or(a, xs, 4u);
}

static inline const gdp_e_t *e_bool(gdp_arena_t *a, const gdp_c_t *c) {
    return gdp_e_if(a, c, gdp_e_const(a, 1u), gdp_e_const(a, 0u));
}

static inline const gdp_c_t *c_is_true(gdp_arena_t *a, const gdp_e_t *e) {
    return gdp_c_eq(a, e, gdp_e_const(a, 1u));
}

static inline const gdp_c_t *c_is_false(gdp_arena_t *a, const gdp_e_t *e) {
    return gdp_c_eq(a, e, gdp_e_const(a, 0u));
}

/* =========================================================================
 * 1. Serve Hub (with keyed maps & automatic ghost map sums Live/Pending)
 * ========================================================================= */

typedef enum hub_kind {
    HUB_LINE   = 0,
    HUB_ANSWER = 1,
    HUB_SPAWN  = 2,
    HUB_LAUNCH = 3,
    HUB_REAP   = 4,
    HUB_FINISH = 5,
    HUB_EXIT   = 6,
    HUB_QUEUE  = 7,
    HUB_FED    = 8,
    HUB_END    = 9,
    HUB_SETTLE = 10,
} hub_kind_t;

typedef struct hub_bugs {
    bool twice;
    bool over_children;
    bool over_pending;
    bool early;
    bool late;
    bool reap_twice;
    bool orphan;
} hub_bugs_t;

static inline const gdp_c_t *c_all1(gdp_arena_t *a, const char *key, const gdp_c_t *body) {
    gdp_c_t *c = (gdp_c_t *)gdp_arena_calloc(a, 1u, sizeof(*c));
    c->op = GDP_C_ALL;
    c->name = gdp_arena_strdup(a, key);
    c->x = body;
    return c;
}

static gdp_rule_builder_t *build_hub_rule(gdp_arena_t *a, hub_bugs_t bug) {
    gdp_rule_builder_t *rb = (gdp_rule_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*rb));
    gdp_rb_init(rb, a, "serve hub");

    /* Universal child key `j` (distinct from quantified flag variable `k`) */
    gdp_rb_add_param(rb, "j");
    gdp_rb_add_upto_input(rb, "kind", 10u);
    gdp_rb_add_input(rb, "c");

    const gdp_e_t *j         = gdp_e_var(a, "j");
    const gdp_e_t *k         = gdp_e_var(a, "k");
    const gdp_e_t *kind      = gdp_e_var(a, "kind");
    const gdp_e_t *c         = gdp_e_var(a, "c");
    const gdp_e_t *zero      = gdp_e_const(a, 0u);
    const gdp_e_t *one       = gdp_e_const(a, 1u);

    const gdp_e_t *open      = gdp_e_var(a, "open");
    const gdp_e_t *accepted  = gdp_e_var(a, "accepted");
    const gdp_e_t *answered  = gdp_e_var(a, "answered");
    const gdp_e_t *running   = gdp_e_var(a, "running");
    const gdp_e_t *ending    = gdp_e_var(a, "ending");
    const gdp_e_t *concluded = gdp_e_var(a, "concluded");

    gdp_rb_add_map(rb, "Live", 0u);
    gdp_rb_add_map(rb, "Run", 0u);
    gdp_rb_add_map(rb, "Pending", 0u);
    gdp_rb_add_map(rb, "Listed", 0u);
    gdp_rb_add_map(rb, "Reaps", 0u);

    const gdp_e_t *live_c    = gdp_e_get(a, "Live", c);
    const gdp_e_t *run_c     = gdp_e_get(a, "Run", c);
    const gdp_e_t *pend_c    = gdp_e_get(a, "Pending", c);
    const gdp_e_t *list_c    = gdp_e_get(a, "Listed", c);
    const gdp_e_t *reap_c    = gdp_e_get(a, "Reaps", c);

    const gdp_e_t *live_j    = gdp_e_get(a, "Live", j);
    const gdp_e_t *pend_j    = gdp_e_get(a, "Pending", j);
    const gdp_e_t *list_j    = gdp_e_get(a, "Listed", j);
    const gdp_e_t *reap_j    = gdp_e_get(a, "Reaps", j);

    const gdp_c_t *is_ending    = gdp_c_eq(a, ending, one);
    const gdp_c_t *is_concluded = gdp_c_eq(a, concluded, one);

    /* Universal zero-sum predicates: sum(Live) == 0 <=> forall k, Live[k] == 0 */
    gdp_rb_add_flag(rb, "all_dead", c_all1(a, "k", gdp_c_eq(a, gdp_e_get(a, "Live", k), zero)));
    gdp_rb_add_flag(rb, "all_idle", c_all1(a, "k", gdp_c_eq(a, gdp_e_get(a, "Pending", k), zero)));

    gdp_rb_add_flag(rb, "accepting",
        c_and2(a, gdp_c_eq(a, kind, gdp_e_const(a, HUB_LINE)),
               bug.late ? gdp_c_true(a) : gdp_c_eq(a, ending, zero)));
    gdp_rb_add_flag(rb, "answering",
        c_and2(a, gdp_c_eq(a, kind, gdp_e_const(a, HUB_ANSWER)),
               bug.twice ? gdp_c_true(a) : gdp_c_gt(a, open, zero)));
    gdp_rb_add_flag(rb, "spawning",
        c_and5(a, gdp_c_eq(a, kind, gdp_e_const(a, HUB_SPAWN)),
               gdp_c_eq(a, ending, zero),
               gdp_c_eq(a, live_c, zero),
               gdp_c_eq(a, run_c, zero),
               bug.over_children ? gdp_c_true(a)
                                 : gdp_c_lt(a, running, gdp_e_const(a, K_CHILDREN_MAX))));
    gdp_rb_add_flag(rb, "launching",
        c_and4(a, gdp_c_eq(a, kind, gdp_e_const(a, HUB_LAUNCH)),
               gdp_c_eq(a, live_c, one),
               gdp_c_eq(a, list_c, zero),
               gdp_c_eq(a, reap_c, zero)));
    gdp_rb_add_flag(rb, "reaping",
        c_and2(a, gdp_c_eq(a, kind, gdp_e_const(a, HUB_REAP)),
               bug.reap_twice ? c_or2(a, gdp_c_eq(a, list_c, one), gdp_c_eq(a, reap_c, one))
                              : gdp_c_eq(a, list_c, one)));
    gdp_rb_add_flag(rb, "finishing",
        c_and2(a,
               c_or2(a, gdp_c_eq(a, kind, gdp_e_const(a, HUB_FINISH)),
                     c_and2(a, gdp_c_eq(a, kind, gdp_e_const(a, HUB_EXIT)),
                            bug.orphan ? gdp_c_true(a) : gdp_c_eq(a, list_c, zero))),
               gdp_c_gt(a, run_c, zero)));
    gdp_rb_add_flag(rb, "exiting",
        c_and2(a, gdp_c_eq(a, kind, gdp_e_const(a, HUB_EXIT)),
               bug.orphan ? gdp_c_true(a) : gdp_c_eq(a, list_c, zero)));
    gdp_rb_add_flag(rb, "queueing",
        c_and2(a, gdp_c_eq(a, kind, gdp_e_const(a, HUB_QUEUE)),
               bug.over_pending ? gdp_c_le(a, pend_c, gdp_e_const(a, K_PENDING_MAX))
                                : gdp_c_lt(a, pend_c, gdp_e_const(a, K_PENDING_MAX))));
    gdp_rb_add_flag(rb, "feeding",
        c_and2(a, gdp_c_eq(a, kind, gdp_e_const(a, HUB_FED)),
               gdp_c_gt(a, pend_c, zero)));
    gdp_rb_add_flag(rb, "settling",
        c_and5(a, gdp_c_eq(a, kind, gdp_e_const(a, HUB_SETTLE)),
               is_ending,
               bug.early ? gdp_c_true(a) : gdp_c_eq(a, open, zero),
               gdp_c_flag(a, "all_dead"),
               gdp_c_flag(a, "all_idle")));

    const gdp_c_t *f_acc = gdp_c_flag(a, "accepting");
    const gdp_c_t *f_ans = gdp_c_flag(a, "answering");
    const gdp_c_t *f_spw = gdp_c_flag(a, "spawning");
    const gdp_c_t *f_lch = gdp_c_flag(a, "launching");
    const gdp_c_t *f_rep = gdp_c_flag(a, "reaping");
    const gdp_c_t *f_fin = gdp_c_flag(a, "finishing");
    const gdp_c_t *f_ext = gdp_c_flag(a, "exiting");
    const gdp_c_t *f_que = gdp_c_flag(a, "queueing");
    const gdp_c_t *f_fed = gdp_c_flag(a, "feeding");
    const gdp_c_t *f_set = gdp_c_flag(a, "settling");

    gdp_rb_add_state(rb, "open", zero,
        gdp_e_if(a, f_acc, gdp_e_add(a, open, one),
        gdp_e_if(a, f_ans, gdp_e_sub(a, open, one), open)));
    gdp_rb_add_state(rb, "accepted", zero,
        gdp_e_if(a, f_acc, gdp_e_add(a, accepted, one), accepted));
    gdp_rb_add_state(rb, "answered", zero,
        gdp_e_if(a, f_ans, gdp_e_add(a, answered, one), answered));
    gdp_rb_add_state(rb, "running", zero,
        gdp_e_if(a, f_spw, gdp_e_add(a, running, one),
        gdp_e_if(a, f_fin, gdp_e_sub(a, running, one), running)));
    gdp_rb_add_state(rb, "ending", zero,
        e_bool(a, c_or2(a, is_ending, gdp_c_eq(a, kind, gdp_e_const(a, HUB_END)))));
    gdp_rb_add_state(rb, "concluded", zero,
        e_bool(a, c_or2(a, is_concluded, f_set)));

    gdp_rb_set_map_step_point(rb, "Live", c,
        gdp_e_if(a, f_spw, one, gdp_e_if(a, f_ext, zero, live_c)));
    gdp_rb_set_map_step_point(rb, "Run", c,
        gdp_e_if(a, f_spw, one, gdp_e_if(a, f_fin, zero, run_c)));
    gdp_rb_set_map_step_point(rb, "Pending", c,
        gdp_e_if(a, f_que, gdp_e_add(a, pend_c, one),
        gdp_e_if(a, f_fed, gdp_e_sub(a, pend_c, one), pend_c)));
    gdp_rb_set_map_step_point(rb, "Listed", c,
        gdp_e_if(a, f_lch, one, gdp_e_if(a, f_rep, zero, list_c)));
    gdp_rb_set_map_step_point(rb, "Reaps", c,
        gdp_e_if(a, f_rep, gdp_e_add(a, reap_c, one), reap_c));

    /* 9 invariant laws */
    gdp_rb_add_law(rb,
        "no request is answered twice: answers and open requests add up to the requests accepted",
        gdp_c_eq(a, gdp_e_add(a, answered, open), accepted));
    gdp_rb_add_law(rb,
        "a connection runs at most 16 session children",
        gdp_c_le(a, running, gdp_e_const(a, K_CHILDREN_MAX)));
    gdp_rb_add_law(rb,
        "a session child queues at most 64 writes, closes and stops",
        gdp_c_le(a, pend_j, gdp_e_const(a, K_PENDING_MAX)));
    gdp_rb_add_law(rb,
        "the session concludes only once it is ending",
        gdp_c_implies(a, is_concluded, is_ending));
    gdp_rb_add_law(rb,
        "every accepted request is answered before the session exits",
        gdp_c_implies(a, is_concluded, gdp_c_eq(a, answered, accepted)));
    gdp_rb_add_law(rb,
        "a child's group is listed until it is reaped, and reaped at most once",
        gdp_c_le(a, gdp_e_add(a, list_j, reap_j), one));
    gdp_rb_add_law(rb,
        "a child leaves supervision only once its group is reaped",
        gdp_c_implies(a, gdp_c_eq(a, live_j, zero), gdp_c_eq(a, list_j, zero)));
    gdp_rb_add_law(rb,
        "no session child is still supervised once the session has concluded",
        gdp_c_implies(a, is_concluded, gdp_c_eq(a, live_j, zero)));
    gdp_rb_add_law(rb,
        "no child survives the conclusion: every group started was reaped exactly once, none is left for the watchdog",
        gdp_c_implies(a, is_concluded, gdp_c_eq(a, list_j, zero)));

    /* 3 step laws */
    const gdp_e_t *after_acc = gdp_e_next(a, accepted);
    const gdp_e_t *after_ans = gdp_e_next(a, answered);
    const gdp_e_t *after_end = gdp_e_next(a, ending);

    gdp_rb_add_step_law_when(rb,
        "nothing is accepted once the session is ending",
        is_ending, gdp_c_eq(a, after_acc, accepted), 1u);
    gdp_rb_add_step_law(rb,
        "an answer is written only for an open request",
        gdp_c_implies(a, gdp_c_gt(a, after_ans, answered), gdp_c_gt(a, open, zero)));
    gdp_rb_add_step_law(rb,
        "the first ending wins: an ending is never undone",
        gdp_c_implies(a, is_ending, gdp_c_eq(a, after_end, one)));

    return rb;
}

typedef struct hub_model_child {
    uint64_t live;
    uint64_t run;
    uint64_t pending;
    uint64_t listed;
    uint64_t reaps;
} hub_model_child_t;

typedef struct hub_model {
    uint64_t open;
    uint64_t accepted;
    uint64_t answered;
    uint64_t running;
    uint64_t ending;
    uint64_t concluded;
    uint64_t live_sum;
    uint64_t pending_sum;
    hub_model_child_t cells[128];
} hub_model_t;

static void hub_model_step(hub_model_t *m, hub_kind_t kind, size_t c) {
    hub_model_child_t *ch = &m->cells[c];
    bool is_end = (m->ending == 1u);
    bool is_con = (m->concluded == 1u);

    bool accepting = (kind == HUB_LINE) && !is_end;
    bool answering = (kind == HUB_ANSWER) && m->open > 0u;
    bool spawning  = (kind == HUB_SPAWN) && !is_end && ch->live == 0u && ch->run == 0u &&
                     m->running < K_CHILDREN_MAX;
    bool launching = (kind == HUB_LAUNCH) && ch->live == 1u && ch->listed == 0u && ch->reaps == 0u;
    bool reaping   = (kind == HUB_REAP) && ch->listed == 1u;
    bool finishing = ((kind == HUB_FINISH) || ((kind == HUB_EXIT) && ch->listed == 0u)) && ch->run > 0u;
    bool exiting   = (kind == HUB_EXIT) && ch->listed == 0u;
    bool queueing  = (kind == HUB_QUEUE) && ch->pending < K_PENDING_MAX;
    bool feeding   = (kind == HUB_FED) && ch->pending > 0u;
    bool settling  = (kind == HUB_SETTLE) && is_end && m->open == 0u &&
                     m->live_sum == 0u && m->pending_sum == 0u;

    uint64_t next_open = accepting ? (m->open + 1u) : (answering ? (m->open - 1u) : m->open);
    uint64_t next_acc  = accepting ? (m->accepted + 1u) : m->accepted;
    uint64_t next_ans  = answering ? (m->answered + 1u) : m->answered;
    uint64_t next_run  = spawning ? (m->running + 1u) : (finishing ? (m->running - 1u) : m->running);
    uint64_t next_end  = (is_end || kind == HUB_END) ? 1u : 0u;
    uint64_t next_con  = (is_con || settling) ? 1u : 0u;

    uint64_t old_live = ch->live;
    uint64_t old_pend = ch->pending;

    uint64_t new_live = spawning ? 1u : (exiting ? 0u : ch->live);
    uint64_t new_run  = spawning ? 1u : (finishing ? 0u : ch->run);
    uint64_t new_pend = queueing ? (ch->pending + 1u) : (feeding ? (ch->pending - 1u) : ch->pending);
    uint64_t new_list = launching ? 1u : (reaping ? 0u : ch->listed);
    uint64_t new_reap = reaping ? (ch->reaps + 1u) : ch->reaps;

    m->open      = next_open;
    m->accepted  = next_acc;
    m->answered  = next_ans;
    m->running   = next_run;
    m->ending    = next_end;
    m->concluded = next_con;

    m->live_sum    = m->live_sum - old_live + new_live;
    m->pending_sum = m->pending_sum - old_pend + new_pend;

    ch->live    = new_live;
    ch->run     = new_run;
    ch->pending = new_pend;
    ch->listed  = new_list;
    ch->reaps   = new_reap;
}

static jev_law_agreement_t hub_held(void) {
    jev_law_rng_t r = jev_law_rng_new(71u);
    size_t checked = 0u;
    size_t full = 0u;
    size_t crowded = 0u;

    for (size_t iter = 0u; iter < 400u; iter++) {
        hub_model_t model;
        memset(&model, 0, sizeof(model));
        jev_hub_t h;
        jev_hub_init(&h);

        size_t spawned[128];
        size_t n_spawned = 0u;
        size_t fresh = 0u;
        size_t press = jev_law_rng_next(&r, 3u);

        for (size_t step = 0u; step < 120u; step++) {
            hub_kind_t drawn;
            if (press == 1u && jev_law_rng_next(&r, 4u) > 0u) {
                drawn = HUB_SPAWN;
            } else if (press == 2u && jev_law_rng_next(&r, 5u) > 0u) {
                drawn = (jev_law_rng_next(&r, 8u) == 0u) ? HUB_FED : HUB_QUEUE;
            } else {
                drawn = (hub_kind_t)jev_law_rng_next(&r, 11u);
            }
            hub_kind_t kind = drawn;
            if (n_spawned == 0u &&
                (drawn == HUB_LAUNCH || drawn == HUB_REAP || drawn == HUB_FINISH ||
                 drawn == HUB_EXIT || drawn == HUB_QUEUE || drawn == HUB_FED)) {
                kind = HUB_LINE;
            }
            size_t c = (kind == HUB_SPAWN) ? fresh
                     : (n_spawned == 0u)   ? 0u
                     : (press == 2u)       ? spawned[0]
                     : spawned[jev_law_rng_next(&r, n_spawned)];
            char dir[32];
            snprintf(dir, sizeof(dir), "d%zu", c);

            bool rejected = false;
            switch (kind) {
            case HUB_LINE:
                if (jev_hub_serving(&h)) {
                    (void)jev_hub_accept(&h);
                } else {
                    rejected = (jev_hub_accept(&h) != NULL);
                }
                break;
            case HUB_ANSWER:
                if (h.open > 0u) {
                    (void)jev_hub_answer(&h);
                } else {
                    rejected = (jev_hub_answer(&h) != NULL);
                }
                break;
            case HUB_SPAWN:
                if (jev_hub_room(&h) && jev_hub_serving(&h)) {
                    (void)jev_hub_starting(&h, dir);
                } else {
                    rejected = (jev_hub_starting(&h, dir) != NULL);
                }
                break;
            case HUB_LAUNCH: {
                const jev_hub_child_t *ch = jev_hub_get(&h, dir);
                if (ch && ch->live && ch->group == JEV_GROUP_NONE) {
                    (void)jev_hub_spawned(&h, dir);
                } else {
                    rejected = (jev_hub_spawned(&h, dir) != NULL);
                }
                break;
            }
            case HUB_REAP: {
                const jev_hub_child_t *ch = jev_hub_get(&h, dir);
                if (ch && ch->group == JEV_GROUP_LISTED) {
                    (void)jev_hub_reaped(&h, dir);
                } else {
                    rejected = (jev_hub_reaped(&h, dir) != NULL);
                }
                break;
            }
            case HUB_FINISH:
                jev_hub_finished(&h, dir);
                break;
            case HUB_EXIT: {
                const jev_hub_child_t *ch = jev_hub_get(&h, dir);
                if (ch && ch->group != JEV_GROUP_LISTED) {
                    (void)jev_hub_exited(&h, dir);
                } else {
                    rejected = (jev_hub_exited(&h, dir) != NULL);
                }
                break;
            }
            case HUB_QUEUE:
                (void)jev_hub_queue(&h, dir);
                break;
            case HUB_FED:
                jev_hub_fed(&h, dir);
                break;
            case HUB_END:
                (void)jev_hub_end(&h, 0, "");
                break;
            case HUB_SETTLE:
                (void)jev_hub_conclude(&h);
                break;
            }

            if (kind == HUB_SPAWN && !rejected && jev_hub_get(&h, dir) != NULL) {
                bool found = false;
                for (size_t i = 0u; i < n_spawned; i++) {
                    if (spawned[i] == c) { found = true; break; }
                }
                if (!found && n_spawned < 128u) {
                    spawned[n_spawned++] = c;
                    fresh++;
                }
            }

            hub_model_step(&model, kind, c);
            checked++;

            if (model.open != (uint64_t)h.open ||
                model.accepted != (uint64_t)h.accepted ||
                model.answered != (uint64_t)h.answered ||
                model.running != (uint64_t)jev_hub_running(&h) ||
                model.ending != (uint64_t)(h.ending.set ? 1u : 0u) ||
                model.concluded != (uint64_t)(h.concluded ? 1u : 0u)) {
                jev_hub_free(&h);
                return jev_law_agree_failf(checked, "hub scalar mismatch on kind %d", (int)kind);
            }

            size_t listed_count = 0u;
            for (size_t i = 0u; i < n_spawned; i++) {
                size_t k = spawned[i];
                char kd[32];
                snprintf(kd, sizeof(kd), "d%zu", k);
                const jev_hub_child_t *ch = jev_hub_get(&h, kd);
                if (!ch) {
                    jev_hub_free(&h);
                    return jev_law_agree_failf(checked, "missing hub child %zu", k);
                }
                const hub_model_child_t *mc = &model.cells[k];
                if (mc->live != (uint64_t)(ch->live ? 1u : 0u) ||
                    mc->run != (uint64_t)((ch->live && !ch->finished) ? 1u : 0u) ||
                    mc->pending != (uint64_t)ch->pending ||
                    mc->listed != (uint64_t)(ch->group == JEV_GROUP_LISTED ? 1u : 0u) ||
                    mc->reaps != (uint64_t)(ch->group == JEV_GROUP_REAPED ? 1u : 0u)) {
                    jev_hub_free(&h);
                    return jev_law_agree_failf(checked, "hub map mismatch at child %zu", k);
                }
                if (ch->group == JEV_GROUP_LISTED) listed_count++;
            }

            jev_strvec_t listed_vec;
            jev_strvec_init(&listed_vec);
            jev_hub_listed(&h, &listed_vec);
            size_t listed_len = listed_vec.len;
            jev_strvec_free(&listed_vec);

            if (listed_len != listed_count) {
                jev_hub_free(&h);
                return jev_law_agree_fail(checked, "Hub.listed disagrees with the children");
            }
            if (h.concluded && listed_len != 0u) {
                jev_hub_free(&h);
                return jev_law_agree_fail(checked, "concluded with a group still listed");
            }
            if (jev_hub_running(&h) == JEV_SERVE_CHILDREN_MAX) crowded++;
            for (size_t i = 0u; i < h.children_len; i++) {
                if (h.children[i].child.pending == JEV_SERVE_PENDING_MAX) {
                    full++;
                    break;
                }
            }
        }
        jev_hub_free(&h);
    }

    if (full == 0u || crowded == 0u) {
        return jev_law_agree_failf(checked,
            "the runs never reached a bound (16 children: %zu steps, 64 queued: %zu steps)",
            crowded, full);
    }
    return jev_law_agree_ok(checked);
}

/* =========================================================================
 * 2. Serve Jev Client serialization
 * ========================================================================= */

static gdp_rule_builder_t *build_serve_jev_client(gdp_arena_t *a, bool race_bug) {
    gdp_rule_builder_t *rb = (gdp_rule_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*rb));
    gdp_rb_init(rb, a, "serve jev client");

    gdp_rb_add_choice_input(rb, "kind", 2u);

    const gdp_e_t *kind     = gdp_e_var(a, "kind");
    const gdp_e_t *holding  = gdp_e_var(a, "holding");
    const gdp_e_t *waiting  = gdp_e_var(a, "waiting");
    const gdp_e_t *arrived  = gdp_e_var(a, "arrived");
    const gdp_e_t *returned = gdp_e_var(a, "returned");
    const gdp_e_t *zero     = gdp_e_const(a, 0u);
    const gdp_e_t *one      = gdp_e_const(a, 1u);

    const gdp_c_t *is_arrive = gdp_c_eq(a, kind, zero);
    const gdp_c_t *is_return = gdp_c_eq(a, kind, one);

    gdp_rb_add_flag(rb, "starts",
        race_bug ? is_arrive : c_and2(a, is_arrive, gdp_c_eq(a, holding, zero)));
    gdp_rb_add_flag(rb, "queues",
        race_bug ? gdp_c_false(a) : c_and2(a, is_arrive, gdp_c_gt(a, holding, zero)));
    gdp_rb_add_flag(rb, "returns", c_and2(a, is_return, gdp_c_gt(a, holding, zero)));

    const gdp_c_t *f_starts  = gdp_c_flag(a, "starts");
    const gdp_c_t *f_queues  = gdp_c_flag(a, "queues");
    const gdp_c_t *f_returns = gdp_c_flag(a, "returns");

    gdp_rb_add_state(rb, "holding", zero,
        gdp_e_if(a, f_starts, gdp_e_add(a, holding, one),
        gdp_e_if(a, c_and2(a, f_returns, gdp_c_eq(a, waiting, zero)),
                 gdp_e_sub(a, holding, one), holding)));
    gdp_rb_add_state(rb, "waiting", zero,
        gdp_e_if(a, f_queues, gdp_e_add(a, waiting, one),
        gdp_e_if(a, c_and2(a, f_returns, gdp_c_gt(a, waiting, zero)),
                 gdp_e_sub(a, waiting, one), waiting)));
    gdp_rb_add_state(rb, "arrived", zero,
        gdp_e_if(a, c_or2(a, f_starts, f_queues), gdp_e_add(a, arrived, one), arrived));
    gdp_rb_add_state(rb, "returned", zero,
        gdp_e_if(a, f_returns, gdp_e_add(a, returned, one), returned));

    gdp_rb_add_law(rb, "one evaluation holds the session client at a time",
                   gdp_c_le(a, holding, one));
    if (!race_bug) {
        gdp_rb_add_law(rb, "no evaluation waits while the client is free",
                       gdp_c_implies(a, gdp_c_eq(a, holding, zero), gdp_c_eq(a, waiting, zero)));
        gdp_rb_add_law(rb, "every evaluation that arrived runs once, in turn",
                       gdp_c_eq(a, arrived, gdp_e_add(a, gdp_e_add(a, returned, holding), waiting)));
        gdp_rb_add_step_law_when(rb,
            "a request arriving while the client is held waits its turn",
            c_and2(a, is_arrive, gdp_c_gt(a, holding, zero)),
            gdp_c_eq(a, gdp_e_next(a, holding), holding),
            1u);
    }
    return rb;
}

/* POSIX mutex-serialized JevSession matching JevSession::use_client */
typedef struct jev_gate {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool open;
    uint8_t _pad[7];
} jev_gate_t;

static void jev_gate_init(jev_gate_t *g) {
    pthread_mutex_init(&g->mu, NULL);
    pthread_cond_init(&g->cv, NULL);
    g->open = false;
}

static void jev_gate_destroy(jev_gate_t *g) {
    pthread_cond_destroy(&g->cv);
    pthread_mutex_destroy(&g->mu);
}

static void jev_gate_signal(jev_gate_t *g) {
    pthread_mutex_lock(&g->mu);
    g->open = true;
    pthread_cond_signal(&g->cv);
    pthread_mutex_unlock(&g->mu);
}

static void jev_gate_wait(jev_gate_t *g) {
    pthread_mutex_lock(&g->mu);
    while (!g->open) {
        pthread_cond_wait(&g->cv, &g->mu);
    }
    pthread_mutex_unlock(&g->mu);
}

typedef struct jev_session_box {
    pthread_mutex_t mu;
    jev_client_t client;
    pthread_mutex_t err_mu;
    char *err_msg;
    atomic_size_t holding;
    atomic_size_t started;
    atomic_size_t returned;
    atomic_size_t latest;
    atomic_size_t holder;
} jev_session_box_t;

typedef struct jev_worker_arg {
    jev_session_box_t *box;
    jev_gate_t *gate;
    size_t id;
} jev_worker_arg_t;

static void *jev_session_worker(void *raw) {
    jev_worker_arg_t *arg = (jev_worker_arg_t *)raw;
    jev_session_box_t *box = arg->box;

    pthread_mutex_lock(&box->mu);

    size_t expected = atomic_load_explicit(&box->latest, memory_order_seq_cst);
    char exp_buf[32];
    snprintf(exp_buf, sizeof(exp_buf), "%zu", expected);
    if (!box->client.key || strcmp(box->client.key, exp_buf) != 0) {
        pthread_mutex_lock(&box->err_mu);
        if (!box->err_msg) {
            jev_buf_t eb;
            jev_buf_init(&eb);
            jev_buf_append_fmt(&eb, "an evaluation got client %s, not the latest %s",
                               box->client.key ? box->client.key : "", exp_buf);
            box->err_msg = jev_buf_take(&eb, NULL);
        }
        pthread_mutex_unlock(&box->err_mu);
    }

    size_t cur = atomic_fetch_add_explicit(&box->holding, 1u, memory_order_seq_cst) + 1u;
    atomic_store_explicit(&box->holder, arg->id, memory_order_seq_cst);
    atomic_fetch_add_explicit(&box->started, 1u, memory_order_seq_cst);
    if (cur > 1u) {
        pthread_mutex_lock(&box->err_mu);
        if (!box->err_msg) {
            box->err_msg = jev_xstrdup("two evaluations held the client at once");
        }
        pthread_mutex_unlock(&box->err_mu);
    }

    jev_gate_wait(arg->gate);

    atomic_fetch_sub_explicit(&box->holding, 1u, memory_order_seq_cst);
    size_t next_ver = atomic_fetch_add_explicit(&box->latest, 1u, memory_order_seq_cst) + 1u;
    char next_buf[32];
    snprintf(next_buf, sizeof(next_buf), "%zu", next_ver);
    free(box->client.key);
    box->client.key = jev_xstrdup(next_buf);
    atomic_fetch_add_explicit(&box->returned, 1u, memory_order_seq_cst);

    pthread_mutex_unlock(&box->mu);
    return NULL;
}

static bool moved_past_atomic(atomic_size_t *counter, size_t prev) {
    uint64_t deadline = jev_sys_now_ms() + 10000u;
    while (atomic_load_explicit(counter, memory_order_seq_cst) == prev) {
        if (jev_sys_now_ms() >= deadline) return false;
        usleep(50u);
    }
    return true;
}

static jev_law_agreement_t jev_held(void) {
    jev_law_rng_t r = jev_law_rng_new(73u);
    size_t checked = 0u;

    for (size_t iter = 0u; iter < 30u; iter++) {
        jev_session_box_t box;
        memset(&box, 0, sizeof(box));
        pthread_mutex_init(&box.mu, NULL);
        pthread_mutex_init(&box.err_mu, NULL);
        jev_client_init(&box.client);
        jev_settings_set(&box.client.settings, "", "", "", 1000u);
        box.client.budget = jev_budget_make(0u, 0u);
        box.client.key = jev_xstrdup("0");

        jev_gate_t gates[40];
        jev_worker_arg_t wargs[40];
        pthread_t threads[40];
        size_t n_threads = 0u;

        size_t arrived = 0u;
        uint64_t m_hold = 0u, m_wait = 0u, m_arr = 0u, m_ret = 0u;
        char *failure = NULL;

        for (size_t step = 0u; step < 40u; step++) {
            bool is_arrive = (jev_law_rng_next(&r, 2u) == 0u);
            if (is_arrive) {
                bool was_idle =
                    atomic_load_explicit(&box.holding, memory_order_seq_cst) == 0u &&
                    arrived == atomic_load_explicit(&box.started, memory_order_seq_cst);
                size_t prev_started = atomic_load_explicit(&box.started, memory_order_seq_cst);
                size_t id = n_threads++;
                arrived++;
                jev_gate_init(&gates[id]);
                wargs[id] = (jev_worker_arg_t){ .box = &box, .gate = &gates[id], .id = id };
                if (pthread_create(&threads[id], NULL, jev_session_worker, &wargs[id]) != 0) {
                    failure = jev_xstrdup("pthread_create failed");
                    n_threads--;
                    jev_gate_destroy(&gates[id]);
                    break;
                }
                if (was_idle) {
                    if (!moved_past_atomic(&box.started, prev_started)) {
                        failure = jev_xstrdup("an evaluation never got the free client");
                        break;
                    }
                } else {
                    usleep(100u);
                }
            } else if (arrived > atomic_load_explicit(&box.returned, memory_order_seq_cst)) {
                size_t prev_returned = atomic_load_explicit(&box.returned, memory_order_seq_cst);
                bool expect_next = arrived > atomic_load_explicit(&box.started, memory_order_seq_cst);
                size_t prev_started = atomic_load_explicit(&box.started, memory_order_seq_cst);
                size_t who = atomic_load_explicit(&box.holder, memory_order_seq_cst);
                jev_gate_signal(&gates[who]);
                if (!moved_past_atomic(&box.returned, prev_returned)) {
                    failure = jev_xstrdup("the holder never returned the client");
                    break;
                }
                if (expect_next && !moved_past_atomic(&box.started, prev_started)) {
                    failure = jev_xstrdup("no waiting evaluation got the returned client");
                    break;
                }
            }

            pthread_mutex_lock(&box.err_mu);
            if (box.err_msg) {
                failure = jev_xstrdup(box.err_msg);
            }
            pthread_mutex_unlock(&box.err_mu);
            if (failure) break;

            bool starts  = is_arrive && m_hold == 0u;
            bool queues  = is_arrive && m_hold > 0u;
            bool returns = !is_arrive && m_hold > 0u;
            uint64_t nh = starts ? (m_hold + 1u) : ((returns && m_wait == 0u) ? (m_hold - 1u) : m_hold);
            uint64_t nw = queues ? (m_wait + 1u) : ((returns && m_wait > 0u) ? (m_wait - 1u) : m_wait);
            uint64_t na = (starts || queues) ? (m_arr + 1u) : m_arr;
            uint64_t nr = returns ? (m_ret + 1u) : m_ret;
            m_hold = nh; m_wait = nw; m_arr = na; m_ret = nr;

            checked++;
            uint64_t real_h = (uint64_t)atomic_load_explicit(&box.holding, memory_order_seq_cst);
            size_t st_started = atomic_load_explicit(&box.started, memory_order_seq_cst);
            uint64_t real_w = (arrived > st_started) ? (uint64_t)(arrived - st_started) : 0u;
            uint64_t real_a = (uint64_t)arrived;
            uint64_t real_r = (uint64_t)atomic_load_explicit(&box.returned, memory_order_seq_cst);
            if (m_hold != real_h || m_wait != real_w || m_arr != real_a || m_ret != real_r) {
                jev_buf_t fb;
                jev_buf_init(&fb);
                jev_buf_append_fmt(&fb,
                    "JevSession mismatch: rule=(%llu,%llu,%llu,%llu) real=(%llu,%llu,%llu,%llu)",
                    (unsigned long long)m_hold, (unsigned long long)m_wait,
                    (unsigned long long)m_arr, (unsigned long long)m_ret,
                    (unsigned long long)real_h, (unsigned long long)real_w,
                    (unsigned long long)real_a, (unsigned long long)real_r);
                failure = jev_buf_take(&fb, NULL);
                break;
            }
        }

        for (size_t i = 0u; i < n_threads; i++) {
            jev_gate_signal(&gates[i]);
        }
        for (size_t i = 0u; i < n_threads; i++) {
            pthread_join(threads[i], NULL);
            jev_gate_destroy(&gates[i]);
        }
        free(box.err_msg);
        jev_client_free(&box.client);
        pthread_mutex_destroy(&box.err_mu);
        pthread_mutex_destroy(&box.mu);

        if (failure) {
            jev_law_agreement_t res = jev_law_agree_fail(checked, failure);
            free(failure);
            return res;
        }
    }
    return jev_law_agree_ok(checked);
}

/* =========================================================================
 * 3. Decision concurrency bounds
 * ========================================================================= */

static gdp_fun_builder_t *build_concurrency_bounds(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, "decision concurrency bounds");

    gdp_fb_add_param(fb, "n");
    const gdp_e_t *n    = gdp_e_var(a, "n");
    const gdp_e_t *zero = gdp_e_const(a, 0u);
    const gdp_e_t *one  = gdp_e_const(a, 1u);
    const gdp_e_t *lim  = gdp_e_const(a, sloppy ? 33u : 32u);

    gdp_fb_add_return(fb, "out_accepted",
        e_bool(a, c_and2(a, gdp_c_ge(a, n, one), gdp_c_le(a, n, lim))));
    const gdp_e_t *acc = gdp_e_var(a, "out_accepted");

    if (!sloppy) {
        gdp_fb_add_law(fb, "zero decision concurrency is refused",
                       gdp_c_implies(a, gdp_c_eq(a, n, zero), c_is_false(a, acc)));
    }
    gdp_fb_add_law(fb, "decision concurrency past 32 is refused",
                   gdp_c_implies(a, gdp_c_gt(a, n, gdp_e_const(a, 32u)), c_is_false(a, acc)));
    if (!sloppy) {
        gdp_fb_add_law(fb, "1..32 decision concurrency is accepted",
                       gdp_c_implies(a, c_and2(a, gdp_c_ge(a, n, one),
                                               gdp_c_le(a, n, gdp_e_const(a, 32u))),
                                     c_is_true(a, acc)));
    }
    return fb;
}

static jev_law_agreement_t concurrency_bounds_held(void) {
    size_t checked = 0u;
    for (uint64_t n = 0u; n <= 40u; n++) {
        bool want = (n >= 1u && n <= 32u);
        char buf[32];
        int len = snprintf(buf, sizeof(buf), "%llu", (unsigned long long)n);
        uint32_t out_v = 0u;
        jev_err_t err;
        jev_err_init(&err);
        bool got = jev_cli_decision_concurrency_checked(buf, (size_t)len, &out_v, &err);
        jev_err_free(&err);
        if (got != want) {
            return jev_law_agree_failf(checked, "decision_concurrency_checked(%llu)",
                                       (unsigned long long)n);
        }
        checked++;
    }
    static const char *const bads[8] = {
        "", "-1", "+1", "1.5", " 2", "2 ", "abc", "999999999999",
    };
    for (size_t i = 0u; i < 8u; i++) {
        uint32_t out_v = 0u;
        jev_err_t err;
        jev_err_init(&err);
        bool got = jev_cli_decision_concurrency_checked(bads[i], strlen(bads[i]), &out_v, &err);
        jev_err_free(&err);
        if (got) {
            return jev_law_agree_failf(checked, "accepted invalid concurrency \"%s\"", bads[i]);
        }
        checked++;
    }
    return jev_law_agree_exhaustive(checked);
}

/* =========================================================================
 * 4. Concurrent decision session & shared budget
 * ========================================================================= */

typedef enum concurrent_op {
    CONC_DISPATCH           = 0,
    CONC_ABORT_PRE_DISPATCH = 1,
    CONC_COMPLETE_KNOWN     = 2,
    CONC_COMPLETE_UNBOUNDED = 3,
} concurrent_op_t;

static gdp_rule_builder_t *build_concurrent_decision(gdp_arena_t *a, int broken_kind) {
    gdp_rule_builder_t *rb = (gdp_rule_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*rb));
    gdp_rb_init(rb, a, "concurrent decision session");

    gdp_rb_add_param(rb, "concurrency");
    gdp_rb_add_param(rb, "calls");
    gdp_rb_add_param(rb, "limit");
    gdp_rb_add_choice_input(rb, "op", 4u);
    gdp_rb_add_input(rb, "input");
    gdp_rb_add_input(rb, "output");

    const gdp_e_t *conc        = gdp_e_var(a, "concurrency");
    const gdp_e_t *calls       = gdp_e_var(a, "calls");
    const gdp_e_t *limit       = gdp_e_var(a, "limit");
    const gdp_e_t *op          = gdp_e_var(a, "op");
    const gdp_e_t *input       = gdp_e_var(a, "input");
    const gdp_e_t *output      = gdp_e_var(a, "output");
    const gdp_e_t *in_flight   = gdp_e_var(a, "in_flight");
    const gdp_e_t *remaining   = gdp_e_var(a, "remaining");
    const gdp_e_t *evaluations = gdp_e_var(a, "evaluations");
    const gdp_e_t *tokens      = gdp_e_var(a, "tokens");
    const gdp_e_t *stopped     = gdp_e_var(a, "stopped");
    const gdp_e_t *zero        = gdp_e_const(a, 0u);
    const gdp_e_t *one         = gdp_e_const(a, 1u);

    const gdp_c_t *op_disp  = gdp_c_eq(a, op, gdp_e_const(a, CONC_DISPATCH));
    const gdp_c_t *op_abort = gdp_c_eq(a, op, gdp_e_const(a, CONC_ABORT_PRE_DISPATCH));
    const gdp_c_t *op_known = gdp_c_eq(a, op, gdp_e_const(a, CONC_COMPLETE_KNOWN));
    const gdp_c_t *op_unb   = gdp_c_eq(a, op, gdp_e_const(a, CONC_COMPLETE_UNBOUNDED));

    const gdp_c_t *is_stopped  = c_is_true(a, stopped);
    const gdp_c_t *not_stopped = c_is_false(a, stopped);
    const gdp_e_t *io_sum      = gdp_e_add(a, input, output);
    const gdp_c_t *over_cmp    = c_or3(a, gdp_c_gt(a, input, limit),
                                       gdp_c_gt(a, output, limit),
                                       gdp_c_gt(a, io_sum, gdp_e_sub(a, limit, tokens)));

    const gdp_c_t *disp_c = NULL;
    if (broken_kind == 1) {
        /* OverSlot */
        disp_c = c_and4(a, op_disp, not_stopped, gdp_c_gt(a, remaining, zero), gdp_c_lt(a, tokens, limit));
    } else if (broken_kind == 3) {
        /* IgnoreStopped */
        disp_c = c_and3(a, op_disp, gdp_c_lt(a, in_flight, conc), gdp_c_gt(a, remaining, zero));
    } else {
        disp_c = c_and5(a, op_disp, gdp_c_lt(a, in_flight, conc), not_stopped,
                        gdp_c_gt(a, remaining, zero), gdp_c_lt(a, tokens, limit));
    }

    gdp_rb_add_flag(rb, "dispatches", disp_c);
    gdp_rb_add_flag(rb, "aborts", c_and3(a, op_abort, gdp_c_gt(a, in_flight, zero),
                                         gdp_c_gt(a, evaluations, zero)));
    gdp_rb_add_flag(rb, "completes_known", c_and2(a, op_known, gdp_c_gt(a, in_flight, zero)));
    gdp_rb_add_flag(rb, "completes_unbounded", c_and2(a, op_unb, gdp_c_gt(a, in_flight, zero)));
    gdp_rb_add_flag(rb, "over", c_and3(a, op_known, gdp_c_gt(a, in_flight, zero), over_cmp));
    if (broken_kind == 0 || broken_kind == 3) {
        gdp_rb_add_flag(rb, "hits_limit",
            c_and4(a, op_known, gdp_c_gt(a, in_flight, zero), gdp_c_not(a, over_cmp),
                   gdp_c_ge(a, gdp_e_add(a, tokens, io_sum), limit)));
    }
    if (broken_kind == 0) {
        gdp_rb_add_flag(rb, "restores",
            c_and5(a, op_abort, gdp_c_gt(a, in_flight, zero), gdp_c_gt(a, evaluations, zero),
                   not_stopped, gdp_c_lt(a, tokens, limit)));
    }

    const gdp_c_t *f_disp  = gdp_c_flag(a, "dispatches");
    const gdp_c_t *f_abort = gdp_c_flag(a, "aborts");
    const gdp_c_t *f_ck    = gdp_c_flag(a, "completes_known");
    const gdp_c_t *f_cu    = gdp_c_flag(a, "completes_unbounded");
    const gdp_c_t *f_over  = gdp_c_flag(a, "over");
    const gdp_c_t *f_hits  = gdp_c_flag(a, "hits_limit");
    const gdp_c_t *f_rest  = gdp_c_flag(a, "restores");

    gdp_rb_add_state(rb, "in_flight", zero,
        gdp_e_if(a, f_disp, gdp_e_add(a, in_flight, one),
        gdp_e_if(a, c_or3(a, f_abort, f_ck, f_cu), gdp_e_sub(a, in_flight, one), in_flight)));

    const gdp_e_t *rem_step = NULL;
    if (broken_kind == 0) {
        rem_step = gdp_e_if(a, c_or2(a, f_over, f_cu), zero,
                   gdp_e_if(a, f_disp, gdp_e_sub(a, remaining, one),
                   gdp_e_if(a, f_rest, gdp_e_add(a, remaining, one), remaining)));
    } else if (broken_kind == 2) {
        /* NoReserve */
        rem_step = gdp_e_if(a, c_or2(a, f_over, f_cu), zero, remaining);
    } else {
        rem_step = gdp_e_if(a, c_or2(a, f_over, f_cu), zero,
                   gdp_e_if(a, f_disp, gdp_e_sub(a, remaining, one), remaining));
    }
    gdp_rb_add_state(rb, "remaining", calls, rem_step);

    gdp_rb_add_state(rb, "evaluations", zero,
        gdp_e_if(a, f_disp, gdp_e_add(a, evaluations, one),
        gdp_e_if(a, f_abort, gdp_e_sub(a, evaluations, one), evaluations)));
    gdp_rb_add_state(rb, "tokens", zero,
        gdp_e_if(a, f_over, gdp_e_add(a, limit, one),
        gdp_e_if(a, f_ck, gdp_e_add(a, tokens, io_sum), tokens)));
    gdp_rb_add_state(rb, "stopped", zero,
        e_bool(a, (broken_kind == 0 || broken_kind == 3)
            ? c_or4(a, is_stopped, f_over, f_hits, f_cu)
            : c_or3(a, is_stopped, f_over, f_cu)));

    const gdp_e_t *after_rem  = gdp_e_next(a, remaining);
    const gdp_e_t *after_eval = gdp_e_next(a, evaluations);
    const gdp_e_t *after_tok  = gdp_e_next(a, tokens);
    const gdp_e_t *after_stop = gdp_e_next(a, stopped);

    if (broken_kind == 0) {
        gdp_rb_add_law(rb, "at most N decision calls execute concurrently",
                       gdp_c_le(a, in_flight, conc));
        gdp_rb_add_law(rb, "atomic pre-dispatch reservation never overshoots max-evaluations",
                       gdp_c_le(a, gdp_e_add(a, remaining, evaluations), calls));
        gdp_rb_add_law(rb, "every in-flight decision holds a reserved evaluation",
                       gdp_c_le(a, in_flight, evaluations));
        gdp_rb_add_law(rb, "reported tokens never pass the limit except by the saturating step",
                       gdp_c_le(a, tokens, gdp_e_add(a, limit, one)));

        gdp_rb_add_step_law(rb,
            "a new dispatch requires a free concurrency slot, a call left and tokens below limit",
            gdp_c_implies(a, gdp_c_gt(a, after_eval, evaluations),
                          c_and4(a, gdp_c_lt(a, in_flight, conc), not_stopped,
                                 gdp_c_gt(a, remaining, zero), gdp_c_lt(a, tokens, limit))));
        gdp_rb_add_step_law_when(rb,
            "an exhausted or stopped budget blocks all new dispatches",
            c_or3(a, is_stopped, gdp_c_eq(a, remaining, zero), gdp_c_ge(a, tokens, limit)),
            gdp_c_le(a, after_eval, evaluations), 1u);
        gdp_rb_add_step_law_when(rb,
            "unknown usage or transport uncertainty stops all future dispatches",
            f_cu, c_and2(a, c_is_true(a, after_stop), gdp_c_eq(a, after_rem, zero)), 1u);
        gdp_rb_add_step_law_when(rb,
            "a reported token overshoot stops all future dispatches",
            f_over,
            c_and3(a, c_is_true(a, after_stop), gdp_c_eq(a, after_rem, zero),
                   gdp_c_gt(a, after_tok, limit)),
            1u);
        gdp_rb_add_step_law_when(rb,
            "completion never refunds a call",
            c_or2(a, f_ck, f_cu),
            c_and2(a, gdp_c_le(a, after_rem, remaining), gdp_c_eq(a, after_eval, evaluations)),
            1u);
    } else if (broken_kind == 1) {
        gdp_rb_add_law(rb, "at most N decision calls execute concurrently",
                       gdp_c_le(a, in_flight, conc));
    } else if (broken_kind == 2) {
        gdp_rb_add_law(rb, "atomic pre-dispatch reservation never overshoots max-evaluations",
                       gdp_c_le(a, gdp_e_add(a, remaining, evaluations), calls));
    } else if (broken_kind == 3) {
        gdp_rb_add_step_law_when(rb,
            "an exhausted or stopped budget blocks all new dispatches",
            c_or3(a, is_stopped, gdp_c_eq(a, remaining, zero), gdp_c_ge(a, tokens, limit)),
            gdp_c_le(a, after_eval, evaluations), 1u);
    }
    return rb;
}

static jev_law_agreement_t concurrent_decision_held(void) {
    static const concurrent_op_t ops[5] = {
        CONC_DISPATCH, CONC_DISPATCH, CONC_ABORT_PRE_DISPATCH,
        CONC_COMPLETE_KNOWN, CONC_COMPLETE_UNBOUNDED,
    };
    jev_law_rng_t r = jev_law_rng_new(79u);
    size_t checked = 0u;

    for (size_t iter = 0u; iter < 500u; iter++) {
        uint32_t conc = (uint32_t)(jev_law_rng_next(&r, 6u) + 1u);
        uint64_t calls = (uint64_t)jev_law_rng_next(&r, 10u);
        uint64_t limit = (uint64_t)jev_law_rng_next(&r, 40u);

        uint64_t m_if = 0u, m_rem = calls, m_eval = 0u, m_tok = 0u;
        bool m_stop = false;
        jev_concurrent_budget_t cb = jev_cbudget_make(conc, jev_budget_make(calls, limit));

        for (size_t s = 0u; s < 24u; s++) {
            concurrent_op_t op = ops[jev_law_rng_next(&r, 5u)];
            uint64_t input = (uint64_t)jev_law_rng_next(&r, 25u);
            uint64_t output = (uint64_t)jev_law_rng_next(&r, 25u);

            switch (op) {
            case CONC_DISPATCH:
                if (jev_cbudget_try_acquire_slot(&cb)) {
                    if (!jev_cbudget_try_reserve(&cb, NULL)) {
                        jev_cbudget_release_slot(&cb);
                    }
                }
                break;
            case CONC_ABORT_PRE_DISPATCH:
                if (cb.in_flight > 0u && cb.budget.evaluations > 0u) {
                    jev_cbudget_abort_before_dispatch(&cb);
                    jev_cbudget_release_slot(&cb);
                }
                break;
            case CONC_COMPLETE_KNOWN:
                if (cb.in_flight > 0u) {
                    (void)jev_cbudget_account_decision(&cb, jev_usage_known(input, output), NULL);
                    jev_cbudget_release_slot(&cb);
                }
                break;
            case CONC_COMPLETE_UNBOUNDED:
                if (cb.in_flight > 0u) {
                    if (jev_law_rng_next(&r, 2u) == 0u) {
                        (void)jev_cbudget_account_decision(&cb, jev_usage_unknown(), NULL);
                    } else {
                        (void)jev_cbudget_stop_budget(&cb);
                    }
                    jev_cbudget_release_slot(&cb);
                }
                break;
            }

            bool disp = (op == CONC_DISPATCH) && m_if < conc && !m_stop && m_rem > 0u && m_tok < limit;
            bool abrt = (op == CONC_ABORT_PRE_DISPATCH) && m_if > 0u && m_eval > 0u;
            bool ck   = (op == CONC_COMPLETE_KNOWN) && m_if > 0u;
            bool cu   = (op == CONC_COMPLETE_UNBOUNDED) && m_if > 0u;
            uint64_t left = (limit >= m_tok) ? (limit - m_tok) : 0u;
            bool ov   = ck && (input > limit || output > limit || input + output > left);
            bool hl   = ck && !ov && (m_tok + input + output >= limit);
            bool rest = abrt && !m_stop && m_tok < limit;

            uint64_t n_if   = disp ? (m_if + 1u) : ((abrt || ck || cu) ? (m_if - 1u) : m_if);
            uint64_t n_rem  = (ov || cu) ? 0u : (disp ? (m_rem - 1u) : (rest ? (m_rem + 1u) : m_rem));
            uint64_t n_eval = disp ? (m_eval + 1u) : (abrt ? (m_eval - 1u) : m_eval);
            uint64_t n_tok  = ov ? (limit + 1u) : (ck ? (m_tok + input + output) : m_tok);
            bool n_stop     = m_stop || ov || hl || cu;
            m_if = n_if; m_rem = n_rem; m_eval = n_eval; m_tok = n_tok; m_stop = n_stop;

            checked++;
            if (m_if != (uint64_t)cb.in_flight ||
                m_rem != cb.budget.remaining ||
                m_eval != cb.budget.evaluations ||
                m_tok != cb.budget.tokens ||
                m_stop != cb.stopped) {
                return jev_law_agree_failf(checked,
                    "ConcurrentBudget mismatch on %d: rule=(%llu,%llu,%llu,%llu,%d) real=(%u,%llu,%llu,%llu,%d)",
                    (int)op, (unsigned long long)m_if, (unsigned long long)m_rem,
                    (unsigned long long)m_eval, (unsigned long long)m_tok, (int)m_stop,
                    (unsigned)cb.in_flight, (unsigned long long)cb.budget.remaining,
                    (unsigned long long)cb.budget.evaluations, (unsigned long long)cb.budget.tokens,
                    (int)cb.stopped);
            }
        }
    }
    return jev_law_agree_ok(checked);
}

/* =========================================================================
 * 5. Speculative and cancelled decision budget
 * ========================================================================= */

typedef enum speculative_op {
    SPEC_RESERVE          = 0,
    SPEC_SPEC_FAIL        = 1,
    SPEC_STRICT_FAIL      = 2,
    SPEC_KNOWN_OK         = 3,
    SPEC_KNOWN_OVER       = 4,
} speculative_op_t;

static gdp_rule_builder_t *build_speculative_budget(gdp_arena_t *a, bool refund_bug) {
    gdp_rule_builder_t *rb = (gdp_rule_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*rb));
    gdp_rb_init(rb, a, "speculative and cancelled decision budget");

    gdp_rb_add_param(rb, "calls");
    gdp_rb_add_param(rb, "limit");
    gdp_rb_add_choice_input(rb, "kind", 5u);
    gdp_rb_add_input(rb, "used");

    const gdp_e_t *calls       = gdp_e_var(a, "calls");
    const gdp_e_t *limit       = gdp_e_var(a, "limit");
    const gdp_e_t *kind        = gdp_e_var(a, "kind");
    const gdp_e_t *used        = gdp_e_var(a, "used");
    const gdp_e_t *remaining   = gdp_e_var(a, "remaining");
    const gdp_e_t *evaluations = gdp_e_var(a, "evaluations");
    const gdp_e_t *in_flight   = gdp_e_var(a, "in_flight");
    const gdp_e_t *tokens      = gdp_e_var(a, "tokens");
    const gdp_e_t *stopped     = gdp_e_var(a, "stopped");
    const gdp_e_t *zero        = gdp_e_const(a, 0u);
    const gdp_e_t *one         = gdp_e_const(a, 1u);

    const gdp_c_t *not_stopped = c_is_false(a, stopped);

    gdp_rb_add_flag(rb, "can_reserve",
        c_and4(a, gdp_c_eq(a, kind, gdp_e_const(a, SPEC_RESERVE)),
               not_stopped, gdp_c_gt(a, remaining, zero), gdp_c_lt(a, tokens, limit)));
    gdp_rb_add_flag(rb, "spec_fail",
        c_and2(a, gdp_c_eq(a, kind, gdp_e_const(a, SPEC_SPEC_FAIL)), gdp_c_gt(a, in_flight, zero)));
    if (!refund_bug) {
        gdp_rb_add_flag(rb, "strict_fail",
            c_and2(a, gdp_c_eq(a, kind, gdp_e_const(a, SPEC_STRICT_FAIL)), gdp_c_gt(a, in_flight, zero)));
        gdp_rb_add_flag(rb, "ok_finish",
            c_and3(a, gdp_c_eq(a, kind, gdp_e_const(a, SPEC_KNOWN_OK)),
                   gdp_c_gt(a, in_flight, zero),
                   gdp_c_le(a, gdp_e_add(a, tokens, used), limit)));
        gdp_rb_add_flag(rb, "over_finish",
            c_and2(a, gdp_c_eq(a, kind, gdp_e_const(a, SPEC_KNOWN_OVER)), gdp_c_gt(a, in_flight, zero)));
    }

    const gdp_c_t *f_res  = gdp_c_flag(a, "can_reserve");
    const gdp_c_t *f_sf   = gdp_c_flag(a, "spec_fail");
    const gdp_c_t *f_stf  = gdp_c_flag(a, "strict_fail");
    const gdp_c_t *f_ok   = gdp_c_flag(a, "ok_finish");
    const gdp_c_t *f_over = gdp_c_flag(a, "over_finish");

    if (refund_bug) {
        gdp_rb_add_state(rb, "remaining", calls,
            gdp_e_if(a, f_res, gdp_e_sub(a, remaining, one),
            gdp_e_if(a, f_sf, gdp_e_add(a, remaining, one), remaining)));
        gdp_rb_add_state(rb, "evaluations", zero,
            gdp_e_if(a, f_res, gdp_e_add(a, evaluations, one), evaluations));
        gdp_rb_add_state(rb, "in_flight", zero,
            gdp_e_if(a, f_res, gdp_e_add(a, in_flight, one),
            gdp_e_if(a, f_sf, gdp_e_sub(a, in_flight, one), in_flight)));
        gdp_rb_add_state(rb, "tokens", zero, tokens);
        gdp_rb_add_state(rb, "stopped", zero, stopped);

        gdp_rb_add_law(rb, "remaining plus evaluations never exceeds initial calls",
                       gdp_c_le(a, gdp_e_add(a, remaining, evaluations), calls));
    } else {
        gdp_rb_add_state(rb, "remaining", calls,
            gdp_e_if(a, f_res, gdp_e_sub(a, remaining, one),
            gdp_e_if(a, c_or2(a, f_stf, f_over), zero, remaining)));
        gdp_rb_add_state(rb, "evaluations", zero,
            gdp_e_if(a, f_res, gdp_e_add(a, evaluations, one), evaluations));
        gdp_rb_add_state(rb, "in_flight", zero,
            gdp_e_if(a, f_res, gdp_e_add(a, in_flight, one),
            gdp_e_if(a, c_or4(a, f_sf, f_stf, f_ok, f_over),
                     gdp_e_sub(a, in_flight, one), in_flight)));
        gdp_rb_add_state(rb, "tokens", zero,
            gdp_e_if(a, f_ok, gdp_e_add(a, tokens, used),
            gdp_e_if(a, f_over, gdp_e_add(a, limit, one), tokens)));
        gdp_rb_add_state(rb, "stopped", zero,
            gdp_e_if(a, c_or3(a, f_stf, f_over,
                              c_and2(a, f_ok, gdp_c_ge(a, gdp_e_add(a, tokens, used), limit))),
                     one, stopped));

        gdp_rb_add_law(rb, "speculative or cancelled dispatches never exceed max-evaluations",
                       gdp_c_le(a, evaluations, calls));
        gdp_rb_add_law(rb, "remaining plus evaluations never exceeds initial calls",
                       gdp_c_le(a, gdp_e_add(a, remaining, evaluations), calls));
        gdp_rb_add_law(rb, "in-flight calls never exceed dispatched evaluations",
                       gdp_c_le(a, in_flight, evaluations));

        const gdp_e_t *after_stop = gdp_e_next(a, stopped);
        const gdp_e_t *after_rem  = gdp_e_next(a, remaining);
        const gdp_e_t *after_eval = gdp_e_next(a, evaluations);

        gdp_rb_add_step_law_when(rb,
            "a speculative or cancelled transport failure does not poison an unstopped session",
            c_and3(a, gdp_c_eq(a, kind, gdp_e_const(a, SPEC_SPEC_FAIL)),
                   gdp_c_gt(a, in_flight, zero), not_stopped),
            c_and3(a, c_is_false(a, after_stop), gdp_c_eq(a, after_rem, remaining),
                   gdp_c_eq(a, after_eval, evaluations)),
            1u);
        gdp_rb_add_step_law_when(rb,
            "a strict transport failure still stops future dispatches",
            c_and2(a, gdp_c_eq(a, kind, gdp_e_const(a, SPEC_STRICT_FAIL)),
                   gdp_c_gt(a, in_flight, zero)),
            c_and2(a, c_is_true(a, after_stop), gdp_c_eq(a, after_rem, zero)),
            1u);
    }
    return rb;
}

static jev_law_agreement_t speculative_cancel_held(void) {
    jev_law_rng_t r = jev_law_rng_new(97u);
    size_t checked = 0u;

    for (size_t iter = 0u; iter < 300u; iter++) {
        uint64_t calls = (uint64_t)(1u + jev_law_rng_next(&r, 10u));
        uint64_t limit = (uint64_t)(10u + jev_law_rng_next(&r, 100u));
        jev_concurrent_budget_t cb = jev_cbudget_make(4u, jev_budget_make(calls, limit));
        uint64_t in_flight = 0u;

        uint64_t m_rem = calls, m_eval = 0u, m_if = 0u, m_tok = 0u;
        bool m_stop = false;

        for (size_t s = 0u; s < 40u; s++) {
            size_t pick = jev_law_rng_next(&r, 5u);
            uint64_t used = (uint64_t)jev_law_rng_next(&r, 35u);
            speculative_op_t kind;
            uint64_t actual_used = 0u;

            if (pick == 0u) {
                if (jev_cbudget_try_reserve(&cb, NULL)) in_flight++;
                kind = SPEC_RESERVE;
            } else if (pick == 1u) {
                if (in_flight > 0u) {
                    in_flight--;
                    (void)jev_cbudget_account_decision_speculative(&cb, jev_usage_unknown(), NULL);
                }
                kind = SPEC_SPEC_FAIL;
            } else if (pick == 2u) {
                if (in_flight > 0u) {
                    in_flight--;
                    (void)jev_cbudget_stop_budget(&cb);
                }
                kind = SPEC_STRICT_FAIL;
            } else if (pick == 3u) {
                if (in_flight > 0u && cb.budget.tokens + used <= limit) {
                    in_flight--;
                    (void)jev_cbudget_account_decision_speculative(&cb, jev_usage_known(used, 0u), NULL);
                }
                kind = SPEC_KNOWN_OK;
                actual_used = used;
            } else {
                if (in_flight > 0u) {
                    in_flight--;
                    (void)jev_cbudget_account_decision_speculative(&cb, jev_usage_known(limit + 1u, 0u), NULL);
                }
                kind = SPEC_KNOWN_OVER;
            }

            bool can_res = (kind == SPEC_RESERVE) && !m_stop && m_rem > 0u && m_tok < limit;
            bool sf      = (kind == SPEC_SPEC_FAIL) && m_if > 0u;
            bool stf     = (kind == SPEC_STRICT_FAIL) && m_if > 0u;
            bool okf     = (kind == SPEC_KNOWN_OK) && m_if > 0u && m_tok + actual_used <= limit;
            bool ovf     = (kind == SPEC_KNOWN_OVER) && m_if > 0u;

            uint64_t n_rem  = can_res ? (m_rem - 1u) : ((stf || ovf) ? 0u : m_rem);
            uint64_t n_eval = can_res ? (m_eval + 1u) : m_eval;
            uint64_t n_if   = can_res ? (m_if + 1u) : ((sf || stf || okf || ovf) ? (m_if - 1u) : m_if);
            uint64_t n_tok  = okf ? (m_tok + actual_used) : (ovf ? (limit + 1u) : m_tok);
            bool n_stop     = (stf || ovf || (okf && m_tok + actual_used >= limit)) ? true : m_stop;
            m_rem = n_rem; m_eval = n_eval; m_if = n_if; m_tok = n_tok; m_stop = n_stop;

            checked++;
            if (m_rem != cb.budget.remaining ||
                m_eval != cb.budget.evaluations ||
                m_tok != cb.budget.tokens ||
                m_stop != cb.stopped) {
                return jev_law_agree_failf(checked,
                    "speculative budget mismatch: rule=(%llu,%llu,%llu,%d) real=(%llu,%llu,%llu,%d)",
                    (unsigned long long)m_rem, (unsigned long long)m_eval,
                    (unsigned long long)m_tok, (int)m_stop,
                    (unsigned long long)cb.budget.remaining,
                    (unsigned long long)cb.budget.evaluations,
                    (unsigned long long)cb.budget.tokens, (int)cb.stopped);
            }
        }
    }
    return jev_law_agree_ok(checked);
}

/* =========================================================================
 * 6. ID echo
 * ========================================================================= */

typedef enum id_kind {
    ID_STR    = 0,
    ID_NUM    = 1,
    ID_OTHER  = 2,
    ID_ABSENT = 3,
} id_kind_t;

static gdp_fun_builder_t *build_id_echo(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, "id echo");

    gdp_fb_add_choice_param(fb, "kind", 4u);
    gdp_fb_add_param(fb, "length");

    const gdp_e_t *kind   = gdp_e_var(a, "kind");
    const gdp_e_t *length = gdp_e_var(a, "length");
    const gdp_c_t *is_str = gdp_c_eq(a, kind, gdp_e_const(a, ID_STR));
    const gdp_c_t *is_num = gdp_c_eq(a, kind, gdp_e_const(a, ID_NUM));
    const gdp_c_t *is_oth = gdp_c_eq(a, kind, gdp_e_const(a, ID_OTHER));
    const gdp_c_t *is_abs = gdp_c_eq(a, kind, gdp_e_const(a, ID_ABSENT));

    gdp_fb_add_return(fb, "out_echoed", e_bool(a, c_or2(a, is_str, is_num)));
    gdp_fb_add_return(fb, "out_refused",
        e_bool(a, c_or2(a, is_oth,
                        c_and2(a, is_str, gdp_c_gt(a, length, gdp_e_const(a, sloppy ? 129u : 128u))))));

    const gdp_e_t *echoed  = gdp_e_var(a, "out_echoed");
    const gdp_e_t *refused = gdp_e_var(a, "out_refused");

    if (!sloppy) {
        gdp_fb_add_law(fb, "a string or number id is echoed verbatim",
                       gdp_c_implies(a, c_or2(a, is_str, is_num), c_is_true(a, echoed)));
        gdp_fb_add_law(fb, "any other id, or none, is answered as null",
                       gdp_c_implies(a, c_or2(a, is_oth, is_abs), c_is_false(a, echoed)));
    }
    gdp_fb_add_law(fb, "an id of more than 128 characters is refused",
                   gdp_c_implies(a, c_and2(a, is_str, gdp_c_gt(a, length, gdp_e_const(a, 128u))),
                                 c_is_true(a, refused)));
    if (!sloppy) {
        gdp_fb_add_law(fb, "an id of at most 128 characters is never refused for its id",
                       gdp_c_implies(a, c_and2(a, is_str, gdp_c_le(a, length, gdp_e_const(a, 128u))),
                                     c_is_false(a, refused)));
    }
    return fb;
}

static jev_json_t *make_id_value(id_kind_t kind, size_t length, size_t variant) {
    switch (kind) {
    case ID_ABSENT:
        return NULL;
    case ID_STR: {
        static const char *const chars[3] = { "x", "\xc3\xa9", "\xf0\x9f\x99\x82" };
        const char *ch = chars[variant % 3u];
        size_t clen = strlen(ch);
        jev_buf_t b;
        jev_buf_init_cap(&b, clen * length);
        for (size_t i = 0u; i < length; i++) jev_buf_append(&b, ch, clen);
        jev_json_t *v = jev_json_str(jev_buf_cstr(&b), b.len);
        jev_buf_free(&b);
        return v;
    }
    case ID_NUM: {
        static const char *const lexs[4] = { "0", "-3", "1.5", "1000" };
        if (variant == 3u) {
            char buf[32];
            snprintf(buf, sizeof(buf), "%zu", length);
            return jev_json_num_c(buf);
        }
        return jev_json_num_c(lexs[variant % 4u]);
    }
    case ID_OTHER:
        switch (variant % 4u) {
        case 0u: return jev_json_null();
        case 1u: return jev_json_bool(true);
        case 2u: return jev_json_arr();
        default: {
            jev_json_t *o = jev_json_obj();
            jev_json_obj_push_c(o, "a", jev_json_num_c("1"));
            return o;
        }
        }
    }
    return NULL;
}

static jev_law_agreement_t id_held(void) {
    static const id_kind_t kinds[4] = { ID_STR, ID_NUM, ID_OTHER, ID_ABSENT };
    size_t checked = 0u;

    for (size_t ki = 0u; ki < 4u; ki++) {
        id_kind_t kind = kinds[ki];
        for (size_t length = 0u; length <= 140u; length++) {
            for (size_t variant = 0u; variant < 4u; variant++) {
                jev_json_t *id = make_id_value(kind, length, variant);
                jev_json_t *val = jev_json_obj();
                if (id) jev_json_obj_push_c(val, "id", id);
                jev_json_obj_push_c(val, "op", jev_json_str_c("capabilities"));

                bool want_echoed  = (kind == ID_STR || kind == ID_NUM);
                bool want_refused = (kind == ID_OTHER) || (kind == ID_STR && length > 128u);

                jev_json_t *echo = jev_serve_id(val);
                bool echoed = (id != NULL) && (echo != NULL) && (echo->kind != JEV_JSON_NULL);
                jev_json_free(echo);

                jev_serve_op_t op;
                memset(&op, 0, sizeof(op));
                jev_err_t err;
                jev_err_init(&err);
                bool refused = !jev_serve_request(val, &op, &err);
                if (!refused) jev_serve_op_free(&op);
                jev_err_free(&err);
                jev_json_free(val);

                if (echoed != want_echoed || refused != want_refused) {
                    return jev_law_agree_failf(checked, "kind=%d id of %zu: echoed=%d refused=%d",
                                               (int)kind, length, (int)echoed, (int)refused);
                }
                checked++;
            }
        }
    }
    return jev_law_agree_exhaustive(checked);
}

/* =========================================================================
 * 7. Argv bounds
 * ========================================================================= */

static gdp_fun_builder_t *build_argv_bounds(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, "argv bounds");

    gdp_fb_add_param(fb, "count");
    gdp_fb_add_bool_param(fb, "empty");

    const gdp_e_t *count = gdp_e_var(a, "count");
    const gdp_e_t *empty = gdp_e_var(a, "empty");
    const gdp_e_t *zero  = gdp_e_const(a, 0u);
    const gdp_e_t *one   = gdp_e_const(a, 1u);
    const gdp_e_t *max_n = gdp_e_const(a, sloppy ? 58u : 57u);

    gdp_fb_add_return(fb, "out_accepted",
        e_bool(a, c_and3(a, gdp_c_ge(a, count, one), gdp_c_le(a, count, max_n),
                         c_is_false(a, empty))));
    const gdp_e_t *acc = gdp_e_var(a, "out_accepted");

    if (!sloppy) {
        gdp_fb_add_law(fb, "a command with no argv is refused",
                       gdp_c_implies(a, gdp_c_eq(a, count, zero), c_is_false(a, acc)));
    }
    gdp_fb_add_law(fb,
        "more than 57 entries are refused (64 per child, less the CLI prefix)",
        gdp_c_implies(a, gdp_c_gt(a, count, gdp_e_const(a, 57u)), c_is_false(a, acc)));
    if (!sloppy) {
        gdp_fb_add_law(fb, "an empty command name is refused",
                       gdp_c_implies(a, c_is_true(a, empty), c_is_false(a, acc)));
        gdp_fb_add_law(fb, "1..57 entries naming a command are accepted",
                       gdp_c_implies(a, c_and3(a, gdp_c_ge(a, count, one),
                                               gdp_c_le(a, count, gdp_e_const(a, 57u)),
                                               c_is_false(a, empty)),
                                     c_is_true(a, acc)));
    }
    return fb;
}

static jev_law_agreement_t argv_held(void) {
    size_t checked = 0u;
    for (size_t count = 0u; count <= 64u; count++) {
        for (int ei = 0; ei < 2; ei++) {
            bool empty = (ei == 1);
            if (count == 0u && empty) continue;
            bool want = (count >= 1u && count <= 57u && !empty);

            jev_json_t *arr = jev_json_arr();
            for (size_t i = 0u; i < count; i++) {
                jev_json_arr_push(arr, jev_json_str_c((i == 0u && empty) ? "" : "x"));
            }
            jev_json_t *val = jev_json_obj();
            jev_json_obj_push_c(val, "op", jev_json_str_c("exec"));
            jev_json_obj_push_c(val, "argv", arr);

            jev_serve_op_t op;
            memset(&op, 0, sizeof(op));
            jev_err_t err;
            jev_err_init(&err);
            bool got = jev_serve_request(val, &op, &err);
            if (got) jev_serve_op_free(&op);
            jev_err_free(&err);
            jev_json_free(val);

            if (got != want) {
                return jev_law_agree_failf(checked, "argv of %zu (empty first: %d)", count, ei);
            }
            checked++;
        }
    }
    return jev_law_agree_exhaustive(checked);
}

/* =========================================================================
 * 8. Deadline cut
 * ========================================================================= */

static gdp_fun_builder_t *build_deadline_cut(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, "deadline cut");

    gdp_fb_add_param(fb, "requested");
    gdp_fb_add_param(fb, "remaining");

    const gdp_e_t *requested = gdp_e_var(a, "requested");
    const gdp_e_t *remaining = gdp_e_var(a, "remaining");
    const gdp_e_t *zero      = gdp_e_const(a, 0u);
    const gdp_e_t *grace     = gdp_e_const(a, K_GRACE);

    const gdp_e_t *left = sloppy
        ? remaining
        : gdp_e_if(a, gdp_c_gt(a, remaining, grace), gdp_e_sub(a, remaining, grace), zero);
    const gdp_e_t *ms_expr = gdp_e_min(a, requested, left);

    gdp_fb_add_return(fb, "out_ms", ms_expr);
    gdp_fb_add_return(fb, "out_expired", e_bool(a, gdp_c_eq(a, ms_expr, zero)));
    gdp_fb_add_return(fb, "out_timeout", gdp_e_add(a, ms_expr, grace));

    const gdp_e_t *out_ms  = gdp_e_var(a, "out_ms");
    const gdp_e_t *out_exp = gdp_e_var(a, "out_expired");
    const gdp_e_t *out_to  = gdp_e_var(a, "out_timeout");

    gdp_fb_add_law(fb,
        "a child step and its receipt grace fit in what the session has left",
        gdp_c_implies(a, c_is_false(a, out_exp), gdp_c_le(a, out_to, remaining)));
    if (!sloppy) {
        gdp_fb_add_law(fb,
            "a request is never cut while the session has time for it",
            gdp_c_implies(a, gdp_c_le(a, gdp_e_add(a, requested, grace), remaining),
                          gdp_c_eq(a, out_ms, requested)));
        gdp_fb_add_law(fb,
            "with no time left past the grace, no child is started",
            gdp_c_implies(a, c_and2(a, gdp_c_gt(a, requested, zero), gdp_c_le(a, remaining, grace)),
                          c_is_true(a, out_exp)));
    }
    return fb;
}

static jev_law_agreement_t cut_held(void) {
    static const uint64_t values[13] = {
        0u, 1u, 2u, 1000u, 1999u, 2000u, 2001u, 2500u, 3999u, 4000u, 30000u, 3599999u, 3600000u,
    };
    jev_strvec_t argv;
    jev_strvec_init(&argv);
    jev_strvec_push(&argv, "x");

    size_t checked = 0u;
    for (size_t i = 0u; i < 13u; i++) {
        uint64_t requested = values[i];
        if (requested == 0u) continue;
        for (size_t j = 0u; j < 13u; j++) {
            uint64_t remaining = values[j];
            uint64_t left = (remaining > K_GRACE) ? (remaining - K_GRACE) : 0u;
            uint64_t want_ms = (requested < left) ? requested : left;
            bool want_expired = (want_ms == 0u);
            uint64_t want_timeout = want_ms + K_GRACE;

            uint64_t ms = jev_serve_inner(true, requested, 30000u, remaining);
            jev_serve_call_t call;
            memset(&call, 0, sizeof(call));
            jev_err_t err;
            jev_err_init(&err);
            bool ok = jev_serve_timed(&argv, "", 0u, ms, false, &call, &err);
            bool expired = !ok;
            uint64_t timeout = ok ? call.timeout : (ms + JEV_SERVE_GRACE);
            if (ok) jev_serve_call_free(&call);
            jev_err_free(&err);

            if (ms != want_ms || expired != want_expired || timeout != want_timeout) {
                jev_strvec_free(&argv);
                return jev_law_agree_failf(checked, "inner(%llu, %llu)",
                    (unsigned long long)requested, (unsigned long long)remaining);
            }
            checked++;
        }
    }
    jev_strvec_free(&argv);
    return jev_law_agree_exhaustive(checked);
}

/* =========================================================================
 * 9. Control step
 * ========================================================================= */

static gdp_fun_builder_t *build_control_step(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, "control step");

    gdp_fb_add_param(fb, "remaining");
    const gdp_e_t *remaining = gdp_e_var(a, "remaining");
    const gdp_e_t *cap       = gdp_e_const(a, 15000u);

    gdp_fb_add_return(fb, "out_expired", e_bool(a, gdp_c_le(a, remaining, gdp_e_const(a, K_GRACE))));
    gdp_fb_add_return(fb, "out_timeout", sloppy ? remaining : gdp_e_min(a, remaining, cap));

    const gdp_e_t *to = gdp_e_var(a, "out_timeout");
    gdp_fb_add_law(fb,
        "status, events, stop, list and a start handshake wait at most 15 s",
        gdp_c_le(a, to, cap));
    if (!sloppy) {
        gdp_fb_add_law(fb, "and never past the session", gdp_c_le(a, to, remaining));
    }
    return fb;
}

static jev_law_agreement_t control_held(void) {
    static const uint64_t vals[9] = {
        0u, 1u, 1999u, 2000u, 2001u, 14999u, 15000u, 15001u, 3600000u,
    };
    jev_strvec_t argv;
    jev_strvec_init(&argv);
    jev_strvec_push(&argv, "x");

    size_t checked = 0u;
    for (size_t i = 0u; i < 9u; i++) {
        uint64_t remaining = vals[i];
        bool want_expired = remaining <= K_GRACE;
        uint64_t want_timeout = (remaining < 15000u) ? remaining : 15000u;

        jev_serve_call_t call;
        memset(&call, 0, sizeof(call));
        jev_err_t err;
        jev_err_init(&err);
        bool ok = jev_serve_control(&argv, remaining, false, &call, &err);
        bool bad = ok ? (want_expired || call.timeout != want_timeout) : !want_expired;
        if (ok) jev_serve_call_free(&call);
        jev_err_free(&err);
        if (bad) {
            jev_strvec_free(&argv);
            return jev_law_agree_failf(checked, "control(%llu)", (unsigned long long)remaining);
        }
        checked++;
    }
    jev_strvec_free(&argv);
    return jev_law_agree_exhaustive(checked);
}

/* =========================================================================
 * 10. Session child lifetime
 * ========================================================================= */

static gdp_fun_builder_t *build_child_lifetime(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, "session child lifetime");

    gdp_fb_add_bool_param(fb, "given");
    gdp_fb_add_param(fb, "requested");
    gdp_fb_add_param(fb, "left");

    const gdp_e_t *given     = gdp_e_var(a, "given");
    const gdp_e_t *requested = gdp_e_var(a, "requested");
    const gdp_e_t *left      = gdp_e_var(a, "left");

    gdp_fb_add_return(fb, "out_lifetime",
        gdp_e_if(a, c_is_true(a, given),
                 sloppy ? requested : gdp_e_min(a, requested, left),
                 left));

    const gdp_e_t *lt = gdp_e_var(a, "out_lifetime");
    gdp_fb_add_law(fb,
        "a session child never outlives its connection less the receipt grace",
        gdp_c_le(a, lt, left));
    if (!sloppy) {
        gdp_fb_add_law(fb,
            "a child without its own timeoutMs lives for the rest of the connection",
            gdp_c_implies(a, c_is_false(a, given), gdp_c_eq(a, lt, left)));
    }
    return fb;
}

static jev_law_agreement_t lifetime_held(void) {
    static const uint64_t reqs[4]  = { 1u, 300u, 5000u, 86400000u };
    static const uint64_t lefts[5] = { 1u, 299u, 300u, 50000u, 86398000u };
    size_t checked = 0u;
    for (int g = 0; g < 2; g++) {
        bool given = (g == 1);
        for (size_t i = 0u; i < 4u; i++) {
            for (size_t j = 0u; j < 5u; j++) {
                uint64_t requested = reqs[i];
                uint64_t left = lefts[j];
                uint64_t want = given ? ((requested < left) ? requested : left) : left;
                uint64_t got = jev_serve_child_lifetime(given, requested, left);
                if (got != want) {
                    return jev_law_agree_failf(checked, "child_lifetime(%d, %llu, %llu)",
                        g, (unsigned long long)requested, (unsigned long long)left);
                }
                checked++;
            }
        }
    }
    return jev_law_agree_exhaustive(checked);
}

/* =========================================================================
 * Suite registration
 * ========================================================================= */

void jev_laws_register_serve(gdp_arena_t *arena, jev_law_entries_t *out) {
    /* 1. serve hub */
    {
        hub_bugs_t clean = {0};
        hub_bugs_t b0 = { .twice = true };
        hub_bugs_t b1 = { .over_children = true };
        hub_bugs_t b2 = { .over_pending = true };
        hub_bugs_t b3 = { .early = true };
        hub_bugs_t b4 = { .late = true };
        hub_bugs_t b5 = { .reap_twice = true };
        hub_bugs_t b6 = { .orphan = true };

        jev_law_broken_t *broken = (jev_law_broken_t *)gdp_arena_calloc(arena, 7u, sizeof(*broken));
        broken[0] = (jev_law_broken_t){
            .what = "a hub that writes an answer with no open request",
            .rule = build_hub_rule(arena, b0), .is_decision = false, .has_steps = true,
        };
        broken[1] = (jev_law_broken_t){
            .what = "a hub that spawns a 17th child",
            .rule = build_hub_rule(arena, b1), .is_decision = false, .has_steps = true,
        };
        broken[2] = (jev_law_broken_t){
            .what = "a hub that queues a 65th write",
            .rule = build_hub_rule(arena, b2), .is_decision = false, .has_steps = true,
        };
        broken[3] = (jev_law_broken_t){
            .what = "a hub that exits with a request in flight",
            .rule = build_hub_rule(arena, b3), .is_decision = false, .has_steps = true,
        };
        broken[4] = (jev_law_broken_t){
            .what = "a hub that accepts lines after its ending",
            .rule = build_hub_rule(arena, b4), .is_decision = false, .has_steps = true,
        };
        broken[5] = (jev_law_broken_t){
            .what = "a hub that reaps a group twice",
            .rule = build_hub_rule(arena, b5), .is_decision = false, .has_steps = true,
        };
        broken[6] = (jev_law_broken_t){
            .what = "a hub that lets a child go with its group unreaped (and concludes over it)",
            .rule = build_hub_rule(arena, b6), .is_decision = false, .has_steps = true,
        };

        jev_law_held_t *held_arr = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*held_arr));
        held_arr[0] = (jev_law_held_t){
            .against = "jev_core::serve::Hub (accept, answer, starting, spawned, reaped, finished, exited, queue, fed, end, conclude) over 120-event runs, some pressing on the bounds",
            .run = hub_held, .exhaustive = false,
        };

        jev_law_entries_push(out, (jev_law_entry_t){
            .area = "serve",
            .name = "serve hub",
            .rule = build_hub_rule(arena, clean),
            .fun = NULL,
            .broken = broken, .n_broken = 7u,
            .held = held_arr, .n_held = 1u,
            .is_decision = false, .has_steps = true,
        });
    }

    /* 2. serve jev client */
    {
        jev_law_broken_t *broken = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*broken));
        broken[0] = (jev_law_broken_t){
            .what = "a session that lets a second evaluation take the client",
            .rule = build_serve_jev_client(arena, true), .is_decision = false, .has_steps = false,
        };
        jev_law_held_t *held_arr = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*held_arr));
        held_arr[0] = (jev_law_held_t){
            .against = "the real Rust JevSession (each evaluation handed the client the last returned)",
            .run = jev_held, .exhaustive = false,
        };
        jev_law_entries_push(out, (jev_law_entry_t){
            .area = "serve",
            .name = "serve jev client",
            .rule = build_serve_jev_client(arena, false),
            .fun = NULL,
            .broken = broken, .n_broken = 1u,
            .held = held_arr, .n_held = 1u,
            .is_decision = false, .has_steps = true,
        });
    }

    /* 3. decision concurrency bounds */
    {
        jev_law_broken_t *broken = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*broken));
        broken[0] = (jev_law_broken_t){
            .what = "a decision concurrency of 33 accepted",
            .fun = build_concurrency_bounds(arena, true), .is_decision = true,
        };
        jev_law_held_t *held_arr = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*held_arr));
        held_arr[0] = (jev_law_held_t){
            .against = "Cli.decision_concurrency_checked on 0..40 and malformed strings",
            .run = concurrency_bounds_held, .exhaustive = true,
        };
        jev_law_entries_push(out, (jev_law_entry_t){
            .area = "serve",
            .name = "decision concurrency bounds",
            .rule = NULL,
            .fun = build_concurrency_bounds(arena, false),
            .broken = broken, .n_broken = 1u,
            .held = held_arr, .n_held = 1u,
            .is_decision = true, .has_steps = false,
        });
    }

    /* 4. concurrent decision session */
    {
        jev_law_broken_t *broken = (jev_law_broken_t *)gdp_arena_calloc(arena, 3u, sizeof(*broken));
        broken[0] = (jev_law_broken_t){
            .what = "a concurrent session that ignores the slot bound",
            .rule = build_concurrent_decision(arena, 1), .is_decision = false, .has_steps = false,
        };
        broken[1] = (jev_law_broken_t){
            .what = "a concurrent session that dispatches without reserving a call",
            .rule = build_concurrent_decision(arena, 2), .is_decision = false, .has_steps = false,
        };
        broken[2] = (jev_law_broken_t){
            .what = "a concurrent session that ignores token or unknown-usage exhaustion",
            .rule = build_concurrent_decision(arena, 3), .is_decision = false, .has_steps = true,
        };
        jev_law_held_t *held_arr = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*held_arr));
        held_arr[0] = (jev_law_held_t){
            .against = "jev_core::jev_core::ConcurrentBudget over 500 randomized concurrent schedules",
            .run = concurrent_decision_held, .exhaustive = false,
        };
        jev_law_entries_push(out, (jev_law_entry_t){
            .area = "serve",
            .name = "concurrent decision session",
            .rule = build_concurrent_decision(arena, 0),
            .fun = NULL,
            .broken = broken, .n_broken = 3u,
            .held = held_arr, .n_held = 1u,
            .is_decision = false, .has_steps = true,
        });
    }

    /* 5. speculative and cancelled decision budget */
    {
        jev_law_broken_t *broken = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*broken));
        broken[0] = (jev_law_broken_t){
            .what = "a session that refunds a dispatched speculative evaluation",
            .rule = build_speculative_budget(arena, true), .is_decision = false, .has_steps = false,
        };
        jev_law_held_t *held_arr = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*held_arr));
        held_arr[0] = (jev_law_held_t){
            .against = "jev_core::jev_core::ConcurrentBudget::account_decision_speculative over 300 schedules",
            .run = speculative_cancel_held, .exhaustive = false,
        };
        jev_law_entries_push(out, (jev_law_entry_t){
            .area = "serve",
            .name = "speculative and cancelled decision budget",
            .rule = build_speculative_budget(arena, false),
            .fun = NULL,
            .broken = broken, .n_broken = 1u,
            .held = held_arr, .n_held = 1u,
            .is_decision = false, .has_steps = true,
        });
    }

    /* 6. id echo */
    {
        jev_law_broken_t *broken = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*broken));
        broken[0] = (jev_law_broken_t){
            .what = "a 129-character id accepted",
            .fun = build_id_echo(arena, true), .is_decision = true,
        };
        jev_law_held_t *held_arr = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*held_arr));
        held_arr[0] = (jev_law_held_t){
            .against = "Core.id and Core.request on every id kind and length 0..140",
            .run = id_held, .exhaustive = true,
        };
        jev_law_entries_push(out, (jev_law_entry_t){
            .area = "serve",
            .name = "id echo",
            .rule = NULL,
            .fun = build_id_echo(arena, false),
            .broken = broken, .n_broken = 1u,
            .held = held_arr, .n_held = 1u,
            .is_decision = true, .has_steps = false,
        });
    }

    /* 7. argv bounds */
    {
        jev_law_broken_t *broken = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*broken));
        broken[0] = (jev_law_broken_t){
            .what = "a 58-entry argv accepted",
            .fun = build_argv_bounds(arena, true), .is_decision = true,
        };
        jev_law_held_t *held_arr = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*held_arr));
        held_arr[0] = (jev_law_held_t){
            .against = "Core.request on argv of 0..64 entries",
            .run = argv_held, .exhaustive = true,
        };
        jev_law_entries_push(out, (jev_law_entry_t){
            .area = "serve",
            .name = "argv bounds",
            .rule = NULL,
            .fun = build_argv_bounds(arena, false),
            .broken = broken, .n_broken = 1u,
            .held = held_arr, .n_held = 1u,
            .is_decision = true, .has_steps = false,
        });
    }

    /* 8. deadline cut */
    {
        jev_law_broken_t *broken = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*broken));
        broken[0] = (jev_law_broken_t){
            .what = "a cut that forgets the receipt grace",
            .fun = build_deadline_cut(arena, true), .is_decision = true,
        };
        jev_law_held_t *held_arr = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*held_arr));
        held_arr[0] = (jev_law_held_t){
            .against = "Core.inner and Core.timed",
            .run = cut_held, .exhaustive = true,
        };
        jev_law_entries_push(out, (jev_law_entry_t){
            .area = "serve",
            .name = "deadline cut",
            .rule = NULL,
            .fun = build_deadline_cut(arena, false),
            .broken = broken, .n_broken = 1u,
            .held = held_arr, .n_held = 1u,
            .is_decision = true, .has_steps = false,
        });
    }

    /* 9. control step */
    {
        jev_law_broken_t *broken = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*broken));
        broken[0] = (jev_law_broken_t){
            .what = "a control step with no 15 s bound",
            .fun = build_control_step(arena, true), .is_decision = true,
        };
        jev_law_held_t *held_arr = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*held_arr));
        held_arr[0] = (jev_law_held_t){
            .against = "Core.control",
            .run = control_held, .exhaustive = true,
        };
        jev_law_entries_push(out, (jev_law_entry_t){
            .area = "serve",
            .name = "control step",
            .rule = NULL,
            .fun = build_control_step(arena, false),
            .broken = broken, .n_broken = 1u,
            .held = held_arr, .n_held = 1u,
            .is_decision = true, .has_steps = false,
        });
    }

    /* 10. session child lifetime */
    {
        jev_law_broken_t *broken = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*broken));
        broken[0] = (jev_law_broken_t){
            .what = "a session child that keeps its own timeoutMs past the connection",
            .fun = build_child_lifetime(arena, true), .is_decision = true,
        };
        jev_law_held_t *held_arr = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*held_arr));
        held_arr[0] = (jev_law_held_t){
            .against = "Core.childLifetime",
            .run = lifetime_held, .exhaustive = true,
        };
        jev_law_entries_push(out, (jev_law_entry_t){
            .area = "serve",
            .name = "session child lifetime",
            .rule = NULL,
            .fun = build_child_lifetime(arena, false),
            .broken = broken, .n_broken = 1u,
            .held = held_arr, .n_held = 1u,
            .is_decision = true, .has_steps = false,
        });
    }
}
