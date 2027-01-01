#include "jev_decision_core.h"

#include <stdlib.h>
#include <string.h>

void jev_dec_prepared_target_init(jev_dec_prepared_target_t *t) {
    if (!t) return;
    jev_dec_settings_init(&t->config);
    t->request = NULL;
    t->body = NULL;
    t->body_len = 0u;
    t->profile = NULL;
}

void jev_dec_prepared_target_free(jev_dec_prepared_target_t *t) {
    if (!t) return;
    jev_dec_settings_free(&t->config);
    jev_json_free(t->request);
    free(t->body);
    free(t->profile);
    jev_dec_prepared_target_init(t);
}

static bool build_body(const jev_json_t *request, jev_str_t api, jev_str_t model,
                       jev_buf_t *out, jev_err_t *err) {
    if (jev_str_eq_c(api, "llama-cpp")) {
        return jev_dec_local_preflight(request, err);
    }
    return jev_dec_wire_body(request, api, model, out, err);
}

bool jev_dec_target_resolve_with(const char *text, size_t text_len,
                                 const char *profiles_text, size_t profiles_len,
                                 const jev_dec_ambient_t *ambient,
                                 jev_dec_prepared_target_t *out, jev_err_t *err) {
    jev_str_t sel = jev_str_c(ambient && ambient->selector ? ambient->selector : "");
    jev_str_t prov = jev_str_c(ambient && ambient->provider ? ambient->provider : "");
    jev_str_t mod = jev_str_c(ambient && ambient->model ? ambient->model : "");
    jev_str_t ep = jev_str_c(ambient && ambient->endpoint ? ambient->endpoint : "");
    jev_str_t acc = jev_str_c(ambient && ambient->account ? ambient->account : "");

    jev_json_t *req = NULL;
    if (!jev_codec_read_with_limit(text, text_len, JEV_DEC_TARGETS_LIMIT, &req, err)) {
        return false;
    }

    jev_dec_profiles_selected_t selected;
    if (!jev_dec_prof_apply(req, profiles_text, profiles_len, sel, &selected, err)) {
        jev_json_free(req);
        return false;
    }
    jev_json_free(req);

    jev_json_t *checked = NULL;
    if (!jev_dec_wire_validate_request(selected.request, &checked, err)) {
        jev_dec_profiles_selected_free(&selected);
        return false;
    }

    jev_dec_settings_t cfg;
    if (!jev_dec_cfg_resolve(checked, prov, mod, ep, acc, &cfg, err)) {
        jev_json_free(checked);
        jev_dec_profiles_selected_free(&selected);
        return false;
    }

    jev_json_t *prov_override = jev_json_obj();
    jev_json_obj_push_c(prov_override, "provider", jev_json_str_c(cfg.provider));
    jev_json_t *effective = NULL;
    bool ok = jev_dec_prof_merge(checked, prov_override, &effective, err);
    jev_json_free(prov_override);
    jev_json_free(checked);
    if (!ok) {
        jev_dec_settings_free(&cfg);
        jev_dec_profiles_selected_free(&selected);
        return false;
    }

    jev_buf_t body_buf;
    jev_buf_init(&body_buf);
    if (!build_body(effective, jev_str_c(cfg.api), jev_str_c(cfg.model), &body_buf, err)) {
        jev_buf_free(&body_buf);
        jev_json_free(effective);
        jev_dec_settings_free(&cfg);
        jev_dec_profiles_selected_free(&selected);
        return false;
    }

    jev_dec_prepared_target_init(out);
    out->config = cfg;
    out->request = effective;
    out->body = jev_buf_take(&body_buf, &out->body_len);
    out->profile = jev_xstrdup(selected.profile ? selected.profile : "");
    jev_dec_profiles_selected_free(&selected);
    return true;
}

static const char *target_image_support(jev_str_t provider, jev_str_t api,
                                        jev_str_t model, jev_str_t endpoint) {
    if (jev_dec_cfg_vercel_endpoint(endpoint) ||
        !jev_dec_cfg_image_capable(provider, api, model)) {
        return "unsupported";
    }
    if (jev_str_eq_c(api, "llama-system-one")) {
        return "model-dependent";
    }
    return "supported";
}

jev_json_t *jev_dec_target_resolution(const jev_dec_prepared_target_t *ready) {
    const jev_dec_settings_t *cfg = &ready->config;
    jev_json_t *target = jev_json_obj();
    jev_json_obj_push_c(target, "provider", jev_json_str_c(cfg->provider));
    jev_json_obj_push_c(target, "api", jev_json_str_c(cfg->api));
    jev_json_obj_push_c(target, "model", jev_json_str_c(cfg->model));
    jev_json_obj_push_c(target, "endpoint", jev_json_str_c(cfg->endpoint));
    jev_json_obj_push_c(target, "allowLocal", jev_json_bool(cfg->allow_local));
    jev_json_obj_push_c(target, "allowGenerated",
                        jev_json_bool(jev_dec_local_enabled(
                            jev_json_field(ready->request, "allowGenerated"))));
    const jev_json_t *po = jev_json_field(ready->request, "providerOptions");
    if (po) jev_json_obj_push_c(target, "providerOptions", jev_json_clone(po));
    const jev_json_t *temp = jev_json_field(ready->request, "temperature");
    if (temp) jev_json_obj_push_c(target, "temperature", jev_json_clone(temp));

    jev_json_t *cred = jev_json_obj();
    jev_json_obj_push_c(cred, "env", jev_json_str_c(cfg->key_env));
    jev_json_obj_push_c(cred, "resolved", jev_json_bool(false));

    jev_json_t *out = jev_json_obj();
    jev_json_obj_push_c(out, "target", target);
    jev_json_obj_push_c(out, "credential", cred);
    jev_json_obj_push_c(out, "imageSupport",
                        jev_json_str_c(target_image_support(jev_str_c(cfg->provider),
                                                            jev_str_c(cfg->api),
                                                            jev_str_c(cfg->model),
                                                            jev_str_c(cfg->endpoint))));
    jev_json_obj_push_c(out, "generated",
                        jev_json_bool(strcmp(cfg->api, "anthropic") == 0 ||
                                      strcmp(cfg->api, "google") == 0));
    if (ready->profile && ready->profile[0] != '\0') {
        jev_json_obj_push_c(out, "profile", jev_json_str_c(ready->profile));
    }
    return out;
}
