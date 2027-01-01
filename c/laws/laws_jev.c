/*
 * The Jev client (`c/core/{jev_client,jev_core,jev_http}.c`):
 * its one budget, its cached credential, the order of its checks (validation
 * before credentials, a reservation before dispatch, a deadline before
 * dispatch), complete answer validation and no retries; and the budget's
 * small decisions (`reserve`, `account`, `settle`, `after`) and HTTPS rules.
 *
 * 1:1 C23 port of `crates/jev-laws/src/jev.rs`.
 */

#include "kit.h"
#include "jev_jev_core.h"
#include "jev_codec.h"
#include "jev_text.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const K_KEY = "SYNTHETIC_NOT_A_SECRET";

static inline const gdp_c_t *c_and2(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y) {
    const gdp_c_t *xs[2] = { x, y };
    return gdp_c_and(a, xs, 2u);
}

static inline const gdp_c_t *c_and3(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y,
                                    const gdp_c_t *z) {
    const gdp_c_t *xs[3] = { x, y, z };
    return gdp_c_and(a, xs, 3u);
}

static inline const gdp_c_t *c_or2(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y) {
    const gdp_c_t *xs[2] = { x, y };
    return gdp_c_or(a, xs, 2u);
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
 * 1. Jev client rule
 * ========================================================================= */

typedef enum client_op {
    CLIENT_OP_INVALID = 0,
    CLIENT_OP_SEND    = 1,
} client_op_t;

typedef enum reply_kind {
    REPLY_OK   = 0,
    REPLY_HTTP = 1,
    REPLY_BAD  = 2,
} reply_kind_t;

typedef struct client_bugs {
    bool refund;
    bool retry;
    bool ignore_tokens;
    bool cred_first;
    bool spend_late;
    bool refetch;
    bool accept_bad;
} client_bugs_t;

static gdp_rule_builder_t *build_jev_client_rule(gdp_arena_t *a) {
    gdp_rule_builder_t *rb = (gdp_rule_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*rb));
    gdp_rb_init(rb, a, "jev client");

    gdp_rb_add_param(rb, "calls");
    gdp_rb_add_param(rb, "limit");

    gdp_rb_add_choice_input(rb, "op", 2u);
    gdp_rb_add_bool_input(rb, "cred");
    gdp_rb_add_bool_input(rb, "late");
    gdp_rb_add_choice_input(rb, "reply", 3u);
    gdp_rb_add_input(rb, "input");
    gdp_rb_add_input(rb, "output");

    const gdp_e_t *calls       = gdp_e_var(a, "calls");
    const gdp_e_t *limit       = gdp_e_var(a, "limit");
    const gdp_e_t *op          = gdp_e_var(a, "op");
    const gdp_e_t *cred        = gdp_e_var(a, "cred");
    const gdp_e_t *late        = gdp_e_var(a, "late");
    const gdp_e_t *reply       = gdp_e_var(a, "reply");
    const gdp_e_t *input       = gdp_e_var(a, "input");
    const gdp_e_t *output      = gdp_e_var(a, "output");

    const gdp_e_t *remaining   = gdp_e_var(a, "remaining");
    const gdp_e_t *evaluations = gdp_e_var(a, "evaluations");
    const gdp_e_t *tokens      = gdp_e_var(a, "tokens");
    const gdp_e_t *cached      = gdp_e_var(a, "cached");
    const gdp_e_t *runs        = gdp_e_var(a, "runs");
    const gdp_e_t *sent        = gdp_e_var(a, "sent");
    const gdp_e_t *accepted    = gdp_e_var(a, "accepted");

    const gdp_e_t *zero        = gdp_e_const(a, 0u);
    const gdp_e_t *one         = gdp_e_const(a, 1u);

    const gdp_c_t *is_send     = gdp_c_eq(a, op, one);
    const gdp_c_t *is_invalid  = gdp_c_eq(a, op, zero);
    const gdp_c_t *is_cred     = c_is_true(a, cred);
    const gdp_c_t *is_late     = c_is_true(a, late);
    const gdp_c_t *is_cached   = c_is_true(a, cached);
    const gdp_c_t *reply_ok    = gdp_c_eq(a, reply, zero);
    const gdp_c_t *reply_http  = gdp_c_eq(a, reply, one);
    const gdp_c_t *reply_bad   = gdp_c_eq(a, reply, gdp_e_const(a, 2u));

    const gdp_c_t *can_res     = c_and3(a, is_send, gdp_c_gt(a, remaining, zero), gdp_c_lt(a, tokens, limit));
    const gdp_c_t *has_key     = c_or2(a, is_cached, is_cred);
    const gdp_c_t *go_cond     = c_and3(a, can_res, has_key, gdp_c_not(a, is_late));
    const gdp_c_t *over_cond   = c_or2(a, gdp_c_gt(a, input, limit), gdp_c_gt(a, output, limit));
    const gdp_c_t *ans_cond    = c_and2(a, go_cond, reply_ok);

    gdp_rb_add_flag(rb, "reserved", can_res);
    gdp_rb_add_flag(rb, "resolving", can_res);
    gdp_rb_add_flag(rb, "keyed", has_key);
    gdp_rb_add_flag(rb, "go", go_cond);
    gdp_rb_add_flag(rb, "over", over_cond);
    gdp_rb_add_flag(rb, "answered", ans_cond);

    const gdp_c_t *f_resolving = gdp_c_flag(a, "resolving");
    const gdp_c_t *f_keyed     = gdp_c_flag(a, "keyed");
    const gdp_c_t *f_go        = gdp_c_flag(a, "go");
    const gdp_c_t *f_over      = gdp_c_flag(a, "over");
    const gdp_c_t *f_answered  = gdp_c_flag(a, "answered");

    const gdp_c_t *ans_over    = c_and2(a, f_answered, f_over);
    const gdp_c_t *ans_ok      = c_and2(a, f_answered, gdp_c_not(a, f_over));
    const gdp_e_t *io_sum      = gdp_e_add(a, input, output);
    const gdp_e_t *tok_plus_io = gdp_e_add(a, tokens, io_sum);

    gdp_rb_add_state(rb, "remaining", calls,
        gdp_e_if(a, ans_over, zero, gdp_e_sub(a, remaining, gdp_e_if(a, f_go, one, zero))));
    gdp_rb_add_state(rb, "evaluations", zero,
        gdp_e_add(a, evaluations, gdp_e_if(a, f_go, one, zero)));
    gdp_rb_add_state(rb, "tokens", zero,
        gdp_e_if(a, ans_over, gdp_e_add(a, limit, one),
                 gdp_e_add(a, tokens, gdp_e_if(a, ans_ok, io_sum, zero))));
    gdp_rb_add_state(rb, "cached", zero,
        gdp_e_if(a, f_resolving, e_bool(a, f_keyed), cached));
    gdp_rb_add_state(rb, "runs", zero,
        gdp_e_add(a, runs, gdp_e_if(a, c_and2(a, f_resolving, gdp_c_not(a, is_cached)), one, zero)));
    gdp_rb_add_state(rb, "sent", zero,
        gdp_e_add(a, sent, gdp_e_if(a, f_go, one, zero)));
    gdp_rb_add_state(rb, "accepted", zero,
        gdp_e_add(a, accepted,
                  gdp_e_if(a, c_and2(a, ans_ok, gdp_c_le(a, tok_plus_io, limit)), one, zero)));

    /* Invariant laws */
    gdp_rb_add_law(rb, "one budget: requests sent never pass the calls given",
                   gdp_c_le(a, sent, calls));
    gdp_rb_add_law(rb, "a request sent is an evaluation counted: no retries",
                   gdp_c_eq(a, sent, evaluations));
    gdp_rb_add_law(rb, "calls left and calls spent never pass the calls given",
                   gdp_c_le(a, gdp_e_add(a, remaining, evaluations), calls));

    /* Step laws */
    const gdp_e_t *after_sent = gdp_e_next(a, sent);
    const gdp_e_t *after_runs = gdp_e_next(a, runs);
    const gdp_e_t *after_rem  = gdp_e_next(a, remaining);
    const gdp_e_t *after_acc  = gdp_e_next(a, accepted);
    const gdp_e_t *after_tok  = gdp_e_next(a, tokens);

    gdp_rb_add_step_law(rb,
        "reservation before dispatch: a request goes out only with a call and tokens left",
        gdp_c_implies(a, gdp_c_gt(a, after_sent, sent),
                      c_and2(a, gdp_c_gt(a, remaining, zero), gdp_c_lt(a, tokens, limit))));
    gdp_rb_add_step_law_when(rb,
        "validation before credentials: an invalid request runs no command and sends nothing",
        is_invalid,
        c_and3(a, gdp_c_eq(a, after_runs, runs), gdp_c_eq(a, after_sent, sent),
               gdp_c_eq(a, after_rem, remaining)),
        1u);
    gdp_rb_add_step_law_when(rb,
        "a budget spent never resolves a credential",
        c_or2(a, gdp_c_eq(a, remaining, zero), gdp_c_ge(a, tokens, limit)),
        gdp_c_eq(a, after_runs, runs),
        1u);
    gdp_rb_add_step_law_when(rb,
        "a cached credential is never fetched again",
        is_cached,
        gdp_c_eq(a, after_runs, runs),
        1u);
    gdp_rb_add_step_law_when(rb,
        "a deadline passed before dispatch sends nothing and spends nothing",
        is_late,
        c_and2(a, gdp_c_eq(a, after_sent, sent), gdp_c_eq(a, after_rem, remaining)),
        1u);
    gdp_rb_add_step_law_when(rb,
        "a failed dispatch spends its call: nothing refunds one",
        c_and2(a, f_go, reply_http),
        gdp_c_eq(a, gdp_e_add(a, after_rem, one), remaining),
        1u);
    gdp_rb_add_step_law_when(rb,
        "a reply that fails validation is never accepted",
        reply_bad,
        gdp_c_eq(a, after_acc, accepted),
        1u);
    gdp_rb_add_step_law_when(rb,
        "an overshoot disables every later call",
        ans_over,
        c_and2(a, gdp_c_eq(a, after_rem, zero), gdp_c_gt(a, after_tok, limit)),
        1u);
    gdp_rb_add_step_law(rb,
        "reported tokens never go down",
        gdp_c_ge(a, after_tok, tokens));

    return rb;
}

static gdp_rule_builder_t *build_broken_jev_client(gdp_arena_t *a, client_bugs_t bug,
                                                   int pick_law, int pick_step) {
    gdp_rule_builder_t *rb = (gdp_rule_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*rb));
    gdp_rb_init(rb, a, "jev client");

    gdp_rb_add_param(rb, "calls");
    gdp_rb_add_param(rb, "limit");
    gdp_rb_add_input(rb, "op");
    gdp_rb_add_input(rb, "cred");
    gdp_rb_add_input(rb, "late");
    gdp_rb_add_input(rb, "reply");
    gdp_rb_add_input(rb, "input");
    gdp_rb_add_input(rb, "output");

    const gdp_e_t *calls       = gdp_e_var(a, "calls");
    const gdp_e_t *limit       = gdp_e_var(a, "limit");
    const gdp_e_t *op          = gdp_e_var(a, "op");
    const gdp_e_t *cred        = gdp_e_var(a, "cred");
    const gdp_e_t *late        = gdp_e_var(a, "late");
    const gdp_e_t *reply       = gdp_e_var(a, "reply");
    const gdp_e_t *input       = gdp_e_var(a, "input");
    const gdp_e_t *output      = gdp_e_var(a, "output");
    const gdp_e_t *zero        = gdp_e_const(a, 0u);
    const gdp_e_t *one         = gdp_e_const(a, 1u);
    const gdp_e_t *two         = gdp_e_const(a, 2u);

    const gdp_c_t *assumes[4] = {
        gdp_c_le(a, op, one),
        gdp_c_le(a, cred, one),
        gdp_c_le(a, late, one),
        gdp_c_le(a, reply, two),
    };
    gdp_rb_set_assume(rb, gdp_c_and(a, assumes, 4u));

    const gdp_e_t *remaining   = gdp_e_var(a, "remaining");
    const gdp_e_t *evaluations = gdp_e_var(a, "evaluations");
    const gdp_e_t *tokens      = gdp_e_var(a, "tokens");
    const gdp_e_t *cached      = gdp_e_var(a, "cached");
    const gdp_e_t *runs        = gdp_e_var(a, "runs");
    const gdp_e_t *sent        = gdp_e_var(a, "sent");
    const gdp_e_t *accepted    = gdp_e_var(a, "accepted");

    const gdp_c_t *is_send     = gdp_c_eq(a, op, one);
    const gdp_c_t *is_cred     = gdp_c_eq(a, cred, one);
    const gdp_c_t *is_late     = gdp_c_eq(a, late, one);
    const gdp_c_t *is_cached   = gdp_c_eq(a, cached, one);

    gdp_rb_add_flag(rb, "reserved",
        c_and3(a, is_send, gdp_c_gt(a, remaining, zero),
               bug.ignore_tokens ? gdp_c_gt(a, remaining, zero) : gdp_c_lt(a, tokens, limit)));
    const gdp_c_t *f_reserved  = gdp_c_flag(a, "reserved");

    gdp_rb_add_flag(rb, "resolving", bug.cred_first ? is_send : f_reserved);
    const gdp_c_t *f_resolving = gdp_c_flag(a, "resolving");

    gdp_rb_add_flag(rb, "keyed", c_or2(a, is_cached, is_cred));
    const gdp_c_t *f_keyed     = gdp_c_flag(a, "keyed");

    gdp_rb_add_flag(rb, "go",
        c_and3(a, f_reserved, f_keyed, bug.spend_late ? gdp_c_true(a) : gdp_c_not(a, is_late)));
    const gdp_c_t *f_go        = gdp_c_flag(a, "go");

    gdp_rb_add_flag(rb, "over", c_or2(a, gdp_c_gt(a, input, limit), gdp_c_gt(a, output, limit)));
    const gdp_c_t *f_over      = gdp_c_flag(a, "over");

    gdp_rb_add_flag(rb, "answered",
        c_and2(a, f_go,
               bug.accept_bad ? c_or2(a, gdp_c_eq(a, reply, zero), gdp_c_eq(a, reply, two))
                              : gdp_c_eq(a, reply, zero)));
    const gdp_c_t *f_answered  = gdp_c_flag(a, "answered");

    const gdp_c_t *counted     = c_and2(a, f_answered, gdp_c_not(a, f_over));
    const gdp_e_t *next_tokens = gdp_e_add(a, tokens, gdp_e_if(a, counted, gdp_e_add(a, input, output), zero));
    const gdp_c_t *spend_call  = c_and2(a, f_go, bug.refund ? gdp_c_eq(a, reply, zero) : gdp_c_true(a));

    gdp_rb_add_state(rb, "remaining", calls,
        gdp_e_if(a, c_and2(a, f_answered, f_over), zero,
                 gdp_e_sub(a, remaining, gdp_e_if(a, spend_call, one, zero))));
    gdp_rb_add_state(rb, "evaluations", zero,
        gdp_e_add(a, evaluations, gdp_e_if(a, f_go, one, zero)));
    gdp_rb_add_state(rb, "tokens", zero,
        gdp_e_if(a, c_and2(a, f_answered, f_over), gdp_e_add(a, limit, one), next_tokens));
    gdp_rb_add_state(rb, "cached", zero,
        gdp_e_if(a, f_resolving, gdp_e_if(a, f_keyed, one, zero), cached));
    gdp_rb_add_state(rb, "runs", zero,
        gdp_e_add(a, runs,
                  gdp_e_if(a, c_and2(a, f_resolving,
                                     bug.refetch ? gdp_c_true(a) : gdp_c_not(a, is_cached)),
                           one, zero)));
    gdp_rb_add_state(rb, "sent", zero,
        gdp_e_add(a, sent,
                  gdp_e_if(a, f_go,
                           bug.retry ? gdp_e_if(a, gdp_c_eq(a, reply, one), two, one) : one,
                           zero)));
    gdp_rb_add_state(rb, "accepted", zero,
        gdp_e_add(a, accepted,
                  gdp_e_if(a, c_and2(a, counted, gdp_c_le(a, next_tokens, limit)), one, zero)));

    const char *law_names[3] = {
        "one budget: requests sent never pass the calls given",
        "a request sent is an evaluation counted: no retries",
        "calls left and calls spent never pass the calls given",
    };
    const gdp_c_t *law_conds[3] = {
        gdp_c_le(a, sent, calls),
        gdp_c_eq(a, sent, evaluations),
        gdp_c_le(a, gdp_e_add(a, remaining, evaluations), calls),
    };
    if (pick_law >= 0) {
        gdp_rb_add_law(rb, law_names[pick_law], law_conds[pick_law]);
    } else {
        for (int i = 0; i < 3; i++) gdp_rb_add_law(rb, law_names[i], law_conds[i]);
    }

    const gdp_e_t *after_sent = gdp_e_next(a, sent);
    const gdp_e_t *after_runs = gdp_e_next(a, runs);
    const gdp_e_t *after_rem  = gdp_e_next(a, remaining);
    const gdp_e_t *after_acc  = gdp_e_next(a, accepted);

    if (pick_step == 0) {
        gdp_rb_add_step_law(rb,
            "reservation before dispatch: a request goes out only with a call and tokens left",
            gdp_c_implies(a, gdp_c_gt(a, after_sent, sent),
                          c_and2(a, gdp_c_gt(a, remaining, zero), gdp_c_lt(a, tokens, limit))));
    } else if (pick_step == 1) {
        gdp_rb_add_step_law_when(rb,
            "a budget spent never resolves a credential",
            c_or2(a, gdp_c_eq(a, remaining, zero), gdp_c_ge(a, tokens, limit)),
            gdp_c_eq(a, after_runs, runs),
            1u);
    } else if (pick_step == 2) {
        gdp_rb_add_step_law_when(rb,
            "a cached credential is never fetched again",
            is_cached,
            gdp_c_eq(a, after_runs, runs),
            1u);
    } else if (pick_step == 3) {
        gdp_rb_add_step_law_when(rb,
            "a deadline passed before dispatch sends nothing and spends nothing",
            is_late,
            c_and2(a, gdp_c_eq(a, after_sent, sent), gdp_c_eq(a, after_rem, remaining)),
            1u);
    } else if (pick_step == 4) {
        gdp_rb_add_step_law_when(rb,
            "a failed dispatch spends its call: nothing refunds one",
            c_and2(a, f_go, gdp_c_eq(a, reply, one)),
            gdp_c_eq(a, gdp_e_add(a, after_rem, one), remaining),
            1u);
    } else if (pick_step == 5) {
        gdp_rb_add_step_law_when(rb,
            "a reply that fails validation is never accepted",
            gdp_c_eq(a, reply, two),
            gdp_c_eq(a, after_acc, accepted),
            1u);
    }
    return rb;
}

typedef struct jev_client_model {
    uint64_t calls;
    uint64_t limit;
    uint64_t remaining;
    uint64_t evaluations;
    uint64_t tokens;
    uint64_t runs;
    uint64_t sent;
    uint64_t accepted;
    bool cached;
    uint8_t _pad[7];
} jev_client_model_t;

static void jev_client_model_step(jev_client_model_t *m, client_op_t op, bool cred, bool late,
                                  reply_kind_t reply, uint64_t input, uint64_t output) {
    bool reserved  = (op == CLIENT_OP_SEND) && m->remaining > 0u && m->tokens < m->limit;
    bool resolving = reserved;
    bool keyed     = m->cached || cred;
    bool go        = reserved && keyed && !late;
    bool over      = input > m->limit || output > m->limit;
    bool answered  = go && (reply == REPLY_OK);

    uint64_t next_remaining = (answered && over)
                                  ? 0u
                                  : (m->remaining - (go ? 1u : 0u));
    uint64_t next_evals     = m->evaluations + (go ? 1u : 0u);
    uint64_t next_tokens    = (answered && over)
                                  ? (m->limit + 1u)
                                  : (m->tokens + ((answered && !over) ? (input + output) : 0u));
    bool next_cached        = resolving ? keyed : m->cached;
    uint64_t next_runs      = m->runs + ((resolving && !m->cached) ? 1u : 0u);
    uint64_t next_sent      = m->sent + (go ? 1u : 0u);
    uint64_t next_accepted  = m->accepted +
                              ((answered && !over && m->tokens + input + output <= m->limit) ? 1u : 0u);

    m->remaining   = next_remaining;
    m->evaluations = next_evals;
    m->tokens      = next_tokens;
    m->cached      = next_cached;
    m->runs        = next_runs;
    m->sent        = next_sent;
    m->accepted    = next_accepted;
}

static jev_law_agreement_t client_held(void) {
    static const reply_kind_t replies[4] = { REPLY_OK, REPLY_OK, REPLY_HTTP, REPLY_BAD };
    size_t checked = 0u;

    for (uint32_t t = 0u; t < 500u; t++) {
        jev_law_rng_t r = jev_law_rng_new(1000u + t);
        uint64_t calls = (uint64_t)jev_law_rng_next(&r, 4u);
        uint64_t limit = (jev_law_rng_next(&r, 3u) == 0u) ? 0u : (uint64_t)jev_law_rng_next(&r, 30u);

        jev_client_model_t model = {
            .calls = calls, .limit = limit, .remaining = calls,
            .evaluations = 0u, .tokens = 0u, .runs = 0u,
            .sent = 0u, .accepted = 0u, .cached = false, ._pad = {0},
        };

        jev_client_t client;
        jev_client_init(&client);
        jev_settings_set(&client.settings, "https://example.invalid/", "jev-latest",
                         "[\"cred\"]", 1000u);
        client.budget = jev_budget_make(calls, limit);
        client.key = jev_xstrdup("");

        uint64_t runs = 0u;
        uint64_t sent = 0u;
        uint64_t accepted = 0u;

        for (size_t s = 0u; s < 10u; s++) {
            client_op_t op = (jev_law_rng_next(&r, 5u) == 0u) ? CLIENT_OP_INVALID : CLIENT_OP_SEND;
            bool cred = jev_law_rng_next(&r, 4u) > 0u;
            bool late = jev_law_rng_next(&r, 6u) == 0u;
            reply_kind_t reply = replies[jev_law_rng_next(&r, 4u)];
            uint64_t input = (jev_law_rng_next(&r, 8u) == 0u) ? 40u : (uint64_t)jev_law_rng_next(&r, 8u);
            uint64_t output = (uint64_t)jev_law_rng_next(&r, 8u);

            const char *req_json = (op == CLIENT_OP_INVALID)
                ? "{\"state\":{}}"
                : "{\"state\":{},\"questions\":{\"q\":{\"type\":\"noul\",\"instructions\":\"x\"}}}";

            uint64_t clock = 0u;
            jev_eval_t ev;
            jev_eval_start(&ev, &client, req_json, strlen(req_json));

            while (ev.kind != JEV_EVAL_DONE) {
                if (ev.kind == JEV_EVAL_NEED_START_NOW) {
                    clock += late ? 1000u : 1u;
                    jev_eval_resume_start_now(&ev, clock);
                } else if (ev.kind == JEV_EVAL_NEED_CREDENTIAL) {
                    jev_buf_t key_buf;
                    jev_buf_init(&key_buf);
                    jev_err_t cred_err;
                    jev_err_init(&cred_err);
                    bool cred_ok = false;
                    if (ev.client.key && ev.client.key[0] != '\0') {
                        cred_ok = jev_http_check_credential(ev.client.key, strlen(ev.client.key),
                                                            &key_buf, &cred_err);
                    } else {
                        runs++;
                        if (cred) {
                            const char *raw_k = "SYNTHETIC_NOT_A_SECRET\n";
                            cred_ok = jev_http_check_credential(raw_k, strlen(raw_k),
                                                                &key_buf, &cred_err);
                        } else {
                            cred_ok = jev_http_cred_captured(true, 1, 0u, NULL, 0u,
                                                             &key_buf, &cred_err);
                        }
                    }
                    jev_eval_resume_credential(&ev, cred_ok, jev_buf_cstr(&key_buf),
                                               key_buf.len, &cred_err);
                    jev_buf_free(&key_buf);
                    jev_err_free(&cred_err);
                } else if (ev.kind == JEV_EVAL_NEED_POST_NOW) {
                    clock += late ? 1000u : 1u;
                    jev_eval_resume_post_now(&ev, clock);
                } else if (ev.kind == JEV_EVAL_NEED_POST) {
                    sent++;
                    char resp_buf[256];
                    size_t resp_len = 0u;
                    if (reply == REPLY_OK) {
                        int n = snprintf(resp_buf, sizeof(resp_buf),
                            "{\"model\":\"jev\",\"answers\":{\"q\":{\"type\":\"noul\",\"noul\":0.5}},"
                            "\"usage\":{\"input_tokens\":%llu,\"output_tokens\":%llu}}",
                            (unsigned long long)input, (unsigned long long)output);
                        resp_len = (n > 0) ? (size_t)n : 0u;
                    } else {
                        const char *bad_s = "{\"model\":\"jev\"}";
                        resp_len = strlen(bad_s);
                        memcpy(resp_buf, bad_s, resp_len + 1u);
                    }
                    jev_buf_t raw_buf;
                    jev_buf_init(&raw_buf);
                    jev_err_t post_err;
                    jev_err_init(&post_err);
                    bool post_ok = (reply == REPLY_HTTP)
                        ? jev_http_pooled_status(500u, NULL, 0u, &raw_buf, &post_err)
                        : jev_http_pooled_status(200u, (const uint8_t *)resp_buf, resp_len,
                                                 &raw_buf, &post_err);
                    jev_eval_resume_post(&ev, post_ok, (const uint8_t *)raw_buf.data,
                                         raw_buf.len, &post_err);
                    jev_buf_free(&raw_buf);
                    jev_err_free(&post_err);
                }
            }

            jev_json_t *res_json = NULL;
            jev_err_t res_err;
            jev_err_init(&res_err);
            bool ok = jev_eval_take_done(&ev, &client, &res_json, &res_err);
            jev_eval_free(&ev);
            jev_json_free(res_json);
            jev_err_free(&res_err);
            if (ok) accepted++;

            jev_client_model_step(&model, op, cred, late, reply, input, output);
            checked++;
            bool client_cached = (client.key != NULL && client.key[0] != '\0');
            if (model.remaining != client.budget.remaining ||
                model.evaluations != client.budget.evaluations ||
                model.tokens != client.budget.tokens ||
                model.cached != client_cached ||
                model.runs != runs ||
                model.sent != sent ||
                model.accepted != accepted) {
                jev_client_free(&client);
                return jev_law_agree_fail(checked, "jev client mismatch");
            }
        }
        jev_client_free(&client);
    }
    return jev_law_agree_ok(checked);
}

static jev_law_agreement_t validation_first_held(void) {
    static const char *const bad[6] = {
        "",
        "{",
        "{\"state\":{}}",
        "{\"state\":{},\"questions\":{}}",
        "[]",
        "xxxxxxxxxx",
    };
    size_t checked = 0u;
    for (size_t i = 0u; i < 6u; i++) {
        jev_client_t client;
        jev_client_init(&client);
        jev_settings_set(&client.settings, "https://example.invalid/", "jev-latest",
                         "[\"cred\"]", 1000u);
        client.budget = jev_budget_make(1u, 10u);
        client.key = jev_xstrdup("");

        jev_eval_t ev;
        jev_eval_start(&ev, &client, bad[i], strlen(bad[i]));
        if (ev.kind != JEV_EVAL_DONE) {
            jev_eval_free(&ev);
            jev_client_free(&client);
            return jev_law_agree_failf(checked, "an invalid request (%s) reached an effect", bad[i]);
        }
        if (ev.ok) {
            jev_eval_free(&ev);
            jev_client_free(&client);
            return jev_law_agree_fail(checked, "accepted invalid request");
        }
        jev_eval_free(&ev);
        jev_client_free(&client);
        checked++;
    }
    return jev_law_agree_ok(checked);
}

/* =========================================================================
 * 2. Reserve
 * ========================================================================= */

static gdp_fun_builder_t *build_reserve(gdp_arena_t *a, int broken_kind) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, "reserve");

    gdp_fb_add_param(fb, "remaining");
    gdp_fb_add_param(fb, "evaluations");
    gdp_fb_add_param(fb, "tokens");
    gdp_fb_add_param(fb, "limit");

    const gdp_e_t *remaining   = gdp_e_var(a, "remaining");
    const gdp_e_t *evaluations = gdp_e_var(a, "evaluations");
    const gdp_e_t *tokens      = gdp_e_var(a, "tokens");
    const gdp_e_t *limit       = gdp_e_var(a, "limit");
    const gdp_e_t *zero        = gdp_e_const(a, 0u);
    const gdp_e_t *one         = gdp_e_const(a, 1u);

    const gdp_c_t *ok_cond = (broken_kind == 1)
        ? gdp_c_lt(a, tokens, limit)
        : (broken_kind == 2)
            ? gdp_c_gt(a, remaining, zero)
            : c_and2(a, gdp_c_gt(a, remaining, zero), gdp_c_lt(a, tokens, limit));

    gdp_fb_add_return(fb, "out_ok", e_bool(a, ok_cond));
    if (broken_kind == 0) {
        gdp_fb_add_return(fb, "out_remaining", gdp_e_if(a, ok_cond, gdp_e_sub(a, remaining, one), remaining));
        gdp_fb_add_return(fb, "out_evaluations", gdp_e_if(a, ok_cond, gdp_e_add(a, evaluations, one), evaluations));
        gdp_fb_add_return(fb, "out_tokens", tokens);
    }

    const gdp_e_t *out_ok   = gdp_e_var(a, "out_ok");
    const gdp_e_t *out_rem  = gdp_e_var(a, "out_remaining");
    const gdp_e_t *out_eval = gdp_e_var(a, "out_evaluations");

    if (broken_kind == 0 || broken_kind == 1) {
        gdp_fb_add_law(fb, "exhausted_never_reserves: no call left, no reservation",
                       gdp_c_implies(a, gdp_c_eq(a, remaining, zero), c_is_false(a, out_ok)));
    }
    if (broken_kind == 0 || broken_kind == 2) {
        gdp_fb_add_law(fb, "zero_token_budget_blocks: tokens at the limit, no reservation",
                       gdp_c_implies(a, gdp_c_ge(a, tokens, limit), c_is_false(a, out_ok)));
    }
    if (broken_kind == 0) {
        gdp_fb_add_law(fb,
            "reservation_consumes_one: a reservation takes exactly one call and counts one evaluation",
            gdp_c_implies(a, c_is_true(a, out_ok),
                          c_and2(a, gdp_c_eq(a, gdp_e_add(a, out_rem, one), remaining),
                                 gdp_c_eq(a, out_eval, gdp_e_add(a, evaluations, one)))));
    }
    return fb;
}

static jev_law_agreement_t reserve_held(void) {
    size_t checked = 0u;
    for (uint64_t remaining = 0u; remaining < 5u; remaining++) {
        for (uint64_t evaluations = 0u; evaluations < 4u; evaluations++) {
            for (uint64_t tokens = 0u; tokens < 6u; tokens++) {
                for (uint64_t limit = 0u; limit < 6u; limit++) {
                    bool want_ok = remaining > 0u && tokens < limit;
                    uint64_t want_rem = want_ok ? (remaining - 1u) : remaining;
                    uint64_t want_eval = want_ok ? (evaluations + 1u) : evaluations;

                    jev_budget_t in = {
                        .remaining = remaining, .evaluations = evaluations,
                        .tokens = tokens, .limit = limit,
                    };
                    jev_budget_t got;
                    bool got_ok = jev_budget_reserve(in, &got);
                    bool same = want_ok
                        ? (got_ok && got.remaining == want_rem && got.evaluations == want_eval &&
                           got.tokens == tokens && got.limit == limit)
                        : !got_ok;
                    if (!same) {
                        return jev_law_agree_failf(checked, "reserve(%llu, %llu, %llu, %llu)",
                            (unsigned long long)remaining, (unsigned long long)evaluations,
                            (unsigned long long)tokens, (unsigned long long)limit);
                    }
                    checked++;
                }
            }
        }
    }
    return jev_law_agree_exhaustive(checked);
}

/* =========================================================================
 * 3. Account
 * ========================================================================= */

static gdp_fun_builder_t *build_account(gdp_arena_t *a, bool refund_bug) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, "account");

    gdp_fb_add_param(fb, "remaining");
    gdp_fb_add_param(fb, "tokens");
    gdp_fb_add_param(fb, "reported");

    const gdp_e_t *remaining = gdp_e_var(a, "remaining");
    const gdp_e_t *tokens    = gdp_e_var(a, "tokens");
    const gdp_e_t *reported  = gdp_e_var(a, "reported");
    const gdp_e_t *one       = gdp_e_const(a, 1u);

    gdp_fb_add_return(fb, "out_remaining", refund_bug ? gdp_e_add(a, remaining, one) : remaining);
    gdp_fb_add_return(fb, "out_tokens", gdp_e_add(a, tokens, reported));

    gdp_fb_add_law(fb,
        "accounting_never_refunds_a_call: accounting adds the tokens and leaves the calls",
        c_and2(a, gdp_c_eq(a, gdp_e_var(a, "out_remaining"), remaining),
               gdp_c_eq(a, gdp_e_var(a, "out_tokens"), gdp_e_add(a, tokens, reported))));
    return fb;
}

static jev_law_agreement_t account_held(void) {
    jev_law_rng_t r = jev_law_rng_new(7u);
    for (size_t t = 0u; t < 2000u; t++) {
        jev_budget_t b = {
            .remaining   = (uint64_t)jev_law_rng_next(&r, 10u),
            .evaluations = (uint64_t)jev_law_rng_next(&r, 10u),
            .tokens      = (uint64_t)jev_law_rng_next(&r, 1000u),
            .limit       = (uint64_t)jev_law_rng_next(&r, 1000u),
        };
        uint64_t reported = (uint64_t)jev_law_rng_next(&r, 1000u);
        jev_budget_t got = jev_budget_account(b, reported);
        if (got.remaining != b.remaining ||
            got.tokens != b.tokens + reported ||
            got.evaluations != b.evaluations ||
            got.limit != b.limit) {
            return jev_law_agree_failf(t, "account(%llu, %llu, %llu)",
                (unsigned long long)b.remaining, (unsigned long long)b.tokens,
                (unsigned long long)reported);
        }
    }
    return jev_law_agree_ok(2000u);
}

/* =========================================================================
 * 4. Settle
 * ========================================================================= */

static gdp_fun_builder_t *build_settle(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, "settle");

    gdp_fb_add_choice_param(fb, "state", 6u);
    gdp_fb_add_choice_param(fb, "result", 6u);

    const gdp_e_t *state  = gdp_e_var(a, "state");
    const gdp_e_t *result = gdp_e_var(a, "result");

    const gdp_c_t *is_running   = gdp_c_eq(a, state, gdp_e_const(a, 0u));
    const gdp_c_t *is_completed = gdp_c_eq(a, state, gdp_e_const(a, 1u));
    const gdp_c_t *is_failed    = gdp_c_eq(a, state, gdp_e_const(a, 3u));
    const gdp_c_t *is_cancelled = gdp_c_eq(a, state, gdp_e_const(a, 4u));
    const gdp_c_t *is_timedout  = gdp_c_eq(a, state, gdp_e_const(a, 5u));

    const gdp_c_t *can_settle = sloppy ? c_or2(a, is_running, is_failed) : is_running;
    gdp_fb_add_return(fb, "out_next", gdp_e_if(a, can_settle, result, state));
    const gdp_e_t *next = gdp_e_var(a, "out_next");

    if (!sloppy) {
        gdp_fb_add_law(fb, "cancelled_is_terminal: a cancelled state never changes",
                       gdp_c_implies(a, is_cancelled, gdp_c_eq(a, next, gdp_e_const(a, 4u))));
        gdp_fb_add_law(fb, "completed_is_terminal: a completed state never changes",
                       gdp_c_implies(a, is_completed, gdp_c_eq(a, next, gdp_e_const(a, 1u))));
    }
    gdp_fb_add_law(fb, "failure_is_terminal: a failed state never changes",
                   gdp_c_implies(a, is_failed, gdp_c_eq(a, next, gdp_e_const(a, 3u))));
    if (!sloppy) {
        gdp_fb_add_law(fb, "timeout_is_terminal: a timedOut state never changes",
                       gdp_c_implies(a, is_timedout, gdp_c_eq(a, next, gdp_e_const(a, 5u))));
    }
    return fb;
}

static jev_law_agreement_t settle_held(void) {
    static const jev_state_t states[6] = {
        JEV_STATE_RUNNING, JEV_STATE_COMPLETED, JEV_STATE_ATTENTION,
        JEV_STATE_FAILED, JEV_STATE_CANCELLED, JEV_STATE_TIMED_OUT,
    };
    size_t checked = 0u;
    for (size_t i = 0u; i < 6u; i++) {
        for (size_t j = 0u; j < 6u; j++) {
            jev_state_t want = (states[i] == JEV_STATE_RUNNING) ? states[j] : states[i];
            jev_state_t got = jev_state_settle(states[i], states[j]);
            if (got != want) {
                return jev_law_agree_failf(checked, "settle(%d, %d)", (int)states[i], (int)states[j]);
            }
            checked++;
        }
    }
    return jev_law_agree_exhaustive(checked);
}

/* =========================================================================
 * 5. After receipt
 * ========================================================================= */

static gdp_fun_builder_t *build_after_receipt(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, "after");

    gdp_fb_add_choice_param(fb, "receipt", 4u);
    const gdp_e_t *receipt = gdp_e_var(a, "receipt");
    const gdp_c_t *is_exec = gdp_c_eq(a, receipt, gdp_e_const(a, 0u));
    const gdp_c_t *is_stale = gdp_c_eq(a, receipt, gdp_e_const(a, 1u));
    const gdp_c_t *is_blocked = gdp_c_eq(a, receipt, gdp_e_const(a, 2u));
    const gdp_c_t *is_unknown = gdp_c_eq(a, receipt, gdp_e_const(a, 3u));

    gdp_fb_add_return(fb, "out_verify",
        e_bool(a, sloppy ? c_or2(a, is_exec, is_unknown) : is_exec));
    gdp_fb_add_return(fb, "out_inspect",
        sloppy ? gdp_e_const(a, 0u) : e_bool(a, is_unknown));
    gdp_fb_add_return(fb, "out_reobserve", e_bool(a, is_stale));
    gdp_fb_add_return(fb, "out_escalate", e_bool(a, is_blocked));

    const gdp_e_t *verify  = gdp_e_var(a, "out_verify");
    const gdp_e_t *inspect = gdp_e_var(a, "out_inspect");

    gdp_fb_add_law(fb,
        "unknown_requires_inspection: an unknown receipt asks for inspection, never verification",
        gdp_c_implies(a, is_unknown, c_and2(a, c_is_true(a, inspect), c_is_false(a, verify))));
    if (!sloppy) {
        gdp_fb_add_law(fb,
            "dispatch_requires_verification: an executed receipt asks for verification",
            gdp_c_implies(a, is_exec, c_is_true(a, verify)));
    }
    return fb;
}

static jev_law_agreement_t after_held(void) {
    static const jev_receipt_t receipts[4] = {
        JEV_RECEIPT_EXECUTED, JEV_RECEIPT_STALE, JEV_RECEIPT_BLOCKED, JEV_RECEIPT_UNKNOWN,
    };
    size_t checked = 0u;
    for (size_t i = 0u; i < 4u; i++) {
        jev_receipt_t r = receipts[i];
        bool want_verify    = (r == JEV_RECEIPT_EXECUTED);
        bool want_inspect   = (r == JEV_RECEIPT_UNKNOWN);
        bool want_reobserve = (r == JEV_RECEIPT_STALE);
        bool want_escalate  = (r == JEV_RECEIPT_BLOCKED);
        int count_true = (int)want_verify + (int)want_inspect + (int)want_reobserve + (int)want_escalate;

        jev_next_t got = jev_receipt_after(r);
        bool ok = false;
        switch (got) {
        case JEV_NEXT_VERIFY:    ok = want_verify;    break;
        case JEV_NEXT_INSPECT:   ok = want_inspect;   break;
        case JEV_NEXT_REOBSERVE: ok = want_reobserve; break;
        case JEV_NEXT_ESCALATE:  ok = want_escalate;  break;
        }
        if (!ok || count_true != 1) {
            return jev_law_agree_failf(checked, "after(%d)", (int)r);
        }
        checked++;
    }
    return jev_law_agree_exhaustive(checked);
}

/* =========================================================================
 * 6. HTTPS request
 * ========================================================================= */

static gdp_fun_builder_t *build_https_request(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, "https request");

    gdp_fb_add_bool_param(fb, "https");
    gdp_fb_add_bool_param(fb, "url_visible");
    gdp_fb_add_param(fb, "url_len");
    gdp_fb_add_param(fb, "key_len");
    gdp_fb_add_bool_param(fb, "key_visible");
    gdp_fb_add_bool_param(fb, "object");
    gdp_fb_add_bool_param(fb, "nul");
    gdp_fb_add_param(fb, "body_len");
    gdp_fb_add_param(fb, "timeout");

    const gdp_e_t *https       = gdp_e_var(a, "https");
    const gdp_e_t *url_visible = gdp_e_var(a, "url_visible");
    const gdp_e_t *url_len     = gdp_e_var(a, "url_len");
    const gdp_e_t *key_len     = gdp_e_var(a, "key_len");
    const gdp_e_t *key_visible = gdp_e_var(a, "key_visible");
    const gdp_e_t *object      = gdp_e_var(a, "object");
    const gdp_e_t *nul         = gdp_e_var(a, "nul");
    const gdp_e_t *body_len    = gdp_e_var(a, "body_len");
    const gdp_e_t *timeout     = gdp_e_var(a, "timeout");
    const gdp_e_t *zero        = gdp_e_const(a, 0u);
    const gdp_e_t *one         = gdp_e_const(a, 1u);

    const gdp_c_t *terms[11] = {
        sloppy ? gdp_c_true(a) : c_is_true(a, https),
        c_is_true(a, url_visible),
        gdp_c_le(a, url_len, gdp_e_const(a, 4096u)),
        gdp_c_gt(a, key_len, zero),
        gdp_c_le(a, key_len, gdp_e_const(a, 16384u)),
        c_is_true(a, key_visible),
        c_is_true(a, object),
        c_is_false(a, nul),
        gdp_c_le(a, body_len, gdp_e_const(a, 1048576u)),
        gdp_c_ge(a, timeout, one),
        gdp_c_le(a, timeout, gdp_e_const(a, 3600000u)),
    };
    gdp_fb_add_return(fb, "out_sent", e_bool(a, gdp_c_and(a, terms, 11u)));
    const gdp_e_t *sent = gdp_e_var(a, "out_sent");

    gdp_fb_add_law(fb, "https_only: nothing but an https:// URL is ever sent",
                   gdp_c_implies(a, c_is_false(a, https), c_is_false(a, sent)));
    if (!sloppy) {
        gdp_fb_add_law(fb,
            "rejected_http_has_no_request: an empty or invisible key is never sent",
            gdp_c_implies(a, c_or2(a, gdp_c_eq(a, key_len, zero), c_is_false(a, key_visible)),
                          c_is_false(a, sent)));
        gdp_fb_add_law(fb,
            "a body past 1 MiB, or not a JSON object, is never sent",
            gdp_c_implies(a, c_or2(a, gdp_c_gt(a, body_len, gdp_e_const(a, 1048576u)),
                                   c_is_false(a, object)),
                          c_is_false(a, sent)));
        gdp_fb_add_law(fb,
            "the timeout is 1 ms to an hour",
            gdp_c_implies(a, c_or2(a, gdp_c_eq(a, timeout, zero),
                                   gdp_c_gt(a, timeout, gdp_e_const(a, 3600000u))),
                          c_is_false(a, sent)));
    }
    return fb;
}

static bool bytes_visible(const char *s, size_t len) {
    for (size_t i = 0u; i < len; i++) {
        unsigned char b = (unsigned char)s[i];
        if (b < 33u || b > 126u) return false;
    }
    return true;
}

static char *make_repeated_prefix(const char *prefix, char fill, size_t count, size_t *out_len) {
    size_t plen = strlen(prefix);
    size_t total = plen + count;
    char *s = (char *)jev_xmalloc(total + 1u);
    if (plen > 0u) memcpy(s, prefix, plen);
    if (count > 0u) memset(s + plen, (unsigned char)fill, count);
    s[total] = '\0';
    if (out_len) *out_len = total;
    return s;
}

static jev_law_agreement_t send_held(void) {
    jev_law_rng_t r = jev_law_rng_new(17u);

    size_t url_lens[7];
    char *urls[7];
    urls[0] = jev_xstrdup("https://h/"); url_lens[0] = strlen(urls[0]);
    urls[1] = jev_xstrdup("http://h/");  url_lens[1] = strlen(urls[1]);
    urls[2] = jev_xstrdup("https://h /"); url_lens[2] = strlen(urls[2]);
    urls[3] = make_repeated_prefix("https://", 'h', 4088u, &url_lens[3]);
    urls[4] = make_repeated_prefix("https://", 'h', 4089u, &url_lens[4]);
    urls[5] = jev_xstrdup("https://\xc3\xa9/"); url_lens[5] = strlen(urls[5]);
    urls[6] = jev_xstrdup("HTTPS://h/"); url_lens[6] = strlen(urls[6]);

    size_t key_lens[7];
    char *keys[7];
    keys[0] = jev_xstrdup("");       key_lens[0] = 0u;
    keys[1] = jev_xstrdup("k");      key_lens[1] = 1u;
    keys[2] = jev_xstrdup("a b");    key_lens[2] = 3u;
    keys[3] = jev_xstrdup("x\ny");   key_lens[3] = 3u;
    keys[4] = make_repeated_prefix("", 'k', 16384u, &key_lens[4]);
    keys[5] = make_repeated_prefix("", 'k', 16385u, &key_lens[5]);
    keys[6] = jev_xstrdup(K_KEY);    key_lens[6] = strlen(K_KEY);

    size_t body_lens[6];
    char *bodies[6];
    bodies[0] = jev_xstrdup("{}"); body_lens[0] = 2u;
    bodies[1] = jev_xstrdup("[]"); body_lens[1] = 2u;
    bodies[2] = (char *)jev_xmalloc(4u);
    bodies[2][0] = '{'; bodies[2][1] = '\0'; bodies[2][2] = '}'; bodies[2][3] = '\0';
    body_lens[2] = 3u;
    bodies[3] = make_repeated_prefix("{", ' ', 1048575u, &body_lens[3]);
    bodies[4] = make_repeated_prefix("{", ' ', 1048576u, &body_lens[4]);
    bodies[5] = jev_xstrdup(""); body_lens[5] = 0u;

    static const uint64_t timeouts[5] = { 0u, 1u, 1000u, 3600000u, 3600001u };

    jev_law_agreement_t out = jev_law_agree_ok(3000u);
    for (size_t t = 0u; t < 3000u; t++) {
        size_t ui = jev_law_rng_next(&r, 7u);
        size_t ki = jev_law_rng_next(&r, 7u);
        size_t bi = jev_law_rng_next(&r, 6u);
        uint64_t timeout = timeouts[jev_law_rng_next(&r, 5u)];

        jev_str_t url = jev_str_make(urls[ui], url_lens[ui]);
        jev_str_t key = jev_str_make(keys[ki], key_lens[ki]);
        jev_str_t body = jev_str_make(bodies[bi], body_lens[bi]);

        bool want = jev_str_starts_with(url, "https://")
            && bytes_visible(url.ptr, url.len)
            && url.len <= 4096u
            && key.len > 0u && key.len <= 16384u
            && bytes_visible(key.ptr, key.len)
            && body.len > 0u && body.ptr[0] == '{'
            && memchr(body.ptr, '\0', body.len) == NULL
            && body.len <= 1048576u
            && timeout >= 1u && timeout <= 3600000u;

        jev_http_request_t req = {0};
        jev_err_t err;
        jev_err_init(&err);
        bool got_ok = jev_http_request(url, key, body, timeout, &req, &err);
        if (got_ok != want) {
            jev_http_request_free(&req);
            jev_err_free(&err);
            out = jev_law_agree_fail(t, "jev_http::request mismatch");
            break;
        }
        if (!got_ok) {
            const char *msg = jev_err_msg(&err);
            if (strcmp(msg, "Invalid HTTPS request configuration") != 0 ||
                (key.len > 0u && strstr(msg, key.ptr) != NULL)) {
                jev_http_request_free(&req);
                jev_err_free(&err);
                out = jev_law_agree_fail(t, "a rejected request names more than the fixed error");
                break;
            }
        }
        jev_http_request_free(&req);
        jev_err_free(&err);
    }

    for (size_t i = 0u; i < 7u; i++) free(urls[i]);
    for (size_t i = 0u; i < 7u; i++) free(keys[i]);
    for (size_t i = 0u; i < 6u; i++) free(bodies[i]);
    return out;
}

static jev_law_agreement_t credential_held(void) {
    jev_law_rng_t r = jev_law_rng_new(19u);
    size_t slens[7];
    char *samples[7];
    samples[0] = jev_xstrdup(" ");     slens[0] = 1u;
    samples[1] = jev_xstrdup("a b");   slens[1] = 3u;
    samples[2] = jev_xstrdup("x\ny");  slens[2] = 3u;
    samples[3] = jev_xstrdup("");      slens[3] = 0u;
    samples[4] = (char *)jev_xmalloc(2u);
    samples[4][0] = '\0'; samples[4][1] = '\0'; slens[4] = 1u;
    samples[5] = jev_xstrdup("\xc3\xa9"); slens[5] = 2u;
    samples[6] = make_repeated_prefix("", 'k', 16385u, &slens[6]);

    size_t klen = strlen(K_KEY);
    jev_law_agreement_t out = jev_law_agree_ok(500u);

    for (size_t t = 0u; t < 500u; t++) {
        size_t si = jev_law_rng_next(&r, 7u);
        size_t take = jev_law_rng_next(&r, klen);
        jev_buf_t raw;
        jev_buf_init_cap(&raw, slens[si] + take);
        if (slens[si] > 0u) jev_buf_append(&raw, samples[si], slens[si]);
        if (take > 0u) jev_buf_append(&raw, K_KEY, take);

        jev_str_t trimmed = jev_text_trim(raw.data ? raw.data : "", raw.len);
        bool ok = trimmed.len > 0u && trimmed.len <= 16384u &&
                  bytes_visible(trimmed.ptr, trimmed.len);

        jev_buf_t out_key;
        jev_buf_init(&out_key);
        jev_err_t err;
        jev_err_init(&err);
        bool got_ok = jev_http_check_credential(raw.data ? raw.data : "", raw.len, &out_key, &err);
        if (got_ok != ok) {
            jev_buf_free(&raw);
            jev_buf_free(&out_key);
            jev_err_free(&err);
            out = jev_law_agree_fail(t, "check_credential mismatch");
            break;
        }
        if (!got_ok) {
            if (err.code != 1 || strcmp(jev_err_msg(&err), "Invalid private credential") != 0) {
                jev_buf_free(&raw);
                jev_buf_free(&out_key);
                jev_err_free(&err);
                out = jev_law_agree_fail(t, "rejected credential message");
                break;
            }
        }
        jev_buf_free(&raw);
        jev_buf_free(&out_key);
        jev_err_free(&err);
    }

    for (size_t i = 0u; i < 7u; i++) free(samples[i]);
    return out;
}

static jev_law_agreement_t transport_held(void) {
    jev_law_rng_t r = jev_law_rng_new(23u);
    static const uint8_t sample[] = "{}\n200";
    for (size_t t = 0u; t < 500u; t++) {
        int32_t code = (int32_t)jev_law_rng_next(&r, 3u);
        uint32_t flags = (jev_law_rng_next(&r, 2u) == 0u)
            ? 0u
            : (1u << (uint32_t)jev_law_rng_next(&r, 4u));
        jev_buf_t body;
        jev_buf_init(&body);
        jev_err_t err;
        jev_err_init(&err);
        bool got_ok = jev_http_captured(true, code, flags, sample, sizeof(sample) - 1u, &body, &err);
        jev_buf_free(&body);
        jev_err_free(&err);
        if (got_ok != (code == 0 && flags == 0u)) {
            return jev_law_agree_failf(t, "captured(%d, %u)", (int)code, (unsigned)flags);
        }
    }
    return jev_law_agree_ok(500u);
}

/* =========================================================================
 * Suite registration
 * ========================================================================= */

void jev_laws_register_jev(gdp_arena_t *arena, jev_law_entries_t *out) {
    /* 1. the Jev client / jev client */
    {
        jev_law_broken_t *broken = (jev_law_broken_t *)gdp_arena_calloc(arena, 7u, sizeof(*broken));
        client_bugs_t b0 = { .refund = true };
        client_bugs_t b1 = { .retry = true };
        client_bugs_t b2 = { .ignore_tokens = true };
        client_bugs_t b3 = { .cred_first = true };
        client_bugs_t b4 = { .spend_late = true };
        client_bugs_t b5 = { .refetch = true };
        client_bugs_t b6 = { .accept_bad = true };

        broken[0] = (jev_law_broken_t){
            .what = "a failed dispatch refunded",
            .rule = build_broken_jev_client(arena, b0, -1, 4),
            .is_decision = false, .has_steps = true,
        };
        broken[1] = (jev_law_broken_t){
            .what = "a failed dispatch retried",
            .rule = build_broken_jev_client(arena, b1, 1, -1),
            .is_decision = false, .has_steps = false,
        };
        broken[2] = (jev_law_broken_t){
            .what = "a reservation that ignores the reported tokens",
            .rule = build_broken_jev_client(arena, b2, -1, 0),
            .is_decision = false, .has_steps = true,
        };
        broken[3] = (jev_law_broken_t){
            .what = "the credential resolved before the reservation",
            .rule = build_broken_jev_client(arena, b3, -1, 1),
            .is_decision = false, .has_steps = true,
        };
        broken[4] = (jev_law_broken_t){
            .what = "a dispatch after the deadline",
            .rule = build_broken_jev_client(arena, b4, -1, 3),
            .is_decision = false, .has_steps = true,
        };
        broken[5] = (jev_law_broken_t){
            .what = "a cached key fetched again",
            .rule = build_broken_jev_client(arena, b5, -1, 2),
            .is_decision = false, .has_steps = true,
        };
        broken[6] = (jev_law_broken_t){
            .what = "a reply that fails validation accepted",
            .rule = build_broken_jev_client(arena, b6, -1, 5),
            .is_decision = false, .has_steps = true,
        };

        jev_law_held_t *held_arr = (jev_law_held_t *)gdp_arena_calloc(arena, 2u, sizeof(*held_arr));
        held_arr[0] = (jev_law_held_t){
            .against = "JevCore.evaluation, the walk Jev.evaluate drives (answered from a script)",
            .run = client_held, .exhaustive = false,
        };
        held_arr[1] = (jev_law_held_t){
            .against = "JevCore.evaluation validates before any effect",
            .run = validation_first_held, .exhaustive = false,
        };

        jev_law_entries_push(out, (jev_law_entry_t){
            .area = "the Jev client",
            .name = "jev client",
            .rule = build_jev_client_rule(arena),
            .fun = NULL,
            .broken = broken, .n_broken = 7u,
            .held = held_arr, .n_held = 2u,
            .is_decision = false, .has_steps = true,
        });
    }

    /* 2. the Jev budget / reserve */
    {
        jev_law_broken_t *broken = (jev_law_broken_t *)gdp_arena_calloc(arena, 2u, sizeof(*broken));
        broken[0] = (jev_law_broken_t){
            .what = "a reservation from an exhausted budget",
            .fun = build_reserve(arena, 1),
            .is_decision = true,
        };
        broken[1] = (jev_law_broken_t){
            .what = "a reservation past the token limit",
            .fun = build_reserve(arena, 2),
            .is_decision = true,
        };
        jev_law_held_t *held_arr = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*held_arr));
        held_arr[0] = (jev_law_held_t){
            .against = "Core.reserve (every value below 5, 4, 6, 6)",
            .run = reserve_held, .exhaustive = true,
        };
        jev_law_entries_push(out, (jev_law_entry_t){
            .area = "the Jev budget",
            .name = "reserve",
            .rule = NULL,
            .fun = build_reserve(arena, 0),
            .broken = broken, .n_broken = 2u,
            .held = held_arr, .n_held = 1u,
            .is_decision = true, .has_steps = false,
        });
    }

    /* 3. the Jev budget / account */
    {
        jev_law_broken_t *broken = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*broken));
        broken[0] = (jev_law_broken_t){
            .what = "accounting that refunds a call",
            .fun = build_account(arena, true),
            .is_decision = true,
        };
        jev_law_held_t *held_arr = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*held_arr));
        held_arr[0] = (jev_law_held_t){
            .against = "Core.account",
            .run = account_held, .exhaustive = false,
        };
        jev_law_entries_push(out, (jev_law_entry_t){
            .area = "the Jev budget",
            .name = "account",
            .rule = NULL,
            .fun = build_account(arena, false),
            .broken = broken, .n_broken = 1u,
            .held = held_arr, .n_held = 1u,
            .is_decision = true, .has_steps = false,
        });
    }

    /* 4. terminal states and receipts / settle */
    {
        jev_law_broken_t *broken = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*broken));
        broken[0] = (jev_law_broken_t){
            .what = "a failed state settled again",
            .fun = build_settle(arena, true),
            .is_decision = true,
        };
        jev_law_held_t *held_arr = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*held_arr));
        held_arr[0] = (jev_law_held_t){
            .against = "Core.settle (every pair)",
            .run = settle_held, .exhaustive = true,
        };
        jev_law_entries_push(out, (jev_law_entry_t){
            .area = "terminal states and receipts",
            .name = "settle",
            .rule = NULL,
            .fun = build_settle(arena, false),
            .broken = broken, .n_broken = 1u,
            .held = held_arr, .n_held = 1u,
            .is_decision = true, .has_steps = false,
        });
    }

    /* 5. terminal states and receipts / after */
    {
        jev_law_broken_t *broken = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*broken));
        broken[0] = (jev_law_broken_t){
            .what = "an unknown receipt taken as verified",
            .fun = build_after_receipt(arena, true),
            .is_decision = true,
        };
        jev_law_held_t *held_arr = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*held_arr));
        held_arr[0] = (jev_law_held_t){
            .against = "Core.after (every receipt)",
            .run = after_held, .exhaustive = true,
        };
        jev_law_entries_push(out, (jev_law_entry_t){
            .area = "terminal states and receipts",
            .name = "after",
            .rule = NULL,
            .fun = build_after_receipt(arena, false),
            .broken = broken, .n_broken = 1u,
            .held = held_arr, .n_held = 1u,
            .is_decision = true, .has_steps = false,
        });
    }

    /* 6. what HTTPS may send / https request */
    {
        jev_law_broken_t *broken = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*broken));
        broken[0] = (jev_law_broken_t){
            .what = "a plain http:// URL sent",
            .fun = build_https_request(arena, true),
            .is_decision = true,
        };
        jev_law_held_t *held_arr = (jev_law_held_t *)gdp_arena_calloc(arena, 3u, sizeof(*held_arr));
        held_arr[0] = (jev_law_held_t){
            .against = "HttpCore.request",
            .run = send_held, .exhaustive = false,
        };
        held_arr[1] = (jev_law_held_t){
            .against = "CredentialCore.check (rejections name no key)",
            .run = credential_held, .exhaustive = false,
        };
        held_arr[2] = (jev_law_held_t){
            .against = "HttpCore.captured (a failed transport gives no bytes)",
            .run = transport_held, .exhaustive = false,
        };
        jev_law_entries_push(out, (jev_law_entry_t){
            .area = "what HTTPS may send",
            .name = "https request",
            .rule = NULL,
            .fun = build_https_request(arena, false),
            .broken = broken, .n_broken = 1u,
            .held = held_arr, .n_held = 3u,
            .is_decision = true, .has_steps = false,
        });
    }
}
