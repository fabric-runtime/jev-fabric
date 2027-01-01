#include "kit.h"
#include "jev_sys.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

jev_law_agreement_t jev_law_agree_ok(size_t checked) {
    jev_law_agreement_t a = { .failure = NULL, .checked = checked, .exhaustive = false };
    return a;
}

jev_law_agreement_t jev_law_agree_exhaustive(size_t checked) {
    jev_law_agreement_t a = { .failure = NULL, .checked = checked, .exhaustive = true };
    return a;
}

jev_law_agreement_t jev_law_agree_fail(size_t checked, const char *msg) {
    jev_law_agreement_t a = {
        .failure = jev_xstrdup(msg ? msg : "failed"),
        .checked = checked,
        .exhaustive = false,
    };
    return a;
}

jev_law_agreement_t jev_law_agree_failf(size_t checked, const char *fmt, ...) {
    va_list ap1, ap2;
    va_start(ap1, fmt);
    va_copy(ap2, ap1);
    int n = vsnprintf(NULL, 0, fmt, ap1);
    va_end(ap1);
    char *buf = (char *)jev_xmalloc((n > 0 ? (size_t)n : 0u) + 1u);
    if (n > 0) vsnprintf(buf, (size_t)n + 1u, fmt, ap2);
    else buf[0] = '\0';
    va_end(ap2);
    jev_law_agreement_t a = { .failure = buf, .checked = checked, .exhaustive = false };
    return a;
}

void jev_law_agreement_free(jev_law_agreement_t *a) {
    if (!a) return;
    free(a->failure);
    a->failure = NULL;
}

void jev_law_entries_init(jev_law_entries_t *list) {
    list->items = NULL;
    list->len = 0u;
    list->cap = 0u;
}

void jev_law_entries_free(jev_law_entries_t *list) {
    free(list->items);
    list->items = NULL;
    list->len = 0u;
    list->cap = 0u;
}

void jev_law_entries_push(jev_law_entries_t *list, jev_law_entry_t entry) {
    if (list->len == list->cap) {
        size_t next = list->cap ? list->cap * 2u : 16u;
        list->items = (jev_law_entry_t *)jev_xrealloc(list->items, next * sizeof(jev_law_entry_t));
        list->cap = next;
    }
    list->items[list->len++] = entry;
}

void jev_law_rows_init(jev_law_rows_t *rows) {
    rows->items = NULL;
    rows->len = 0u;
    rows->cap = 0u;
}

void jev_law_rows_free(jev_law_rows_t *rows) {
    for (size_t i = 0u; i < rows->len; i++) {
        free(rows->items[i].law);
        free(rows->items[i].how);
        free(rows->items[i].verdict);
    }
    free(rows->items);
    rows->items = NULL;
    rows->len = 0u;
    rows->cap = 0u;
}

static void rows_push(jev_law_rows_t *rows, const char *area, const char *law,
                      const char *how, const char *verdict, bool ok) {
    if (rows->len == rows->cap) {
        size_t next = rows->cap ? rows->cap * 2u : 16u;
        rows->items = (jev_law_row_t *)jev_xrealloc(rows->items, next * sizeof(jev_law_row_t));
        rows->cap = next;
    }
    jev_law_row_t *r = &rows->items[rows->len++];
    r->area = area;
    r->law = jev_xstrdup(law ? law : "");
    r->how = jev_xstrdup(how ? how : "");
    r->verdict = jev_xstrdup(verdict ? verdict : "");
    r->ok = ok;
}

jev_law_rng_t jev_law_rng_new(uint32_t seed) {
    jev_law_rng_t r = { .state = seed == 0u ? 1u : seed };
    return r;
}

size_t jev_law_rng_next(jev_law_rng_t *r, size_t n) {
    uint32_t s = r->state;
    s ^= s << 13;
    s ^= s >> 17;
    s ^= s << 5;
    r->state = s;
    return n == 0u ? 0u : ((size_t)s % n);
}

static void format_not_proven(jev_buf_t *b, const gdp_prove_result_t *res, const char *err) {
    jev_buf_append_fmt(b, "NOT PROVEN: verdict=%d goal=%s why=%s err=%s",
                       (int)res->verdict,
                       res->failing_goal ? res->failing_goal : "none",
                       res->why ? res->why : "none",
                       (err && err[0]) ? err : "none");
}

void jev_law_run_entry(gdp_bridge_t *bridge, gdp_arena_t *arena,
                       const jev_law_entry_t *e, jev_law_rows_t *out_rows) {
    char err[512];
    const char *name = e->name;

    if (e->is_decision && e->fun) {
        const gdp_rule_builder_t *rb = &e->fun->rb;
        uint64_t t0 = jev_sys_now_ms();
        gdp_prove_result_t res;
        bool call_ok = gdp_bridge_prove_decision(bridge, arena, e->fun, 0u, &res, err, sizeof(err));
        uint64_t dt = jev_sys_now_ms() - t0;
        bool ok = call_ok && res.verdict == GDP_VERDICT_PROVEN && gdp_proof_is_valid(&res.proof);

        jev_buf_t how;
        jev_buf_init(&how);
        jev_buf_append_fmt(&how, "fun '%s' (prove_decision)", name);

        jev_buf_t verdict;
        jev_buf_init(&verdict);
        if (ok) {
            jev_buf_append_fmt(&verdict, "proven, checked (%llu ms)", (unsigned long long)dt);
        } else {
            format_not_proven(&verdict, &res, err);
        }
        for (size_t i = 0u; i < rb->n_laws; i++) {
            rows_push(out_rows, e->area, rb->laws[i].name,
                      jev_buf_cstr(&how), jev_buf_cstr(&verdict), ok);
        }
        jev_buf_free(&how);
        jev_buf_free(&verdict);
    } else if (e->rule) {
        const gdp_rule_builder_t *rb = e->rule;
        bool has_steps = e->has_steps || rb->n_step_laws > 0u;
        uint64_t t0 = jev_sys_now_ms();
        gdp_prove_result_t res;
        bool call_ok = false;
        if (has_steps) {
            call_ok = gdp_bridge_prove_step_laws(bridge, arena, rb, 0u, &res, err, sizeof(err));
        } else {
            call_ok = gdp_bridge_prove_rule_detailed(bridge, arena, rb, false, 0u, &res, err, sizeof(err));
        }
        uint64_t dt = jev_sys_now_ms() - t0;
        bool ok = call_ok && res.verdict == GDP_VERDICT_PROVEN && gdp_proof_is_valid(&res.proof);

        jev_buf_t how;
        jev_buf_init(&how);
        jev_buf_append_fmt(&how, "rule '%s' (%s)", name, has_steps ? "prove_steps" : "prove_rule");

        jev_buf_t verdict;
        jev_buf_init(&verdict);
        if (ok) {
            jev_buf_append_fmt(&verdict, "proven, checked (%llu ms for the rule)",
                               (unsigned long long)dt);
        } else {
            format_not_proven(&verdict, &res, err);
        }
        for (size_t i = 0u; i < rb->n_laws; i++) {
            rows_push(out_rows, e->area, rb->laws[i].name,
                      jev_buf_cstr(&how), jev_buf_cstr(&verdict), ok);
        }
        for (size_t i = 0u; i < rb->n_step_laws; i++) {
            rows_push(out_rows, e->area, rb->step_laws[i].name,
                      jev_buf_cstr(&how), jev_buf_cstr(&verdict), ok);
        }
        jev_buf_free(&how);
        jev_buf_free(&verdict);
    }

    for (size_t i = 0u; i < e->n_broken; i++) {
        const jev_law_broken_t *b = &e->broken[i];
        uint64_t t0 = jev_sys_now_ms();
        gdp_prove_result_t res;
        bool call_ok = false;
        if (b->is_decision && b->fun) {
            call_ok = gdp_bridge_prove_decision(bridge, arena, b->fun, 0u, &res, err, sizeof(err));
        } else if (b->rule) {
            bool has_steps = b->has_steps || b->rule->n_step_laws > 0u;
            if (has_steps) {
                call_ok = gdp_bridge_prove_step_laws(bridge, arena, b->rule, 0u, &res, err, sizeof(err));
            } else {
                call_ok = gdp_bridge_prove_rule_detailed(bridge, arena, b->rule, false, 0u, &res, err, sizeof(err));
            }
        }
        uint64_t dt = jev_sys_now_ms() - t0;
        bool refuted = call_ok && res.verdict == GDP_VERDICT_REFUTED && !gdp_proof_is_valid(&res.proof);

        jev_buf_t law, how, verdict;
        jev_buf_init(&law);
        jev_buf_init(&how);
        jev_buf_init(&verdict);
        jev_buf_append_fmt(&law, "broken: %s", b->what);
        jev_buf_append_fmt(&how, "the same laws on the broken '%s'", name);
        if (refuted) {
            jev_buf_append_fmt(&verdict, "refused at %s%s (%llu ms)",
                               res.failing_goal ? res.failing_goal : "?",
                               res.witness_json ? " (a state breaks it)" : "",
                               (unsigned long long)dt);
        } else if (res.verdict == GDP_VERDICT_PROVEN) {
            jev_buf_append_c(&verdict, "PROVEN: the broken variant got through");
        } else {
            jev_buf_append_fmt(&verdict, "INCONCLUSIVE: verdict=%d why=%s err=%s",
                               (int)res.verdict,
                               res.why ? res.why : "none",
                               err[0] ? err : "none");
        }
        rows_push(out_rows, e->area, jev_buf_cstr(&law),
                  jev_buf_cstr(&how), jev_buf_cstr(&verdict), refuted);
        jev_buf_free(&law);
        jev_buf_free(&how);
        jev_buf_free(&verdict);
    }

    for (size_t i = 0u; i < e->n_held; i++) {
        const jev_law_held_t *h = &e->held[i];
        uint64_t t0 = jev_sys_now_ms();
        jev_law_agreement_t a = h->run();
        uint64_t dt = jev_sys_now_ms() - t0;
        bool ok = a.failure == NULL && a.checked > 0u && (!h->exhaustive || a.exhaustive);

        jev_buf_t law, how, verdict;
        jev_buf_init(&law);
        jev_buf_init(&how);
        jev_buf_init(&verdict);
        jev_buf_append_fmt(&law, "held to %s", h->against);
        jev_buf_append_fmt(&how, "'%s' run beside the real code", name);
        if (a.failure) {
            jev_buf_append_fmt(&verdict, "DIFFERS: %s", a.failure);
        } else {
            jev_buf_append_fmt(&verdict, "agrees on %zu %s (%llu ms)",
                               a.checked,
                               a.exhaustive ? "cases (every one)" : "steps",
                               (unsigned long long)dt);
        }
        rows_push(out_rows, e->area, jev_buf_cstr(&law),
                  jev_buf_cstr(&how), jev_buf_cstr(&verdict), ok);
        jev_buf_free(&law);
        jev_buf_free(&how);
        jev_buf_free(&verdict);
        jev_law_agreement_free(&a);
    }
}

static const char *K_INTRO =
    "# Laws\n"
    "\n"
    "Every rule below is stated natively in ISO C23 with [`gdp-wired`](https://github.com/monotykamary/gdp-wired)\n"
    "(C23 SDK `gdp_rule_builder_t` / `gdp_fun_builder_t` in `c/laws/`), proven via `gdp-wired-ffi`\n"
    "and independently re-checked locally by the pure ISO C23 `gdp_wired_kernel.c` (zero solver trust,\n"
    "zero transport trust) on every CI run (`bun run laws`). For each rule, the suite also keeps a broken\n"
    "variant and asserts that the prover refuses it, and runs the rule directly in-process beside the real\n"
    "C23 implementation in `c/core/` and `c/driver/`.\n"
    "\n"
    "What this proves: the policy rules themselves — bounded queues and rings, strict UTF-8 and JSON\n"
    "scanning, budget accounting, store-format adoption and refusal, spool offset/loss disclosure,\n"
    "watch cadence, serve hub accounting, and decision target/profile selection. What it does not prove:\n"
    "OS process isolation, kernel scheduling, network I/O, or TLS (covered by the black-box conformance\n"
    "suite in `test/conformance/` and `test/c/`).\n"
    "\n"
    "*Generated by `bun run laws:doc`. Do not edit by hand.*\n";

char *jev_law_render_markdown(const jev_law_entry_t *entries, size_t n_entries, size_t *out_len) {
    const char **areas = NULL;
    size_t n_areas = 0u;
    size_t cap_areas = 0u;
    for (size_t i = 0u; i < n_entries; i++) {
        bool seen = false;
        for (size_t j = 0u; j < n_areas; j++) {
            if (strcmp(areas[j], entries[i].area) == 0) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            if (n_areas == cap_areas) {
                cap_areas = cap_areas ? cap_areas * 2u : 16u;
                areas = (const char **)jev_xrealloc(areas, cap_areas * sizeof(const char *));
            }
            areas[n_areas++] = entries[i].area;
        }
    }

    size_t laws = 0u, broken = 0u, held_n = 0u;
    jev_buf_t body;
    jev_buf_init(&body);

    for (size_t ai = 0u; ai < n_areas; ai++) {
        const char *area = areas[ai];
        jev_buf_append_fmt(&body, "## %s\n\n", area);
        for (size_t ei = 0u; ei < n_entries; ei++) {
            const jev_law_entry_t *e = &entries[ei];
            if (strcmp(e->area, area) != 0) continue;
            if (e->is_decision && e->fun) {
                const gdp_rule_builder_t *rb = &e->fun->rb;
                laws += rb->n_laws;
                jev_buf_append_fmt(&body, "Decisions (`%s`, `prove_decision`):\n\n", e->name);
                for (size_t li = 0u; li < rb->n_laws; li++) {
                    jev_buf_append_fmt(&body, "- %s\n", rb->laws[li].name);
                }
                jev_buf_push(&body, '\n');
            } else if (e->rule) {
                const gdp_rule_builder_t *rb = e->rule;
                bool has_steps = e->has_steps || rb->n_step_laws > 0u;
                laws += rb->n_laws + rb->n_step_laws;
                jev_buf_append_fmt(&body, "Laws (`%s`, `%s`):\n\n",
                                   e->name, has_steps ? "prove_steps" : "prove_rule");
                for (size_t li = 0u; li < rb->n_laws; li++) {
                    jev_buf_append_fmt(&body, "- %s\n", rb->laws[li].name);
                }
                for (size_t si = 0u; si < rb->n_step_laws; si++) {
                    jev_buf_append_fmt(&body, "- %s\n", rb->step_laws[si].name);
                }
                jev_buf_push(&body, '\n');
            }
            if (e->n_broken > 0u) {
                broken += e->n_broken;
                jev_buf_append_fmt(&body, "Bugs refused (on the broken `%s`):\n\n", e->name);
                for (size_t bi = 0u; bi < e->n_broken; bi++) {
                    jev_buf_append_fmt(&body, "- %s\n", e->broken[bi].what);
                }
                jev_buf_push(&body, '\n');
            }
            if (e->n_held > 0u) {
                held_n += e->n_held;
                jev_buf_append_fmt(&body, "Held to the real code (`%s`):\n\n", e->name);
                for (size_t hi = 0u; hi < e->n_held; hi++) {
                    jev_buf_append_fmt(&body, "- %s%s\n",
                                       e->held[hi].against,
                                       e->held[hi].exhaustive ? " (every case)" : "");
                }
                jev_buf_push(&body, '\n');
            }
        }
    }

    while (body.len > 0u && (body.data[body.len - 1u] == '\n' || body.data[body.len - 1u] == ' ')) {
        body.data[--body.len] = '\0';
    }

    size_t total = laws + broken + held_n;
    jev_buf_t out;
    jev_buf_init(&out);
    jev_buf_append_fmt(&out,
        "%s\n%zu rows over %zu areas: %zu laws, %zu bugs refused, %zu comparisons with the real code.\n\n%s\n",
        K_INTRO, total, n_areas, laws, broken, held_n, jev_buf_cstr(&body));

    jev_buf_free(&body);
    free(areas);
    return jev_buf_take(&out, out_len);
}
