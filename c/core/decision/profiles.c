#include "jev_decision_core.h"

#include <stdlib.h>
#include <string.h>

void jev_dec_profiles_doc_init(jev_dec_profiles_doc_t *d) {
    if (!d) return;
    d->profiles = NULL;
    d->default_profile = NULL;
}

void jev_dec_profiles_doc_free(jev_dec_profiles_doc_t *d) {
    if (!d) return;
    jev_json_free(d->profiles);
    free(d->default_profile);
    jev_dec_profiles_doc_init(d);
}

void jev_dec_profiles_selected_init(jev_dec_profiles_selected_t *s) {
    if (!s) return;
    s->request = NULL;
    s->profile = NULL;
}

void jev_dec_profiles_selected_free(jev_dec_profiles_selected_t *s) {
    if (!s) return;
    jev_json_free(s->request);
    free(s->profile);
    jev_dec_profiles_selected_init(s);
}

static bool check_name(jev_str_t text, jev_err_t *err) {
    if (jev_dec_wire_profile_name(text.ptr, text.len)) return true;
    jev_err_set(err, 22, "Invalid decision profile name");
    return false;
}

static bool selector(const jev_json_t *value, jev_str_t *out, jev_err_t *err) {
    if (!value) {
        *out = jev_str_make("", 0u);
        return true;
    }
    if (value->kind != JEV_JSON_STR) {
        jev_err_set(err, 22, "Decision profile must be a string");
        return false;
    }
    jev_str_t s = jev_str_make(value->u.s.ptr, value->u.s.len);
    if (!check_name(s, err)) return false;
    *out = s;
    return true;
}

static bool is_ascii_alnum(unsigned char b) {
    return (b >= '0' && b <= '9') ||
           (b >= 'A' && b <= 'Z') ||
           (b >= 'a' && b <= 'z');
}

bool jev_dec_prof_secret_key(const char *text, size_t len) {
    static const char *const secret_words[] = {
        "secret",
        "password",
        "credential",
        "apikey",
        "authorization",
    };
    static const char *const secret_keys[] = {
        "auth",
        "headers",
        "token",
        "accesstoken",
        "refreshtoken",
        "privatekey",
    };
    size_t lower_len = 0u;
    char *lower = jev_text_to_lower(text, len, &lower_len);
    jev_buf_t filtered;
    jev_buf_init_cap(&filtered, lower_len);
    for (size_t i = 0u; i < lower_len; i++) {
        unsigned char b = (unsigned char)lower[i];
        if (is_ascii_alnum(b)) {
            jev_buf_push(&filtered, (char)b);
        }
    }
    free(lower);
    const char *key = jev_buf_cstr(&filtered);
    size_t klen = filtered.len;
    bool hit = false;
    for (size_t i = 0u; i < sizeof(secret_words) / sizeof(secret_words[0]); i++) {
        if (strstr(key, secret_words[i]) != NULL) {
            hit = true;
            break;
        }
    }
    if (!hit) {
        for (size_t i = 0u; i < sizeof(secret_keys) / sizeof(secret_keys[0]); i++) {
            size_t slen = strlen(secret_keys[i]);
            if (klen == slen && memcmp(key, secret_keys[i], slen) == 0) {
                hit = true;
                break;
            }
        }
    }
    jev_buf_free(&filtered);
    return hit;
}

typedef struct prof_work {
    const char *key;
    const jev_json_t *val;
    size_t key_len;
    bool is_member;
    uint8_t _pad[7];
} prof_work_t;

bool jev_dec_prof_secret_free(size_t fuel, const jev_json_t *root) {
    size_t cap = 64u;
    size_t top = 0u;
    prof_work_t *stack = (prof_work_t *)jev_xmalloc(cap * sizeof(prof_work_t));
    stack[top++] = (prof_work_t){
        .key = NULL, .val = root, .key_len = 0u, .is_member = false, ._pad = {0}
    };
    bool ok = true;
    while (top > 0u) {
        if (fuel == 0u) {
            ok = false;
            break;
        }
        fuel--;
        prof_work_t item = stack[--top];
        if (item.is_member) {
            if (jev_dec_prof_secret_key(item.key, item.key_len)) {
                ok = false;
                break;
            }
            if (top == cap) {
                cap *= 2u;
                stack = (prof_work_t *)jev_xrealloc(stack, cap * sizeof(prof_work_t));
            }
            stack[top++] = (prof_work_t){
                .key = NULL, .val = item.val, .key_len = 0u, .is_member = false, ._pad = {0}
            };
        } else if (item.val && item.val->kind == JEV_JSON_OBJ) {
            size_t n = item.val->u.obj.len;
            if (top + n > cap) {
                while (top + n > cap) cap *= 2u;
                stack = (prof_work_t *)jev_xrealloc(stack, cap * sizeof(prof_work_t));
            }
            for (size_t i = n; i > 0u; i--) {
                const jev_json_member_t *m = &item.val->u.obj.fields[i - 1u];
                stack[top++] = (prof_work_t){
                    .key = m->key, .val = m->val, .key_len = m->key_len,
                    .is_member = true, ._pad = {0}
                };
            }
        } else if (item.val && item.val->kind == JEV_JSON_ARR) {
            size_t n = item.val->u.arr.len;
            if (top + n > cap) {
                while (top + n > cap) cap *= 2u;
                stack = (prof_work_t *)jev_xrealloc(stack, cap * sizeof(prof_work_t));
            }
            for (size_t i = n; i > 0u; i--) {
                stack[top++] = (prof_work_t){
                    .key = NULL, .val = item.val->u.arr.items[i - 1u], .key_len = 0u,
                    .is_member = false, ._pad = {0}
                };
            }
        }
    }
    free(stack);
    return ok;
}

static bool check_endpoint(const jev_json_t *value, jev_err_t *err) {
    if (!value) return true;
    if (value->kind != JEV_JSON_STR) {
        jev_err_set(err, 22, "Decision endpoint must be a string");
        return false;
    }
    if (!jev_dec_http_url_valid(value->u.s.ptr, value->u.s.len, true)) {
        jev_err_set(err, 22,
                    "Invalid decision target endpoint; credentials and URL query options are forbidden");
        return false;
    }
    return true;
}

static bool check_api(const jev_json_t *value, jev_err_t *err) {
    if (!value) return true;
    if (value->kind != JEV_JSON_STR) {
        jev_err_set(err, 22, "Decision API must be a known API string");
        return false;
    }
    if (!jev_dec_cfg_api_valid(jev_str_make(value->u.s.ptr, value->u.s.len))) {
        jev_err_set(err, 22, "Invalid decision target API");
        return false;
    }
    return true;
}

static bool check_target(const jev_json_t *value, jev_err_t *err) {
    static const char *const target_fields[] = {
        "provider",
        "api",
        "model",
        "endpoint",
        "allowLocal",
        "allowGenerated",
        "providerOptions",
        "temperature",
    };
    if (!jev_dec_prof_secret_free(32768u, value)) {
        jev_err_set(err, 22, "Decision targets must not contain credential or secret fields");
        return false;
    }
    const jev_json_member_t *fields = NULL;
    size_t len = 0u;
    if (!jev_dec_w_object(value, &fields, &len, err)) return false;
    if (!jev_dec_w_only(fields, len, target_fields,
                        sizeof(target_fields) / sizeof(target_fields[0]))) {
        jev_err_set(err, 22, "Unknown decision target field");
        return false;
    }
    const jev_json_t *prov_val = jev_dec_w_need(value, "provider", err);
    if (!prov_val) return false;
    jev_str_t provider;
    if (!jev_dec_w_string(prov_val, &provider, err)) return false;
    jev_dec_settings_t tmp;
    if (!jev_dec_cfg_preset(jev_dec_cfg_canonical(provider), &tmp, err)) return false;
    jev_dec_settings_free(&tmp);

    if (!jev_dec_wire_optional_string(jev_json_field(value, "provider"), 128u, err)) return false;
    if (!check_api(jev_json_field(value, "api"), err)) return false;
    if (!jev_dec_wire_optional_model(jev_json_field(value, "model"), err)) return false;
    if (!jev_dec_wire_optional_string(jev_json_field(value, "endpoint"), 4096u, err)) return false;
    if (!check_endpoint(jev_json_field(value, "endpoint"), err)) return false;
    if (!jev_dec_wire_optional_bool(jev_json_field(value, "allowLocal"), err)) return false;
    if (!jev_dec_wire_optional_bool(jev_json_field(value, "allowGenerated"), err)) return false;
    if (!jev_dec_wire_check_options(jev_json_field(value, "providerOptions"), err)) return false;
    if (!jev_dec_wire_optional_temperature(jev_json_field(value, "temperature"), err)) return false;
    return true;
}

bool jev_dec_prof_document(const jev_json_t *value, jev_dec_profiles_doc_t *out, jev_err_t *err) {
    static const char *const doc_fields[] = { "version", "defaultProfile", "profiles" };
    const jev_json_member_t *fields = NULL;
    size_t len = 0u;
    if (!jev_dec_w_object(value, &fields, &len, err)) return false;
    if (!jev_dec_w_only(fields, len, doc_fields, sizeof(doc_fields) / sizeof(doc_fields[0]))) {
        jev_err_set(err, 22, "Unknown decision profiles document field");
        return false;
    }
    const jev_json_t *ver_val = jev_dec_w_need(value, "version", err);
    if (!ver_val) return false;
    uint64_t v = 0u;
    if (!jev_dec_w_scalar(ver_val, 0u, 1u, &v, err)) return false;
    if (v != 1u) {
        jev_err_set(err, 22, "Decision profiles version must be 1");
        return false;
    }
    const jev_json_t *profs_val = jev_dec_w_need(value, "profiles", err);
    if (!profs_val) return false;
    const jev_json_member_t *entries = NULL;
    size_t entries_len = 0u;
    if (!jev_dec_w_object(profs_val, &entries, &entries_len, err)) return false;
    if (entries_len > 128u) {
        jev_err_set(err, 22, "Too many decision profiles");
        return false;
    }
    for (size_t i = 0u; i < entries_len; i++) {
        if (!check_name(jev_str_make(entries[i].key, entries[i].key_len), err)) return false;
        if (!check_target(entries[i].val, err)) return false;
    }
    jev_str_t dflt;
    if (!selector(jev_json_field(value, "defaultProfile"), &dflt, err)) return false;
    if (dflt.len > 0u && !jev_dec_w_field_n(profs_val, dflt.ptr, dflt.len)) {
        jev_err_set(err, 22, "Unknown default decision profile");
        return false;
    }
    jev_dec_profiles_doc_init(out);
    out->profiles = jev_json_clone(profs_val);
    out->default_profile = jev_str_dup(dflt);
    return true;
}

bool jev_dec_prof_read(const char *text, size_t len, jev_dec_profiles_doc_t *out, jev_err_t *err) {
    if (len == 0u) {
        jev_dec_profiles_doc_init(out);
        out->profiles = jev_json_obj();
        out->default_profile = jev_xstrdup("");
        return true;
    }
    jev_json_t *val = NULL;
    if (!jev_codec_read_with_limit(text, len, JEV_DEC_PROFILES_LIMIT, &val, err)) return false;
    bool ok = jev_dec_prof_document(val, out, err);
    jev_json_free(val);
    return ok;
}

jev_json_t *jev_dec_prof_missing(const jev_json_member_t *fields, size_t len,
                                 const jev_json_t *overrides) {
    jev_json_t *obj = jev_json_obj();
    for (size_t i = 0u; i < len; i++) {
        if (!jev_dec_w_field_n(overrides, fields[i].key, fields[i].key_len)) {
            jev_json_obj_push(obj, fields[i].key, fields[i].key_len, jev_json_clone(fields[i].val));
        }
    }
    return obj;
}

bool jev_dec_prof_merge(const jev_json_t *base, const jev_json_t *overrides,
                        jev_json_t **out, jev_err_t *err) {
    const jev_json_member_t *fields = NULL;
    size_t flen = 0u;
    const jev_json_member_t *extra = NULL;
    size_t elen = 0u;
    if (!jev_dec_w_object(base, &fields, &flen, err)) return false;
    if (!jev_dec_w_object(overrides, &extra, &elen, err)) return false;
    jev_json_t *res = jev_dec_prof_missing(fields, flen, overrides);
    for (size_t i = 0u; i < elen; i++) {
        jev_json_obj_push(res, extra[i].key, extra[i].key_len, jev_json_clone(extra[i].val));
    }
    *out = res;
    return true;
}

jev_json_t *jev_dec_prof_remove(const jev_json_member_t *fields, size_t len, const char *key) {
    size_t klen = key ? strlen(key) : 0u;
    jev_json_t *obj = jev_json_obj();
    for (size_t i = 0u; i < len; i++) {
        if (fields[i].key_len == klen && (klen == 0u || memcmp(fields[i].key, key, klen) == 0)) {
            continue;
        }
        jev_json_obj_push(obj, fields[i].key, fields[i].key_len, jev_json_clone(fields[i].val));
    }
    return obj;
}

static bool compatible(const jev_json_t *value, jev_str_t provider, jev_err_t *err) {
    if (!value) return true;
    if (value->kind != JEV_JSON_STR) {
        jev_err_set(err, 22, "Decision provider must be a string");
        return false;
    }
    jev_str_t a = jev_dec_cfg_canonical(jev_str_make(value->u.s.ptr, value->u.s.len));
    jev_str_t b = jev_dec_cfg_canonical(provider);
    if (!jev_str_eq(a, b)) {
        jev_err_set(err, 22, "Decision profile conflicts with explicit provider");
        return false;
    }
    return true;
}

static bool select_profile(jev_json_t *request, jev_str_t profile, const jev_json_t *entries_obj,
                           jev_dec_profiles_selected_t *out, jev_err_t *err) {
    if (profile.len == 0u) {
        jev_dec_profiles_selected_init(out);
        out->request = request;
        out->profile = jev_xstrdup("");
        return true;
    }
    if (!check_name(profile, err)) {
        jev_json_free(request);
        return false;
    }
    const jev_json_t *t = jev_dec_w_need_n(entries_obj, profile.ptr, profile.len, err);
    if (!t) {
        jev_json_free(request);
        return false;
    }
    const jev_json_t *prov_val = jev_dec_w_need(t, "provider", err);
    if (!prov_val) {
        jev_json_free(request);
        return false;
    }
    jev_str_t provider;
    if (!jev_dec_w_string(prov_val, &provider, err)) {
        jev_json_free(request);
        return false;
    }
    if (!compatible(jev_json_field(request, "provider"), provider, err)) {
        jev_json_free(request);
        return false;
    }
    jev_json_t *merged = NULL;
    bool ok = jev_dec_prof_merge(t, request, &merged, err);
    jev_json_free(request);
    if (!ok) return false;
    jev_dec_profiles_selected_init(out);
    out->request = merged;
    out->profile = jev_str_dup(profile);
    return true;
}

jev_str_t jev_dec_prof_choose_profile(jev_str_t explicit_prof, const jev_json_t *provider,
                                      jev_str_t ambient, jev_str_t dflt) {
    jev_str_t other = provider ? jev_str_make("", 0u) : jev_dec_cfg_fallback(ambient, dflt);
    return jev_dec_cfg_fallback(explicit_prof, other);
}

bool jev_dec_prof_apply_document(const jev_json_t *request, const jev_dec_profiles_doc_t *doc,
                                 jev_str_t ambient, jev_dec_profiles_selected_t *out,
                                 jev_err_t *err) {
    const jev_json_member_t *fields = NULL;
    size_t len = 0u;
    if (!jev_dec_w_object(request, &fields, &len, err)) return false;
    jev_str_t explicit_prof;
    if (!selector(jev_json_field(request, "profile"), &explicit_prof, err)) return false;
    jev_str_t dflt = jev_str_c(doc && doc->default_profile ? doc->default_profile : "");
    jev_str_t profile = jev_dec_prof_choose_profile(explicit_prof,
                                                    jev_json_field(request, "provider"),
                                                    ambient, dflt);
    jev_json_t *stripped = jev_dec_prof_remove(fields, len, "profile");
    const jev_json_t *entries = doc ? doc->profiles : NULL;
    return select_profile(stripped, profile, entries, out, err);
}

bool jev_dec_prof_apply(const jev_json_t *request, const char *text, size_t len,
                        jev_str_t ambient, jev_dec_profiles_selected_t *out, jev_err_t *err) {
    jev_dec_profiles_doc_t doc;
    if (!jev_dec_prof_read(text, len, &doc, err)) return false;
    bool ok = jev_dec_prof_apply_document(request, &doc, ambient, out, err);
    jev_dec_profiles_doc_free(&doc);
    return ok;
}
