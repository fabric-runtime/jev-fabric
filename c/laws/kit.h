#ifndef JEV_LAWS_KIT_H
#define JEV_LAWS_KIT_H

#include "gdp_wired.h"
#include "jev_base.h"

/* =========================================================================
 * Shared C23 `gdp-wired 0.78.0` formal proof harness & `docs/laws.md`
 * generator (1:1 port of `crates/jev-laws/src/kit.rs`).
 * ========================================================================= */

typedef struct jev_law_agreement {
    char *failure; /* NULL on pass */
    size_t checked;
    bool exhaustive;
    uint8_t _pad[7];
} jev_law_agreement_t;

jev_law_agreement_t jev_law_agree_ok(size_t checked);
jev_law_agreement_t jev_law_agree_exhaustive(size_t checked);
jev_law_agreement_t jev_law_agree_fail(size_t checked, const char *msg);
jev_law_agreement_t jev_law_agree_failf(size_t checked, const char *fmt, ...);
void jev_law_agreement_free(jev_law_agreement_t *a);

typedef jev_law_agreement_t (*jev_law_held_fn)(void);

typedef struct jev_law_held {
    const char *against;
    jev_law_held_fn run;
    bool exhaustive;
    uint8_t _pad[7];
} jev_law_held_t;

typedef struct jev_law_broken {
    const char *what;
    const gdp_rule_builder_t *rule;   /* non-NULL when !is_decision */
    const gdp_fun_builder_t *fun;     /* non-NULL when is_decision */
    bool is_decision;
    bool has_steps;
    uint8_t _pad[6];
} jev_law_broken_t;

typedef struct jev_law_entry {
    const char *area;
    const char *name;
    const gdp_rule_builder_t *rule;   /* non-NULL when !is_decision */
    const gdp_fun_builder_t *fun;     /* non-NULL when is_decision */
    const jev_law_broken_t *broken;
    size_t n_broken;
    const jev_law_held_t *held;
    size_t n_held;
    bool is_decision;
    bool has_steps;
    uint8_t _pad[6];
} jev_law_entry_t;

typedef struct jev_law_entries {
    jev_law_entry_t *items;
    size_t len;
    size_t cap;
} jev_law_entries_t;

void jev_law_entries_init(jev_law_entries_t *list);
void jev_law_entries_free(jev_law_entries_t *list);
void jev_law_entries_push(jev_law_entries_t *list, jev_law_entry_t entry);

typedef struct jev_law_row {
    const char *area;
    char *law;
    char *how;
    char *verdict;
    bool ok;
    uint8_t _pad[7];
} jev_law_row_t;

typedef struct jev_law_rows {
    jev_law_row_t *items;
    size_t len;
    size_t cap;
} jev_law_rows_t;

void jev_law_rows_init(jev_law_rows_t *rows);
void jev_law_rows_free(jev_law_rows_t *rows);

/* Deterministic xorshift32 PRNG matching the Rust law suite seeds. */
typedef struct jev_law_rng {
    uint32_t state;
} jev_law_rng_t;

jev_law_rng_t jev_law_rng_new(uint32_t seed);
size_t jev_law_rng_next(jev_law_rng_t *r, size_t n);

/* Execute one law entry (proves laws with zero-solver-trust kernel check,
 * refutes all broken variants, and runs all differential held checks). */
void jev_law_run_entry(gdp_bridge_t *bridge, gdp_arena_t *arena,
                       const jev_law_entry_t *e, jev_law_rows_t *out_rows);

/* Render `docs/laws.md` Markdown from all entries. */
char *jev_law_render_markdown(const jev_law_entry_t *entries, size_t n_entries, size_t *out_len);

/* Suite registration entrypoints (each appends its entries into `out`,
 * allocating AST nodes in `arena`). */
void jev_laws_register_spool(gdp_arena_t *arena, jev_law_entries_t *out);
void jev_laws_register_store(gdp_arena_t *arena, jev_law_entries_t *out);
void jev_laws_register_time(gdp_arena_t *arena, jev_law_entries_t *out);
void jev_laws_register_monitor(gdp_arena_t *arena, jev_law_entries_t *out);
void jev_laws_register_jobs(gdp_arena_t *arena, jev_law_entries_t *out);
void jev_laws_register_serve(gdp_arena_t *arena, jev_law_entries_t *out);
void jev_laws_register_jev(gdp_arena_t *arena, jev_law_entries_t *out);
void jev_laws_register_decision(gdp_arena_t *arena, jev_law_entries_t *out);
void jev_laws_register_codec(gdp_arena_t *arena, jev_law_entries_t *out);

#endif /* JEV_LAWS_KIT_H */
