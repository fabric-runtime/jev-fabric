/*
 * Decisions (`c/core/decision/`): which profile a request selects,
 * how a profile merges into the request, why an explicit provider ignores
 * ambient targets, alias canonicalization, and how a decision spends the
 * shared budget.
 *
 * 1:1 C23 port of `crates/jev-laws/src/decision.rs`.
 */

#include "kit.h"
#include "jev_codec.h"
#include "jev_decision_core.h"
#include "jev_jev_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static inline const gdp_c_t *c_or2(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y) {
    const gdp_c_t *xs[2] = { x, y };
    return gdp_c_or(a, xs, 2u);
}

static inline const gdp_c_t *c_or3(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y,
                                   const gdp_c_t *z) {
    const gdp_c_t *xs[3] = { x, y, z };
    return gdp_c_or(a, xs, 3u);
}

static inline const gdp_c_t *c_is_true(gdp_arena_t *a, const gdp_e_t *e) {
    return gdp_c_eq(a, e, gdp_e_const(a, 1u));
}

static inline const gdp_c_t *c_is_false(gdp_arena_t *a, const gdp_e_t *e) {
    return gdp_c_eq(a, e, gdp_e_const(a, 0u));
}

/* =========================================================================
 * 1. Choose profile
 * ========================================================================= */

static gdp_fun_builder_t *build_choose_profile(gdp_arena_t *a, int broken_kind) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, "choose profile");

    gdp_fb_add_param(fb, "explicit");
    gdp_fb_add_bool_param(fb, "provider");
    gdp_fb_add_param(fb, "ambient");
    gdp_fb_add_param(fb, "dflt");

    const gdp_e_t *expl     = gdp_e_var(a, "explicit");
    const gdp_e_t *provider = gdp_e_var(a, "provider");
    const gdp_e_t *ambient  = gdp_e_var(a, "ambient");
    const gdp_e_t *dflt     = gdp_e_var(a, "dflt");
    const gdp_e_t *zero     = gdp_e_const(a, 0u);

    const gdp_e_t *ret = NULL;
    if (broken_kind == 1) {
        /* AmbientFirst */
        ret = gdp_e_if(a, gdp_c_gt(a, ambient, zero), ambient,
              gdp_e_if(a, gdp_c_gt(a, expl, zero), expl,
              gdp_e_if(a, c_is_true(a, provider), zero, dflt)));
    } else if (broken_kind == 2) {
        /* ProviderIgnored */
        ret = gdp_e_if(a, gdp_c_gt(a, expl, zero), expl,
              gdp_e_if(a, gdp_c_gt(a, ambient, zero), ambient, dflt));
    } else {
        ret = gdp_e_if(a, gdp_c_gt(a, expl, zero), expl,
              gdp_e_if(a, c_is_true(a, provider), zero,
              gdp_e_if(a, gdp_c_gt(a, ambient, zero), ambient, dflt)));
    }
    gdp_fb_add_return(fb, "out_profile", ret);
    const gdp_e_t *prof = gdp_e_var(a, "out_profile");

    if (broken_kind == 0 || broken_kind == 1) {
        gdp_fb_add_law(fb,
            "explicit_profile_wins: a nonempty explicit selector wins over provider, ambient and default",
            gdp_c_implies(a, gdp_c_gt(a, expl, zero), gdp_c_eq(a, prof, expl)));
    }
    if (broken_kind == 0 || broken_kind == 2) {
        gdp_fb_add_law(fb,
            "explicit_provider_suppresses_profiles: with no explicit selector, a named provider selects no profile",
            gdp_c_implies(a, c_and2(a, gdp_c_eq(a, expl, zero), c_is_true(a, provider)),
                          gdp_c_eq(a, prof, zero)));
    }
    if (broken_kind == 0) {
        gdp_fb_add_law(fb,
            "ambient_profile_wins_over_default",
            gdp_c_implies(a, c_and3(a, gdp_c_eq(a, expl, zero), c_is_false(a, provider),
                                    gdp_c_gt(a, ambient, zero)),
                          gdp_c_eq(a, prof, ambient)));
        gdp_fb_add_law(fb,
            "absent_selectors_use_document_default",
            gdp_c_implies(a, c_and3(a, gdp_c_eq(a, expl, zero), c_is_false(a, provider),
                                    gdp_c_eq(a, ambient, zero)),
                          gdp_c_eq(a, prof, dflt)));
    }
    return fb;
}

static const char *const K_NAMES[4] = { "", "router", "direct", "local" };

static jev_law_agreement_t choose_held(void) {
    size_t checked = 0u;
    jev_json_t *prov_json = jev_json_str_c("openai");

    for (size_t e = 0u; e < 4u; e++) {
        for (int p = 0; p < 2; p++) {
            bool provider = (p == 1);
            const jev_json_t *prov = provider ? prov_json : NULL;
            for (size_t ai = 0u; ai < 4u; ai++) {
                for (size_t d = 0u; d < 4u; d++) {
                    checked++;
                    jev_str_t got = jev_dec_prof_choose_profile(
                        jev_str_c(K_NAMES[e]), prov,
                        jev_str_c(K_NAMES[ai]), jev_str_c(K_NAMES[d]));
                    size_t idx = (e > 0u) ? e : (provider ? 0u : ((ai > 0u) ? ai : d));
                    if (!jev_str_eq_c(got, K_NAMES[idx])) {
                        jev_json_free(prov_json);
                        return jev_law_agree_failf(checked,
                            "choose_profile(%s, %d, %s, %s)",
                            K_NAMES[e], p, K_NAMES[ai], K_NAMES[d]);
                    }
                }
            }
        }
    }
    jev_json_free(prov_json);
    return jev_law_agree_exhaustive(checked);
}

static jev_law_agreement_t bypass_held(void) {
    static const char *const providers[5] = {
        "openai", "gemini", "openrouter", "vercel-ai-gateway", "typesafe",
    };
    jev_law_rng_t r = jev_law_rng_new(31u);

    for (size_t t = 0u; t < 600u; t++) {
        size_t count = jev_law_rng_next(&r, 4u);
        jev_dec_profiles_doc_t doc;
        jev_dec_profiles_doc_init(&doc);
        doc.profiles = jev_json_obj();

        for (size_t i = 0u; i < count; i++) {
            jev_json_t *entry = jev_json_obj();
            jev_json_obj_push_c(entry, "provider", jev_json_str_c(providers[jev_law_rng_next(&r, 5u)]));
            char mbuf[16];
            snprintf(mbuf, sizeof(mbuf), "m%zu", jev_law_rng_next(&r, 5u));
            jev_json_obj_push_c(entry, "model", jev_json_str_c(mbuf));
            jev_json_obj_push_c(doc.profiles, K_NAMES[i + 1u], entry);
        }
        if (jev_law_rng_next(&r, 2u) == 1u && count > 0u) {
            doc.default_profile = jev_xstrdup(K_NAMES[1]);
        } else {
            doc.default_profile = jev_xstrdup("");
        }

        jev_json_t *req = jev_json_obj();
        jev_json_obj_push_c(req, "provider", jev_json_str_c(providers[jev_law_rng_next(&r, 5u)]));
        const char *ambient = K_NAMES[jev_law_rng_next(&r, 4u)];

        jev_dec_profiles_selected_t sel;
        jev_dec_profiles_selected_init(&sel);
        jev_err_t err;
        jev_err_init(&err);
        bool ok = jev_dec_prof_apply_document(req, &doc, jev_str_c(ambient), &sel, &err);
        if (!ok) {
            jev_law_agreement_t fail = jev_law_agree_failf(t, "apply_document failed: %s", jev_err_msg(&err));
            jev_err_free(&err);
            jev_dec_profiles_selected_free(&sel);
            jev_json_free(req);
            jev_dec_profiles_doc_free(&doc);
            return fail;
        }

        jev_buf_t enc_sel, enc_req;
        jev_buf_init(&enc_sel);
        jev_buf_init(&enc_req);
        jev_err_t e1, e2;
        jev_err_init(&e1);
        jev_err_init(&e2);
        bool ok1 = jev_codec_encode(sel.request, &enc_sel, &e1);
        bool ok2 = jev_codec_encode(req, &enc_req, &e2);
        bool same = (sel.profile && sel.profile[0] == '\0') &&
                    ok1 && ok2 && jev_str_eq(jev_buf_view(&enc_sel), jev_buf_view(&enc_req));

        jev_err_free(&e1);
        jev_err_free(&e2);
        jev_buf_free(&enc_sel);
        jev_buf_free(&enc_req);
        jev_err_free(&err);
        jev_dec_profiles_selected_free(&sel);
        jev_json_free(req);
        jev_dec_profiles_doc_free(&doc);

        if (!same) {
            return jev_law_agree_fail(t, "apply_document altered provider-only request");
        }
    }
    return jev_law_agree_ok(600u);
}

/* =========================================================================
 * 2. Merge one key (with 2-run relational non-interference)
 * ========================================================================= */

static gdp_fun_builder_t *build_merge_one_key(gdp_arena_t *a, bool deep_bug) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, "merge one key");

    gdp_fb_add_param(fb, "base_a");
    gdp_fb_add_param(fb, "over_a");
    gdp_fb_add_param(fb, "base_b");
    gdp_fb_add_param(fb, "over_b");

    const gdp_e_t *base_a = gdp_e_var(a, "base_a");
    const gdp_e_t *over_a = gdp_e_var(a, "over_a");
    const gdp_e_t *base_b = gdp_e_var(a, "base_b");
    const gdp_e_t *over_b = gdp_e_var(a, "over_b");
    const gdp_e_t *zero   = gdp_e_const(a, 0u);

    if (deep_bug) {
        gdp_fb_add_return(fb, "out_a", gdp_e_if(a, gdp_c_gt(a, base_a, zero), base_a, over_a));
        gdp_fb_add_return(fb, "out_b", gdp_e_if(a, gdp_c_gt(a, base_b, zero), base_b, over_b));
    } else {
        gdp_fb_add_return(fb, "out_a", gdp_e_if(a, gdp_c_gt(a, over_a, zero), over_a, base_a));
        gdp_fb_add_return(fb, "out_b", gdp_e_if(a, gdp_c_gt(a, over_b, zero), over_b, base_b));
    }

    const gdp_e_t *out_a = gdp_e_var(a, "out_a");
    const gdp_e_t *out_b = gdp_e_var(a, "out_b");

    gdp_fb_add_law(fb,
        "provider_options_replaced_whole: an overridden field is exactly the replacement",
        gdp_c_implies(a, gdp_c_gt(a, over_a, zero), gdp_c_eq(a, out_a, over_a)));
    if (!deep_bug) {
        gdp_fb_add_law(fb,
            "a field the overrides lack is kept",
            gdp_c_implies(a, gdp_c_eq(a, over_a, zero), gdp_c_eq(a, out_a, base_a)));
        gdp_fb_add_law(fb,
            "shadowed_provider_options_are_irrelevant: an overridden old value never reaches the result",
            gdp_c_implies(a, c_and2(a, gdp_c_eq(a, over_a, over_b), gdp_c_gt(a, over_a, zero)),
                          gdp_c_eq(a, out_a, out_b)));
    }
    return fb;
}

static uint64_t raw_id(const jev_json_t *v, char *const *table, size_t n_table) {
    if (!v) return 0u;
    jev_buf_t b;
    jev_buf_init(&b);
    jev_err_t err;
    jev_err_init(&err);
    uint64_t id = 0u;
    if (jev_codec_encode(v, &b, &err)) {
        for (size_t i = 0u; i < n_table; i++) {
            if (strcmp(jev_buf_cstr(&b), table[i]) == 0) {
                id = (uint64_t)(i + 1u);
                break;
            }
        }
    }
    jev_err_free(&err);
    jev_buf_free(&b);
    return id;
}

static jev_law_agreement_t merge_held(void) {
    static const char *const keys[4] = { "providerOptions", "provider", "model", "temperature" };
    jev_law_rng_t r = jev_law_rng_new(37u);

    jev_json_t *vals[6];
    {
        jev_json_t *arr = jev_json_arr();
        jev_json_arr_push(arr, jev_json_str_c("x"));
        vals[0] = jev_json_obj();
        jev_json_obj_push_c(vals[0], "order", arr);
    }
    vals[1] = jev_json_obj();
    {
        jev_json_t *arr = jev_json_arr();
        jev_json_arr_push(arr, jev_json_num_c("1"));
        jev_json_t *inner = jev_json_obj();
        jev_json_obj_push_c(inner, "deep", arr);
        vals[2] = jev_json_obj();
        jev_json_obj_push_c(vals[2], "nested", inner);
    }
    vals[3] = jev_json_str_c("a");
    vals[4] = jev_json_num_c("0.5");
    vals[5] = jev_json_null();

    char *table[6];
    for (size_t i = 0u; i < 6u; i++) {
        jev_buf_t b;
        jev_buf_init(&b);
        jev_err_t err;
        jev_err_init(&err);
        (void)jev_codec_encode(vals[i], &b, &err);
        table[i] = jev_buf_take(&b, NULL);
        jev_err_free(&err);
    }

    size_t checked = 0u;
    jev_law_agreement_t result = jev_law_agree_ok(0u);
    bool failed = false;

    for (size_t iter = 0u; iter < 800u && !failed; iter++) {
        jev_json_t *base = jev_json_obj();
        jev_json_t *over = jev_json_obj();
        const char *base_names[4];
        size_t base_n = 0u;
        const char *over_names[4];
        size_t over_n = 0u;

        for (size_t k = 0u; k < 4u; k++) {
            if (jev_law_rng_next(&r, 2u) == 1u) {
                jev_json_obj_push_c(base, keys[k], jev_json_clone(vals[jev_law_rng_next(&r, 6u)]));
                base_names[base_n++] = keys[k];
            }
        }
        for (size_t k = 0u; k < 4u; k++) {
            if (jev_law_rng_next(&r, 2u) == 1u) {
                jev_json_obj_push_c(over, keys[k], jev_json_clone(vals[jev_law_rng_next(&r, 6u)]));
                over_names[over_n++] = keys[k];
            }
        }

        jev_json_t *got = NULL;
        jev_err_t err;
        jev_err_init(&err);
        if (!jev_dec_prof_merge(base, over, &got, &err)) {
            result = jev_law_agree_failf(checked, "merge failed: %s", jev_err_msg(&err));
            failed = true;
            jev_err_free(&err);
            jev_json_free(base);
            jev_json_free(over);
            break;
        }
        jev_err_free(&err);

        for (size_t k = 0u; k < 4u; k++) {
            checked++;
            uint64_t b_id = raw_id(jev_json_field(base, keys[k]), table, 6u);
            uint64_t o_id = raw_id(jev_json_field(over, keys[k]), table, 6u);
            uint64_t want = (o_id > 0u) ? o_id : b_id;
            if (raw_id(jev_json_field(got, keys[k]), table, 6u) != want) {
                result = jev_law_agree_failf(checked, "merge mismatch at %s", keys[k]);
                failed = true;
                break;
            }
        }

        if (!failed) {
            const char *expected[8];
            size_t exp_n = 0u;
            for (size_t i = 0u; i < base_n; i++) {
                bool in_over = false;
                for (size_t j = 0u; j < over_n; j++) {
                    if (strcmp(base_names[i], over_names[j]) == 0) {
                        in_over = true;
                        break;
                    }
                }
                if (!in_over) expected[exp_n++] = base_names[i];
            }
            for (size_t j = 0u; j < over_n; j++) {
                expected[exp_n++] = over_names[j];
            }
            if (got->kind != JEV_JSON_OBJ || got->u.obj.len != exp_n) {
                result = jev_law_agree_fail(checked, "merge order length mismatch");
                failed = true;
            } else {
                for (size_t i = 0u; i < exp_n; i++) {
                    if (strcmp(got->u.obj.fields[i].key, expected[i]) != 0) {
                        result = jev_law_agree_fail(checked, "merge order mismatch");
                        failed = true;
                        break;
                    }
                }
            }
        }

        jev_json_free(got);
        jev_json_free(base);
        jev_json_free(over);
    }

    for (size_t i = 0u; i < 6u; i++) {
        jev_json_free(vals[i]);
        free(table[i]);
    }
    if (failed) return result;
    return jev_law_agree_ok(checked);
}

/* =========================================================================
 * 3. Target model (with 2-run relational non-interference)
 * ========================================================================= */

static gdp_fun_builder_t *build_target_model(gdp_arena_t *a, bool inherit_bug) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, "target model");

    gdp_fb_add_bool_param(fb, "explicit_a");
    gdp_fb_add_param(fb, "request_a");
    gdp_fb_add_param(fb, "ambient_a");
    gdp_fb_add_param(fb, "preset_a");
    gdp_fb_add_bool_param(fb, "explicit_b");
    gdp_fb_add_param(fb, "request_b");
    gdp_fb_add_param(fb, "ambient_b");
    gdp_fb_add_param(fb, "preset_b");

    const gdp_e_t *exp_a = gdp_e_var(a, "explicit_a");
    const gdp_e_t *req_a = gdp_e_var(a, "request_a");
    const gdp_e_t *amb_a = gdp_e_var(a, "ambient_a");
    const gdp_e_t *pre_a = gdp_e_var(a, "preset_a");
    const gdp_e_t *exp_b = gdp_e_var(a, "explicit_b");
    const gdp_e_t *req_b = gdp_e_var(a, "request_b");
    const gdp_e_t *amb_b = gdp_e_var(a, "ambient_b");
    const gdp_e_t *pre_b = gdp_e_var(a, "preset_b");
    const gdp_e_t *zero  = gdp_e_const(a, 0u);

    if (inherit_bug) {
        gdp_fb_add_return(fb, "out_model_a",
            gdp_e_if(a, gdp_c_gt(a, req_a, zero), req_a,
            gdp_e_if(a, gdp_c_gt(a, amb_a, zero), amb_a, pre_a)));
        gdp_fb_add_return(fb, "out_model_b",
            gdp_e_if(a, gdp_c_gt(a, req_b, zero), req_b,
            gdp_e_if(a, gdp_c_gt(a, amb_b, zero), amb_b, pre_b)));
    } else {
        gdp_fb_add_return(fb, "out_model_a",
            gdp_e_if(a, gdp_c_gt(a, req_a, zero), req_a,
            gdp_e_if(a, c_is_true(a, exp_a), pre_a,
            gdp_e_if(a, gdp_c_gt(a, amb_a, zero), amb_a, pre_a))));
        gdp_fb_add_return(fb, "out_model_b",
            gdp_e_if(a, gdp_c_gt(a, req_b, zero), req_b,
            gdp_e_if(a, c_is_true(a, exp_b), pre_b,
            gdp_e_if(a, gdp_c_gt(a, amb_b, zero), amb_b, pre_b))));
    }

    const gdp_e_t *ma = gdp_e_var(a, "out_model_a");
    const gdp_e_t *mb = gdp_e_var(a, "out_model_b");

    gdp_fb_add_law(fb,
        "explicit_provider_discards_ambient_target: with an explicit provider, the ambient model cannot change the result",
        gdp_c_implies(a, c_and4(a, c_is_true(a, exp_a), c_is_true(a, exp_b),
                                gdp_c_eq(a, req_a, req_b), gdp_c_eq(a, pre_a, pre_b)),
                      gdp_c_eq(a, ma, mb)));
    if (!inherit_bug) {
        gdp_fb_add_law(fb,
            "a request model always wins",
            gdp_c_implies(a, gdp_c_gt(a, req_a, zero), gdp_c_eq(a, ma, req_a)));
    }
    return fb;
}

static jev_law_agreement_t target_held(void) {
    static const char *const models[2] = { "", "request-model" };
    static const char *const ambient[3] = { "", "ambient-a", "ambient-b" };
    static const char *const endpoints[4] = {
        "",
        "https://ambient-a.test/x",
        "https://ambient-b.test/y",
        "http://example.com/",
    };
    static const struct { const char *provider; const char *preset_model; } providers[6] = {
        { "openai", "gpt-6-luna" },
        { "gemini", "gemini-decision-2" },
        { "openrouter", "~typesafe/jev-latest" },
        { "typesafe", "jev-latest" },
        { "cloudflare-workers-ai", "typesafe/jev" },
        { "custom", "" },
    };

    jev_law_rng_t r = jev_law_rng_new(41u);
    size_t checked = 0u;

    for (size_t iter = 0u; iter < 600u; iter++) {
        size_t pi = jev_law_rng_next(&r, 6u);
        const char *provider = providers[pi].provider;
        const char *preset_model = providers[pi].preset_model;
        const char *m = models[jev_law_rng_next(&r, 2u)];

        jev_json_t *req_val = jev_json_obj();
        jev_json_obj_push_c(req_val, "provider", jev_json_str_c(provider));
        if (m[0] != '\0') {
            jev_json_obj_push_c(req_val, "model", jev_json_str_c(m));
        }

        bool has_explicit = jev_law_rng_next(&r, 2u) == 1u;
        const char *ma = ambient[jev_law_rng_next(&r, 3u)];
        const char *mb = ambient[jev_law_rng_next(&r, 3u)];
        const char *ea = endpoints[jev_law_rng_next(&r, 4u)];
        const char *eb = endpoints[jev_law_rng_next(&r, 4u)];
        const char *account = (jev_law_rng_next(&r, 2u) == 1u)
            ? "0123456789abcdef0123456789abcdef"
            : "bad";

        jev_dec_settings_t settings;
        jev_dec_settings_init(&settings);
        jev_err_t pe;
        jev_err_init(&pe);
        bool preset_ok = jev_dec_cfg_preset(jev_str_c(provider), &settings, &pe);
        jev_err_free(&pe);
        if (!preset_ok) {
            jev_json_free(req_val);
            return jev_law_agree_failf(checked, "preset(%s) failed", provider);
        }

        const jev_json_t *explicit_val = has_explicit ? jev_json_field(req_val, "provider") : NULL;
        jev_dec_settings_t sa, sb;
        jev_dec_settings_init(&sa);
        jev_dec_settings_init(&sb);
        jev_err_t erra, errb;
        jev_err_init(&erra);
        jev_err_init(&errb);
        bool oka = jev_dec_cfg_configure_explicit(req_val, &settings, jev_str_c(ma), jev_str_c(ea),
                                                  jev_str_c(account), explicit_val, &sa, &erra);
        bool okb = jev_dec_cfg_configure_explicit(req_val, &settings, jev_str_c(mb), jev_str_c(eb),
                                                  jev_str_c(account), explicit_val, &sb, &errb);
        checked++;

        if (has_explicit) {
            bool same = false;
            if (oka && okb) {
                same = strcmp(sa.provider, sb.provider) == 0 &&
                       strcmp(sa.api, sb.api) == 0 &&
                       strcmp(sa.endpoint, sb.endpoint) == 0 &&
                       strcmp(sa.model, sb.model) == 0 &&
                       strcmp(sa.key_env, sb.key_env) == 0 &&
                       strcmp(sa.auth, sb.auth) == 0 &&
                       sa.allow_local == sb.allow_local;
            } else if (!oka && !okb) {
                same = (erra.code == errb.code) &&
                       (strcmp(jev_err_msg(&erra), jev_err_msg(&errb)) == 0);
            }
            if (!same) {
                jev_err_free(&erra);
                jev_err_free(&errb);
                jev_dec_settings_free(&sa);
                jev_dec_settings_free(&sb);
                jev_dec_settings_free(&settings);
                jev_json_free(req_val);
                return jev_law_agree_failf(checked,
                    "configure_explicit differs on ambient %s/%s vs %s/%s", ma, ea, mb, eb);
            }
        }

        if (oka && strcmp(provider, "cloudflare-workers-ai") != 0) {
            const char *names[4] = {
                "",
                (m[0] == '\0') ? "x" : m,
                (ma[0] == '\0') ? "y" : ma,
                preset_model,
            };
            size_t req_idx = (m[0] != '\0') ? 1u : 0u;
            size_t amb_idx = (ma[0] != '\0') ? 2u : 0u;
            size_t want = (req_idx > 0u) ? req_idx
                        : (has_explicit ? 3u : ((amb_idx > 0u) ? amb_idx : 3u));
            if (strcmp(sa.model, names[want]) != 0) {
                jev_law_agreement_t f = jev_law_agree_failf(checked,
                    "configure model %s, the rule says %s", sa.model, names[want]);
                jev_err_free(&erra);
                jev_err_free(&errb);
                jev_dec_settings_free(&sa);
                jev_dec_settings_free(&sb);
                jev_dec_settings_free(&settings);
                jev_json_free(req_val);
                return f;
            }
        }

        jev_err_free(&erra);
        jev_err_free(&errb);
        jev_dec_settings_free(&sa);
        jev_dec_settings_free(&sb);
        jev_dec_settings_free(&settings);
        jev_json_free(req_val);
    }
    return jev_law_agree_ok(checked);
}

/* =========================================================================
 * 4. Canonical provider
 * ========================================================================= */

static const gdp_e_t *canon_expr(gdp_arena_t *a, const gdp_e_t *x, bool swap_bug) {
    const gdp_e_t *one   = gdp_e_const(a, 1u);
    const gdp_e_t *two   = gdp_e_const(a, 2u);
    const gdp_e_t *three = gdp_e_const(a, 3u);
    const gdp_e_t *four  = gdp_e_const(a, 4u);
    const gdp_e_t *five  = gdp_e_const(a, 5u);

    const gdp_e_t *tail = swap_bug
        ? gdp_e_if(a, gdp_c_eq(a, x, two), one, x)
        : x;
    return gdp_e_if(a, gdp_c_eq(a, x, one), two,
           gdp_e_if(a, c_or2(a, gdp_c_eq(a, x, three), gdp_c_eq(a, x, four)), five, tail));
}

static gdp_fun_builder_t *build_canonical_provider(gdp_arena_t *a, bool swap_bug) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, "canonical provider");

    gdp_fb_add_param(fb, "p");
    const gdp_e_t *p = gdp_e_var(a, "p");
    const gdp_e_t *c1 = canon_expr(a, p, swap_bug);
    const gdp_e_t *c2 = canon_expr(a, c1, swap_bug);

    gdp_fb_add_return(fb, "out_c1", c1);
    gdp_fb_add_return(fb, "out_c2", c2);

    gdp_fb_add_law(fb,
        "canonical_provider_is_idempotent: canonicalizing twice is canonicalizing once",
        gdp_c_eq(a, gdp_e_var(a, "out_c2"), gdp_e_var(a, "out_c1")));
    return fb;
}

static jev_law_agreement_t canonical_held(void) {
    static const char *const names[10] = {
        "",
        "vercel-ai-gateway",
        "vercel",
        "gemini-decisions",
        "google-decisions",
        "gemini",
        "openai",
        "google",
        "custom",
        "Vercel-AI-Gateway",
    };
    size_t checked = 0u;
    for (size_t i = 0u; i < 10u; i++) {
        checked++;
        jev_str_t c1 = jev_dec_cfg_canonical(jev_str_c(names[i]));
        jev_str_t c2 = jev_dec_cfg_canonical(c1);
        if (!jev_str_eq(c2, c1)) {
            return jev_law_agree_failf(checked, "canonical(%s) not idempotent", names[i]);
        }
        size_t out_idx = (i == 1u) ? 2u : ((i == 3u || i == 4u) ? 5u : i);
        if (!jev_str_eq_c(c1, names[out_idx])) {
            return jev_law_agree_failf(checked, "canonical(%s) mismatch, rule says %s",
                                       names[i], names[out_idx]);
        }
    }
    return jev_law_agree_exhaustive(checked);
}

/* =========================================================================
 * 5. Decision budget
 * ========================================================================= */

typedef enum budget_op {
    BUDGET_OP_RESERVE = 0,
    BUDGET_OP_ACCOUNT = 1,
} budget_op_t;

static gdp_rule_builder_t *build_decision_budget(gdp_arena_t *a, int broken_kind) {
    gdp_rule_builder_t *rb = (gdp_rule_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*rb));
    gdp_rb_init(rb, a, "decision budget");

    gdp_rb_add_param(rb, "calls");
    gdp_rb_add_param(rb, "limit");
    gdp_rb_add_choice_input(rb, "op", 2u);
    gdp_rb_add_choice_input(rb, "usage", 3u);
    gdp_rb_add_input(rb, "input");
    gdp_rb_add_input(rb, "output");

    const gdp_e_t *calls       = gdp_e_var(a, "calls");
    const gdp_e_t *limit       = gdp_e_var(a, "limit");
    const gdp_e_t *op          = gdp_e_var(a, "op");
    const gdp_e_t *usage       = gdp_e_var(a, "usage");
    const gdp_e_t *input       = gdp_e_var(a, "input");
    const gdp_e_t *output      = gdp_e_var(a, "output");
    const gdp_e_t *remaining   = gdp_e_var(a, "remaining");
    const gdp_e_t *evaluations = gdp_e_var(a, "evaluations");
    const gdp_e_t *tokens      = gdp_e_var(a, "tokens");
    const gdp_e_t *zero        = gdp_e_const(a, 0u);
    const gdp_e_t *one         = gdp_e_const(a, 1u);

    const gdp_c_t *is_reserve = gdp_c_eq(a, op, zero);
    const gdp_c_t *is_account = gdp_c_eq(a, op, one);
    const gdp_c_t *is_known   = gdp_c_eq(a, usage, zero);

    const gdp_c_t *reserved_c  = c_and3(a, is_reserve, gdp_c_gt(a, remaining, zero),
                                        gdp_c_lt(a, tokens, limit));
    const gdp_c_t *known_c     = c_and2(a, is_account, is_known);
    const gdp_c_t *unbounded_c = c_and2(a, is_account, gdp_c_not(a, is_known));
    const gdp_e_t *io_sum      = gdp_e_add(a, input, output);
    const gdp_c_t *over_cmp    = (broken_kind == 2)
        ? c_or2(a, gdp_c_gt(a, input, limit), gdp_c_gt(a, output, limit))
        : c_or3(a, gdp_c_gt(a, input, limit), gdp_c_gt(a, output, limit),
                gdp_c_gt(a, io_sum, gdp_e_sub(a, limit, tokens)));
    const gdp_c_t *over_c      = c_and2(a, known_c, over_cmp);

    gdp_rb_add_flag(rb, "reserved", reserved_c);
    if (broken_kind == 0 || broken_kind == 3) {
        gdp_rb_add_flag(rb, "accounting", is_account);
    }
    gdp_rb_add_flag(rb, "known", known_c);
    gdp_rb_add_flag(rb, "unbounded", unbounded_c);
    gdp_rb_add_flag(rb, "over", over_c);

    const gdp_c_t *f_reserved   = gdp_c_flag(a, "reserved");
    const gdp_c_t *f_accounting = gdp_c_flag(a, "accounting");
    const gdp_c_t *f_known      = gdp_c_flag(a, "known");
    const gdp_c_t *f_unbounded  = gdp_c_flag(a, "unbounded");
    const gdp_c_t *f_over       = gdp_c_flag(a, "over");

    const gdp_c_t *zero_rem_cond = (broken_kind == 1) ? f_over : c_or2(a, f_over, f_unbounded);
    const gdp_e_t *rem_after_sub = gdp_e_sub(a, remaining, gdp_e_if(a, f_reserved, one, zero));
    const gdp_e_t *rem_normal    = (broken_kind == 3)
        ? gdp_e_add(a, rem_after_sub, gdp_e_if(a, f_known, one, zero))
        : rem_after_sub;

    gdp_rb_add_state(rb, "remaining", calls,
        gdp_e_if(a, zero_rem_cond, zero, rem_normal));
    gdp_rb_add_state(rb, "evaluations", zero,
        gdp_e_add(a, evaluations, gdp_e_if(a, f_reserved, one, zero)));
    gdp_rb_add_state(rb, "tokens", zero,
        gdp_e_if(a, f_over, gdp_e_add(a, limit, one),
                 gdp_e_add(a, tokens, gdp_e_if(a, f_known, io_sum, zero))));

    const gdp_e_t *after_rem  = gdp_e_next(a, remaining);
    const gdp_e_t *after_eval = gdp_e_next(a, evaluations);
    const gdp_e_t *after_tok  = gdp_e_next(a, tokens);

    gdp_rb_add_law(rb, "reported tokens never pass the limit but by the one saturating step",
                   gdp_c_le(a, tokens, gdp_e_add(a, limit, one)));
    if (broken_kind != 2) {
        gdp_rb_add_law(rb, "calls left and calls spent never pass the calls given",
                       gdp_c_le(a, gdp_e_add(a, remaining, evaluations), calls));
    }

    if (broken_kind == 0) {
        gdp_rb_add_step_law(rb,
            "a reservation needs a call and tokens left",
            gdp_c_implies(a, gdp_c_gt(a, after_eval, evaluations),
                          c_and2(a, gdp_c_gt(a, remaining, zero), gdp_c_lt(a, tokens, limit))));
        gdp_rb_add_step_law_when(rb,
            "unknown or invalid usage stops the budget",
            f_unbounded, gdp_c_eq(a, after_rem, zero), 1u);
        gdp_rb_add_step_law_when(rb,
            "reported_overshoot_disables_calls: an overshoot disables every later call",
            f_over, c_and2(a, gdp_c_eq(a, after_rem, zero), gdp_c_gt(a, after_tok, limit)), 1u);
        gdp_rb_add_step_law_when(rb,
            "accounting_never_refunds_a_call: accounting never gives a call back",
            f_accounting,
            c_and2(a, gdp_c_le(a, after_rem, remaining), gdp_c_eq(a, after_eval, evaluations)),
            1u);
        gdp_rb_add_step_law(rb,
            "reported tokens never go down",
            gdp_c_ge(a, after_tok, tokens));
    } else if (broken_kind == 1) {
        gdp_rb_add_step_law_when(rb,
            "unknown or invalid usage stops the budget",
            f_unbounded, gdp_c_eq(a, after_rem, zero), 1u);
    } else if (broken_kind == 3) {
        gdp_rb_add_step_law_when(rb,
            "accounting_never_refunds_a_call: accounting never gives a call back",
            f_accounting,
            c_and2(a, gdp_c_le(a, after_rem, remaining), gdp_c_eq(a, after_eval, evaluations)),
            1u);
    }
    return rb;
}

static jev_law_agreement_t budget_held(void) {
    static const jev_dec_usage_kind_t usages[3] = {
        JEV_DEC_USAGE_KNOWN, JEV_DEC_USAGE_UNKNOWN, JEV_DEC_USAGE_INVALID,
    };
    jev_law_rng_t r = jev_law_rng_new(43u);
    size_t checked = 0u;

    for (size_t iter = 0u; iter < 600u; iter++) {
        uint64_t calls = (uint64_t)jev_law_rng_next(&r, 6u);
        uint64_t limit = (uint64_t)jev_law_rng_next(&r, 30u);

        uint64_t m_rem = calls, m_eval = 0u, m_tok = 0u;
        jev_budget_t b = jev_budget_make(calls, limit);

        for (size_t s = 0u; s < 12u; s++) {
            budget_op_t op = (jev_law_rng_next(&r, 2u) == 0u) ? BUDGET_OP_RESERVE : BUDGET_OP_ACCOUNT;
            jev_dec_usage_kind_t uk = usages[jev_law_rng_next(&r, 3u)];
            uint64_t input = (uint64_t)jev_law_rng_next(&r, 30u);
            uint64_t output = (uint64_t)jev_law_rng_next(&r, 30u);

            if (op == BUDGET_OP_RESERVE) {
                jev_budget_t next;
                if (jev_budget_reserve(b, &next)) {
                    b = next;
                }
            } else {
                jev_dec_budget_t db = {
                    .remaining = b.remaining, .evaluations = b.evaluations,
                    .tokens = b.tokens, .limit = b.limit,
                };
                jev_dec_usage_t u = { .input = input, .output = output, .kind = uk, ._pad = {0} };
                jev_dec_account_result_t ar = jev_dec_core_account(db, u);
                b.remaining   = ar.budget.remaining;
                b.evaluations = ar.budget.evaluations;
                b.tokens      = ar.budget.tokens;
                b.limit       = ar.budget.limit;
            }

            bool reserved  = (op == BUDGET_OP_RESERVE) && m_rem > 0u && m_tok < limit;
            bool known     = (op == BUDGET_OP_ACCOUNT) && uk == JEV_DEC_USAGE_KNOWN;
            bool unbounded = (op == BUDGET_OP_ACCOUNT) && uk != JEV_DEC_USAGE_KNOWN;
            uint64_t left  = (limit >= m_tok) ? (limit - m_tok) : 0u;
            bool over      = known && (input > limit || output > limit || input + output > left);

            uint64_t next_rem  = (over || unbounded) ? 0u : (m_rem - (reserved ? 1u : 0u));
            uint64_t next_eval = m_eval + (reserved ? 1u : 0u);
            uint64_t next_tok  = over ? (limit + 1u) : (m_tok + (known ? (input + output) : 0u));
            m_rem = next_rem;
            m_eval = next_eval;
            m_tok = next_tok;

            checked++;
            if (m_rem != b.remaining || m_eval != b.evaluations || m_tok != b.tokens) {
                return jev_law_agree_fail(checked, "decision budget mismatch");
            }
        }
    }
    return jev_law_agree_ok(checked);
}

/* =========================================================================
 * Suite registration
 * ========================================================================= */

void jev_laws_register_decision(gdp_arena_t *arena, jev_law_entries_t *out) {
    /* 1. decision profiles / choose profile */
    {
        jev_law_broken_t *broken = (jev_law_broken_t *)gdp_arena_calloc(arena, 2u, sizeof(*broken));
        broken[0] = (jev_law_broken_t){
            .what = "an ambient selector that wins over the explicit one",
            .fun = build_choose_profile(arena, 1),
            .is_decision = true,
        };
        broken[1] = (jev_law_broken_t){
            .what = "a named provider that still takes the ambient profile",
            .fun = build_choose_profile(arena, 2),
            .is_decision = true,
        };
        jev_law_held_t *held_arr = (jev_law_held_t *)gdp_arena_calloc(arena, 2u, sizeof(*held_arr));
        held_arr[0] = (jev_law_held_t){
            .against = "Profiles.chooseProfile (every selector over four names)",
            .run = choose_held, .exhaustive = true,
        };
        held_arr[1] = (jev_law_held_t){
            .against = "Profiles.applyDocument (a provider-only request bypasses the document)",
            .run = bypass_held, .exhaustive = false,
        };
        jev_law_entries_push(out, (jev_law_entry_t){
            .area = "decision profiles",
            .name = "choose profile",
            .rule = NULL,
            .fun = build_choose_profile(arena, 0),
            .broken = broken, .n_broken = 2u,
            .held = held_arr, .n_held = 2u,
            .is_decision = true, .has_steps = false,
        });
    }

    /* 2. decision profiles / merge one key */
    {
        jev_law_broken_t *broken = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*broken));
        broken[0] = (jev_law_broken_t){
            .what = "a merge that keeps the old providerOptions",
            .fun = build_merge_one_key(arena, true),
            .is_decision = true,
        };
        jev_law_held_t *held_arr = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*held_arr));
        held_arr[0] = (jev_law_held_t){
            .against = "Profiles.merge (every key, and the field order)",
            .run = merge_held, .exhaustive = false,
        };
        jev_law_entries_push(out, (jev_law_entry_t){
            .area = "decision profiles",
            .name = "merge one key",
            .rule = NULL,
            .fun = build_merge_one_key(arena, false),
            .broken = broken, .n_broken = 1u,
            .held = held_arr, .n_held = 1u,
            .is_decision = true, .has_steps = false,
        });
    }

    /* 3. decision targets / target model */
    {
        jev_law_broken_t *broken = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*broken));
        broken[0] = (jev_law_broken_t){
            .what = "an explicit provider that inherits DECISION_MODEL",
            .fun = build_target_model(arena, true),
            .is_decision = true,
        };
        jev_law_held_t *held_arr = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*held_arr));
        held_arr[0] = (jev_law_held_t){
            .against = "Config.configureExplicit (ambient model and endpoint changed, failures included)",
            .run = target_held, .exhaustive = false,
        };
        jev_law_entries_push(out, (jev_law_entry_t){
            .area = "decision targets",
            .name = "target model",
            .rule = NULL,
            .fun = build_target_model(arena, false),
            .broken = broken, .n_broken = 1u,
            .held = held_arr, .n_held = 1u,
            .is_decision = true, .has_steps = false,
        });
    }

    /* 4. decision targets / canonical provider */
    {
        jev_law_broken_t *broken = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*broken));
        broken[0] = (jev_law_broken_t){
            .what = "an alias map that swaps vercel back",
            .fun = build_canonical_provider(arena, true),
            .is_decision = true,
        };
        jev_law_held_t *held_arr = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*held_arr));
        held_arr[0] = (jev_law_held_t){
            .against = "Config.canonical",
            .run = canonical_held, .exhaustive = true,
        };
        jev_law_entries_push(out, (jev_law_entry_t){
            .area = "decision targets",
            .name = "canonical provider",
            .rule = NULL,
            .fun = build_canonical_provider(arena, false),
            .broken = broken, .n_broken = 1u,
            .held = held_arr, .n_held = 1u,
            .is_decision = true, .has_steps = false,
        });
    }

    /* 5. the decision budget / decision budget */
    {
        jev_law_broken_t *broken = (jev_law_broken_t *)gdp_arena_calloc(arena, 3u, sizeof(*broken));
        broken[0] = (jev_law_broken_t){
            .what = "unknown usage that keeps the calls",
            .rule = build_decision_budget(arena, 1),
            .is_decision = false, .has_steps = true,
        };
        broken[1] = (jev_law_broken_t){
            .what = "an overshoot checked only per report, not against what is left",
            .rule = build_decision_budget(arena, 2),
            .is_decision = false, .has_steps = false,
        };
        broken[2] = (jev_law_broken_t){
            .what = "accounting that refunds a call",
            .rule = build_decision_budget(arena, 3),
            .is_decision = false, .has_steps = true,
        };
        jev_law_held_t *held_arr = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*held_arr));
        held_arr[0] = (jev_law_held_t){
            .against = "Core.reserve and Decision.account (rule.compare)",
            .run = budget_held, .exhaustive = false,
        };
        jev_law_entries_push(out, (jev_law_entry_t){
            .area = "the decision budget",
            .name = "decision budget",
            .rule = build_decision_budget(arena, 0),
            .fun = NULL,
            .broken = broken, .n_broken = 3u,
            .held = held_arr, .n_held = 1u,
            .is_decision = false, .has_steps = true,
        });
    }
}
