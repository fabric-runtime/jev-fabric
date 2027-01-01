#include "jev_jev_core.h"
#include "jev_text.h"

#include <stdlib.h>
#include <string.h>

static uint64_t sat_add_u64(uint64_t a, uint64_t b) {
    return (b > UINT64_MAX - a) ? UINT64_MAX : (a + b);
}

static uint64_t sat_sub_u64(uint64_t a, uint64_t b) {
    return (a > b) ? (a - b) : 0u;
}

jev_budget_t jev_budget_make(uint64_t calls, uint64_t limit) {
    jev_budget_t b = {
        .remaining = calls,
        .evaluations = 0u,
        .tokens = 0u,
        .limit = limit,
    };
    return b;
}

bool jev_budget_reserve(jev_budget_t b, jev_budget_t *out) {
    if (b.remaining == 0u || !(b.tokens < b.limit)) {
        return false;
    }
    if (out) {
        out->remaining = b.remaining - 1u;
        out->evaluations = b.evaluations + 1u;
        out->tokens = b.tokens;
        out->limit = b.limit;
    }
    return true;
}

jev_budget_t jev_budget_account(jev_budget_t b, uint64_t reported) {
    b.tokens = sat_add_u64(b.tokens, reported);
    return b;
}

bool jev_budget_within(jev_budget_t b) {
    return b.tokens <= b.limit;
}

jev_budget_t jev_budget_stop(jev_budget_t b) {
    b.remaining = 0u;
    return b;
}

jev_budget_t jev_budget_overshot(jev_budget_t b) {
    jev_budget_t next = {
        .remaining = 0u,
        .evaluations = b.evaluations,
        .tokens = sat_add_u64(b.limit, 1u),
        .limit = b.limit,
    };
    return next;
}

bool jev_budget_exhausted(jev_budget_t b) {
    return b.remaining == 0u || b.tokens >= b.limit;
}

const char *jev_budget_account_usage(jev_budget_t b, jev_usage_t u, jev_budget_t *out) {
    jev_budget_t next = b;
    const char *reason = "";
    switch (u.kind) {
    case JEV_USAGE_UNKNOWN:
        next = jev_budget_stop(b);
        reason = "unknown-usage";
        break;
    case JEV_USAGE_INVALID:
        next = jev_budget_stop(b);
        reason = "invalid-usage";
        break;
    case JEV_USAGE_KNOWN: {
        uint64_t left = sat_sub_u64(b.limit, b.tokens);
        uint64_t sum = sat_add_u64(u.input, u.output);
        if (u.input > b.limit || u.output > b.limit || sum > left) {
            next = jev_budget_overshot(b);
            reason = "reported-token-limit";
        } else {
            next = jev_budget_account(b, sum);
            reason = "";
        }
        break;
    }
    }
    if (out) *out = next;
    return reason;
}

jev_concurrent_budget_t jev_cbudget_make(uint32_t concurrency, jev_budget_t budget) {
    jev_concurrent_budget_t cb = {
        .budget = budget,
        .concurrency = concurrency,
        .in_flight = 0u,
        .stopped = false,
        ._pad = {0},
    };
    return cb;
}

void jev_cbudget_init(jev_concurrent_budget_t *cb, uint32_t concurrency, jev_budget_t budget) {
    if (!cb) return;
    *cb = jev_cbudget_make(concurrency, budget);
}

bool jev_cbudget_can_acquire(const jev_concurrent_budget_t *cb) {
    return cb && cb->in_flight < cb->concurrency;
}

bool jev_cbudget_try_acquire_slot(jev_concurrent_budget_t *cb) {
    if (!cb || cb->in_flight >= cb->concurrency) {
        return false;
    }
    cb->in_flight++;
    return true;
}

void jev_cbudget_release_slot(jev_concurrent_budget_t *cb) {
    if (!cb) return;
    if (cb->in_flight > 0u) {
        cb->in_flight--;
    }
}

bool jev_cbudget_try_reserve(jev_concurrent_budget_t *cb, jev_budget_t *out) {
    if (!cb || cb->stopped) {
        return false;
    }
    jev_budget_t next;
    if (!jev_budget_reserve(cb->budget, &next)) {
        return false;
    }
    cb->budget = next;
    if (out) *out = next;
    return true;
}

void jev_cbudget_abort_before_dispatch(jev_concurrent_budget_t *cb) {
    if (!cb) return;
    cb->budget.evaluations = sat_sub_u64(cb->budget.evaluations, 1u);
    if (!cb->stopped && cb->budget.tokens < cb->budget.limit) {
        cb->budget.remaining = sat_add_u64(cb->budget.remaining, 1u);
    }
}

const char *jev_cbudget_account_decision(jev_concurrent_budget_t *cb, jev_usage_t u,
                                         jev_budget_t *out) {
    jev_budget_t next;
    const char *reason = jev_budget_account_usage(cb->budget, u, &next);
    cb->budget = next;
    if (reason[0] != '\0' || next.tokens >= next.limit) {
        cb->stopped = true;
    }
    if (out) *out = next;
    return reason;
}

const char *jev_cbudget_account_decision_speculative(jev_concurrent_budget_t *cb, jev_usage_t u,
                                                     jev_budget_t *out) {
    switch (u.kind) {
    case JEV_USAGE_KNOWN:
        return jev_cbudget_account_decision(cb, u, out);
    case JEV_USAGE_UNKNOWN:
        if (out) *out = cb->budget;
        return "unknown-usage";
    case JEV_USAGE_INVALID:
        if (out) *out = cb->budget;
        return "invalid-usage";
    }
    if (out) *out = cb->budget;
    return "invalid-usage";
}

jev_budget_t jev_cbudget_stop_budget(jev_concurrent_budget_t *cb) {
    cb->stopped = true;
    cb->budget = jev_budget_stop(cb->budget);
    return cb->budget;
}

bool jev_cbudget_account_jev(jev_concurrent_budget_t *cb, uint64_t input, uint64_t output,
                             jev_err_t *err) {
    if (input > cb->budget.limit || output > cb->budget.limit) {
        cb->stopped = true;
        cb->budget = jev_budget_overshot(cb->budget);
        jev_err_set(err, 1, JEV_BUDGET_OVER_MSG);
        return false;
    }
    jev_budget_t next = jev_budget_account(cb->budget, sat_add_u64(input, output));
    cb->budget = next;
    if (jev_budget_within(next)) {
        if (next.tokens >= next.limit) {
            cb->stopped = true;
        }
        return true;
    }
    cb->stopped = true;
    jev_err_set(err, 1, JEV_BUDGET_OVER_MSG);
    return false;
}

jev_state_t jev_state_settle(jev_state_t state, jev_state_t result) {
    return (state == JEV_STATE_RUNNING) ? result : state;
}

jev_next_t jev_receipt_after(jev_receipt_t receipt) {
    switch (receipt) {
    case JEV_RECEIPT_EXECUTED: return JEV_NEXT_VERIFY;
    case JEV_RECEIPT_STALE:    return JEV_NEXT_REOBSERVE;
    case JEV_RECEIPT_BLOCKED:  return JEV_NEXT_ESCALATE;
    case JEV_RECEIPT_UNKNOWN:  return JEV_NEXT_INSPECT;
    }
    return JEV_NEXT_INSPECT;
}

static bool str_contains(jev_str_t hay, jev_str_t needle) {
    if (needle.len == 0u) return true;
    if (needle.len > hay.len) return false;
    size_t limit = hay.len - needle.len;
    for (size_t i = 0u; i <= limit; i++) {
        if (memcmp(hay.ptr + i, needle.ptr, needle.len) == 0) {
            return true;
        }
    }
    return false;
}

bool jev_monitor_line(jev_str_t line, jev_str_t literal, jev_str_t previous,
                      char **out, size_t *out_len) {
    jev_str_t text = jev_text_trim(line.ptr, line.len);
    if (text.len == 0u || !str_contains(text, literal) || jev_str_eq(text, previous)) {
        if (out) *out = NULL;
        if (out_len) *out_len = 0u;
        return false;
    }
    if (out) *out = jev_str_dup(text);
    if (out_len) *out_len = text.len;
    return true;
}

void jev_batch_init(jev_batch_t *b) {
    if (!b) return;
    jev_strvec_init(&b->lines);
    b->omitted = 0u;
    b->clipped = 0u;
}

void jev_batch_free(jev_batch_t *b) {
    if (!b) return;
    jev_strvec_free(&b->lines);
    b->omitted = 0u;
    b->clipped = 0u;
}

void jev_batch_push(jev_batch_t *b, const char *line, size_t line_len, size_t capacity) {
    if (!b) return;
    const char *src = line ? line : "";
    size_t src_len = line ? line_len : 0u;

    size_t take_bytes = jev_text_cp_take_bytes(src, src_len, JEV_BATCH_LINE_MAX);
    bool was_clipped = jev_text_cp_length(src, src_len) > JEV_BATCH_LINE_MAX;

    jev_strvec_t next;
    jev_strvec_init(&next);
    jev_strvec_push_n(&next, src, take_bytes);
    for (size_t i = 0u; i < b->lines.len; i++) {
        jev_strvec_push_take(&next, b->lines.items[i], b->lines.lens[i]);
        b->lines.items[i] = NULL;
        b->lines.lens[i] = 0u;
    }
    b->lines.len = 0u;
    jev_strvec_free(&b->lines);

    size_t dropped = (next.len > capacity) ? 1u : 0u;
    while (next.len > capacity) {
        next.len--;
        free(next.items[next.len]);
        next.items[next.len] = NULL;
        next.lens[next.len] = 0u;
    }

    b->lines = next;
    b->omitted += dropped;
    b->clipped += was_clipped ? 1u : 0u;
}
