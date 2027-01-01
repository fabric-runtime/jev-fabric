#include "jev_decision_core.h"

#include <stdlib.h>
#include <string.h>

const char *const JEV_DEC_APIS[JEV_DEC_API_COUNT] = {
    "system-one",
    "cloudflare",
    "openai-decisions",
    "gemini-decisions",
    "vercel-evaluate",
    "llama-cpp",
    "llama-system-one",
    "anthropic",
    "google",
};

const jev_dec_static_preset_t JEV_DEC_PRESETS[JEV_DEC_PRESET_COUNT] = {
    {
        .provider = "typesafe",
        .api = "system-one",
        .endpoint = "https://api.typesafe.ai/v1/systemone",
        .model = "jev-latest",
        .key_env = "TYPESAFE_API_KEY",
        .auth = "bearer",
    },
    {
        .provider = "subq",
        .api = "system-one",
        .endpoint = "https://api.subq.ai/v1/systemone",
        .model = "subq-snap-preview",
        .key_env = "SUBQ_API_KEY",
        .auth = "bearer",
    },
    {
        .provider = "openrouter",
        .api = "system-one",
        .endpoint = "https://openrouter.ai/api/v1/systemone",
        .model = "~typesafe/jev-latest",
        .key_env = "OPENROUTER_API_KEY",
        .auth = "bearer",
    },
    {
        .provider = "vercel",
        .api = "system-one",
        .endpoint = "https://ai-gateway.vercel.sh/typesafe/v1/systemone",
        .model = "typesafe-ai/jev",
        .key_env = "AI_GATEWAY_API_KEY",
        .auth = "bearer",
    },
    {
        .provider = "vercel-evaluate",
        .api = "vercel-evaluate",
        .endpoint = "https://ai-gateway.vercel.sh/v1/evaluate",
        .model = "typesafe-ai/jev",
        .key_env = "AI_GATEWAY_API_KEY",
        .auth = "bearer",
    },
    {
        .provider = "vercel-decisions",
        .api = "openai-decisions",
        .endpoint = "https://ai-gateway.vercel.sh/v1/decisions",
        .model = "openai/gpt-6-luna-decisions",
        .key_env = "AI_GATEWAY_API_KEY",
        .auth = "bearer",
    },
    {
        .provider = "openai",
        .api = "openai-decisions",
        .endpoint = "https://api.openai.com/v1/decisions",
        .model = "gpt-6-luna",
        .key_env = "OPENAI_API_KEY",
        .auth = "bearer",
    },
    {
        .provider = "gemini",
        .api = "gemini-decisions",
        .endpoint = "https://generativelanguage.googleapis.com/v1beta/decisions",
        .model = "gemini-decision-2",
        .key_env = "GEMINI_API_KEY",
        .auth = "google",
    },
    {
        .provider = "cloudflare-workers-ai",
        .api = "cloudflare",
        .endpoint = "",
        .model = "typesafe/jev",
        .key_env = "CLOUDFLARE_API_TOKEN",
        .auth = "bearer",
    },
    {
        .provider = "opencode",
        .api = "system-one",
        .endpoint = "https://opencode.ai/zen/v1/systemone",
        .model = "jev-1.13",
        .key_env = "OPENCODE_API_KEY",
        .auth = "bearer",
    },
    {
        .provider = "llama.cpp",
        .api = "llama-cpp",
        .endpoint = "http://127.0.0.1:8080",
        .model = "local",
        .key_env = "LLAMA_API_KEY",
        .auth = "bearer",
    },
    {
        .provider = "llama-system-one",
        .api = "llama-system-one",
        .endpoint = "http://127.0.0.1:8080/v1/systemone",
        .model = "local",
        .key_env = "LLAMA_API_KEY",
        .auth = "bearer",
    },
    {
        .provider = "anthropic",
        .api = "anthropic",
        .endpoint = "https://api.anthropic.com/v1/messages",
        .model = "claude-haiku-4-5-20251001",
        .key_env = "ANTHROPIC_API_KEY",
        .auth = "anthropic",
    },
    {
        .provider = "google",
        .api = "google",
        .endpoint = "",
        .model = "gemini-2.5-flash",
        .key_env = "GEMINI_API_KEY",
        .auth = "google",
    },
    {
        .provider = "custom",
        .api = "",
        .endpoint = "",
        .model = "",
        .key_env = "DECISION_API_KEY",
        .auth = "",
    },
};

void jev_dec_settings_init(jev_dec_settings_t *s) {
    if (!s) return;
    s->provider = NULL;
    s->api = NULL;
    s->endpoint = NULL;
    s->model = NULL;
    s->key_env = NULL;
    s->auth = NULL;
    s->allow_local = false;
    memset(s->_pad, 0, sizeof(s->_pad));
}

void jev_dec_settings_free(jev_dec_settings_t *s) {
    if (!s) return;
    free(s->provider);
    free(s->api);
    free(s->endpoint);
    free(s->model);
    free(s->key_env);
    free(s->auth);
    jev_dec_settings_init(s);
}

void jev_dec_settings_clone(const jev_dec_settings_t *src, jev_dec_settings_t *dst) {
    jev_dec_settings_init(dst);
    if (!src) return;
    dst->provider = jev_xstrdup(src->provider);
    dst->api = jev_xstrdup(src->api);
    dst->endpoint = jev_xstrdup(src->endpoint);
    dst->model = jev_xstrdup(src->model);
    dst->key_env = jev_xstrdup(src->key_env);
    dst->auth = jev_xstrdup(src->auth);
    dst->allow_local = src->allow_local;
}

jev_str_t jev_dec_cfg_fallback(jev_str_t value, jev_str_t other) {
    return value.len == 0u ? other : value;
}

static bool string_option(const jev_json_t *value, jev_str_t dflt, jev_str_t *out, jev_err_t *err) {
    if (!value) {
        *out = dflt;
        return true;
    }
    if (value->kind != JEV_JSON_STR) {
        jev_err_set(err, 22, "Decision option must be a string");
        return false;
    }
    if (value->u.s.len == 0u) {
        jev_err_set(err, 22, "Decision option must not be empty");
        return false;
    }
    *out = jev_str_make(value->u.s.ptr, value->u.s.len);
    return true;
}

static bool bool_option(const jev_json_t *value, bool *out, jev_err_t *err) {
    if (!value) {
        *out = false;
        return true;
    }
    if (value->kind != JEV_JSON_BOOL) {
        jev_err_set(err, 22, "Decision opt-in must be a boolean");
        return false;
    }
    *out = value->u.b;
    return true;
}

jev_str_t jev_dec_cfg_canonical(jev_str_t provider) {
    if (jev_str_eq_c(provider, "vercel-ai-gateway")) {
        return jev_str_c("vercel");
    }
    if (jev_str_eq_c(provider, "gemini-decisions") ||
        jev_str_eq_c(provider, "google-decisions")) {
        return jev_str_c("gemini");
    }
    return provider;
}

bool jev_dec_cfg_api_valid(jev_str_t api) {
    for (size_t i = 0u; i < JEV_DEC_API_COUNT; i++) {
        if (jev_str_eq_c(api, JEV_DEC_APIS[i])) return true;
    }
    return false;
}

const char *jev_dec_cfg_auth_for(jev_str_t api) {
    if (jev_str_eq_c(api, "anthropic")) return "anthropic";
    if (jev_str_eq_c(api, "google") || jev_str_eq_c(api, "gemini-decisions")) return "google";
    return "bearer";
}

bool jev_dec_cfg_preset(jev_str_t provider, jev_dec_settings_t *out, jev_err_t *err) {
    for (size_t i = 0u; i < JEV_DEC_PRESET_COUNT; i++) {
        if (jev_str_eq_c(provider, JEV_DEC_PRESETS[i].provider)) {
            jev_dec_settings_init(out);
            out->provider = jev_xstrdup(JEV_DEC_PRESETS[i].provider);
            out->api = jev_xstrdup(JEV_DEC_PRESETS[i].api);
            out->endpoint = jev_xstrdup(JEV_DEC_PRESETS[i].endpoint);
            out->model = jev_xstrdup(JEV_DEC_PRESETS[i].model);
            out->key_env = jev_xstrdup(JEV_DEC_PRESETS[i].key_env);
            out->auth = jev_xstrdup(JEV_DEC_PRESETS[i].auth);
            out->allow_local = false;
            return true;
        }
    }
    jev_err_set(err, 22, "Unknown decision provider");
    return false;
}

static bool is_hex(const char *s, size_t len) {
    for (size_t i = 0u; i < len; i++) {
        unsigned char b = (unsigned char)s[i];
        bool ok = (b >= '0' && b <= '9') ||
                  (b >= 'a' && b <= 'f') ||
                  (b >= 'A' && b <= 'F');
        if (!ok) return false;
    }
    return true;
}

static bool model_text(const char *s, size_t len) {
    for (size_t i = 0u; i < len; i++) {
        unsigned char b = (unsigned char)s[i];
        if (b < 32u || b == 127u) return false;
    }
    return true;
}

bool jev_dec_cfg_model_valid(jev_str_t model) {
    return model.len > 0u &&
           jev_text_cp_length(model.ptr, model.len) <= 256u &&
           model_text(model.ptr, model.len);
}

static jev_str_t cloud_alias(jev_str_t model) {
    if (jev_str_eq_c(model, "@cf/cloudflare/clef")) return jev_str_c("clef");
    if (jev_str_eq_c(model, "@cf/cloudflare/clef-flash")) return jev_str_c("clef-flash");
    return model;
}

jev_str_t jev_dec_cfg_canonical_model(jev_str_t model, jev_str_t api) {
    if (jev_str_eq_c(api, "cloudflare")) return cloud_alias(model);
    return model;
}

bool jev_dec_cfg_cloud_model(jev_str_t model) {
    return jev_str_eq_c(model, "clef") || jev_str_eq_c(model, "clef-flash");
}

static bool cloud_endpoint(jev_str_t model, jev_str_t account, bool known,
                           jev_buf_t *out, jev_err_t *err) {
    if (known) {
        jev_buf_append_c(out, "https://api.cloudflare.com/client/v4/accounts/");
        jev_buf_append_str(out, account);
        jev_buf_append_c(out, "/ai/run/@cf/cloudflare/");
        jev_buf_append_str(out, model);
        return true;
    }
    if (!jev_str_eq_c(model, "typesafe/jev")) {
        jev_err_set(err, 22, "Unknown Cloudflare model requires an explicit endpoint");
        return false;
    }
    jev_buf_append_c(out, "https://api.cloudflare.com/client/v4/accounts/");
    jev_buf_append_str(out, account);
    jev_buf_append_c(out, "/ai/run");
    return true;
}

static bool default_endpoint(jev_str_t provider, jev_str_t endpoint,
                             jev_str_t model, jev_str_t account,
                             jev_buf_t *out, jev_err_t *err) {
    if (jev_str_eq_c(provider, "cloudflare-workers-ai")) {
        if (jev_text_cp_length(account.ptr, account.len) != 32u ||
            !is_hex(account.ptr, account.len)) {
            jev_err_set(err, 22,
                        "CLOUDFLARE_ACCOUNT_ID must be a 32-character hexadecimal account ID");
            return false;
        }
        return cloud_endpoint(model, account, jev_dec_cfg_cloud_model(model), out, err);
    }
    if (jev_str_eq_c(provider, "google")) {
        if (!jev_dec_http_host_chars(model.ptr, model.len)) {
            jev_err_set(err, 22, "Invalid Google model path");
            return false;
        }
        jev_buf_append_c(out, "https://generativelanguage.googleapis.com/v1beta/models/");
        jev_buf_append_str(out, model);
        jev_buf_append_c(out, ":generateContent");
        return true;
    }
    jev_buf_append_str(out, endpoint);
    return true;
}

static bool images_present(const jev_json_t *value, bool *out, jev_err_t *err) {
    if (!value) {
        *out = false;
        return true;
    }
    if (value->kind != JEV_JSON_ARR) {
        jev_err_set(err, 22, "Decision images must be an array");
        return false;
    }
    *out = value->u.arr.len > 0u;
    return true;
}

static bool media_present(const jev_json_t *value, bool *out_image, bool *out_non_image,
                          jev_err_t *err) {
    *out_image = false;
    *out_non_image = false;
    if (!value) return true;
    if (value->kind != JEV_JSON_ARR) {
        jev_err_set(err, 22, "Decision media must be an array");
        return false;
    }
    for (size_t i = 0u; i < value->u.arr.len; i++) {
        const jev_json_t *item = value->u.arr.items[i];
        const jev_json_t *t = (item && item->kind == JEV_JSON_OBJ)
                                  ? jev_json_field(item, "type")
                                  : NULL;
        if (t && t->kind == JEV_JSON_STR &&
            t->u.s.len == 5u && memcmp(t->u.s.ptr, "image", 5u) == 0) {
            *out_image = true;
        } else {
            *out_non_image = true;
        }
    }
    return true;
}

static bool question_images_present(const jev_json_t *value) {
    if (!value || value->kind != JEV_JSON_OBJ) return false;
    for (size_t i = 0u; i < value->u.obj.len; i++) {
        const jev_json_t *q = value->u.obj.fields[i].val;
        if (q && q->kind == JEV_JSON_OBJ) {
            const jev_json_t *imgs = jev_json_field(q, "images");
            if (imgs && imgs->kind == JEV_JSON_ARR && imgs->u.arr.len > 0u) {
                return true;
            }
        }
    }
    return false;
}

bool jev_dec_cfg_image_capable(jev_str_t provider, jev_str_t api, jev_str_t model) {
    return (jev_str_eq_c(api, "cloudflare") && jev_dec_cfg_cloud_model(model)) ||
           jev_str_eq_c(api, "llama-system-one") ||
           (jev_str_eq_c(api, "system-one") &&
            (jev_str_eq_c(provider, "subq") || jev_str_eq_c(provider, "typesafe"))) ||
           (jev_str_eq_c(api, "openai-decisions") && !jev_str_eq_c(provider, "vercel-decisions")) ||
           jev_str_eq_c(api, "gemini-decisions") ||
           jev_str_eq_c(api, "anthropic") ||
           jev_str_eq_c(api, "google");
}

static bool check_temperature(const jev_json_t *value, jev_str_t api, jev_err_t *err) {
    if (!value) return true;
    if (value->kind != JEV_JSON_NUM) {
        jev_err_set(err, 22, "Decision temperature must be a number");
        return false;
    }
    if (jev_str_eq_c(api, "llama-cpp") || jev_str_eq_c(api, "google")) {
        return true;
    }
    jev_err_set(err, 22, "Temperature is unsupported by this decision transport");
    return false;
}

static bool check_provider_options(const jev_json_t *value, jev_str_t provider,
                                   jev_str_t api, jev_err_t *err) {
    static const char *const option_providers[] = {
        "openrouter",
        "vercel",
        "typesafe",
        "vercel-evaluate",
        "vercel-decisions",
    };
    static const char *const option_apis[] = {
        "vercel-evaluate",
        "anthropic",
        "google",
        "openai-decisions",
    };
    if (!value) return true;
    if (value->kind != JEV_JSON_OBJ) {
        jev_err_set(err, 22, "Decision providerOptions must be an object");
        return false;
    }
    for (size_t i = 0u; i < sizeof(option_providers) / sizeof(option_providers[0]); i++) {
        if (jev_str_eq_c(provider, option_providers[i])) return true;
    }
    for (size_t i = 0u; i < sizeof(option_apis) / sizeof(option_apis[0]); i++) {
        if (jev_str_eq_c(api, option_apis[i])) return true;
    }
    jev_err_set(err, 22, "providerOptions is unsupported by this decision transport");
    return false;
}

static bool custom_explicit(const jev_json_t *request, bool custom, jev_err_t *err) {
    if (!custom) return true;
    jev_str_t empty = jev_str_make("", 0u);
    jev_str_t api, model, endpoint;
    if (!string_option(jev_json_field(request, "api"), empty, &api, err)) return false;
    if (!string_option(jev_json_field(request, "model"), empty, &model, err)) return false;
    if (!string_option(jev_json_field(request, "endpoint"), empty, &endpoint, err)) return false;
    if (api.len == 0u || model.len == 0u || endpoint.len == 0u) {
        jev_err_set(err, 22, "custom requires explicit api, endpoint and model");
        return false;
    }
    return true;
}

bool jev_dec_cfg_vercel_endpoint(jev_str_t endpoint) {
    jev_str_t auth = jev_dec_http_authority(endpoint.ptr, endpoint.len);
    size_t lower_len = 0u;
    char *lower = jev_text_to_lower(auth.ptr, auth.len, &lower_len);
    size_t host_len = lower_len;
    for (size_t i = 0u; i < lower_len; i++) {
        if (lower[i] == ':') {
            host_len = i;
            break;
        }
    }
    bool match = (host_len == 20u && memcmp(lower, "ai-gateway.vercel.sh", 20u) == 0);
    free(lower);
    return match;
}

static bool configure_inner(const jev_json_t *request, const jev_dec_settings_t *settings,
                            jev_str_t model_env, jev_str_t endpoint_env, jev_str_t account,
                            jev_dec_settings_t *out, jev_err_t *err) {
    jev_str_t prov = jev_str_c(settings->provider);
    bool is_custom = jev_str_eq_c(prov, "custom");
    if (!custom_explicit(request, is_custom, err)) return false;

    jev_str_t api;
    if (!string_option(jev_json_field(request, "api"), jev_str_c(settings->api), &api, err)) {
        return false;
    }
    if (!jev_dec_cfg_api_valid(api)) {
        jev_err_set(err, 22, "Unknown decision API");
        return false;
    }
    if (!is_custom && !jev_str_eq_c(api, settings->api)) {
        jev_err_set(err, 22, "Decision API does not match provider preset");
        return false;
    }

    jev_str_t raw_model;
    if (!string_option(jev_json_field(request, "model"),
                       jev_dec_cfg_fallback(model_env, jev_str_c(settings->model)),
                       &raw_model, err)) {
        return false;
    }
    jev_str_t selected_model = jev_dec_cfg_canonical_model(raw_model, api);
    if (!jev_dec_cfg_model_valid(selected_model)) {
        jev_err_set(err, 22, "Invalid decision model");
        return false;
    }

    jev_str_t override_ep;
    if (!string_option(jev_json_field(request, "endpoint"), endpoint_env, &override_ep, err)) {
        return false;
    }
    jev_buf_t ep_buf;
    jev_buf_init(&ep_buf);
    if (override_ep.len == 0u) {
        if (!default_endpoint(prov, jev_str_c(settings->endpoint), selected_model, account,
                              &ep_buf, err)) {
            jev_buf_free(&ep_buf);
            return false;
        }
    } else {
        jev_buf_append_str(&ep_buf, override_ep);
    }

    bool allow_local = false;
    bool allow_generated = false;
    if (!bool_option(jev_json_field(request, "allowLocal"), &allow_local, err) ||
        !bool_option(jev_json_field(request, "allowGenerated"), &allow_generated, err)) {
        jev_buf_free(&ep_buf);
        return false;
    }

    jev_str_t ep_view = jev_buf_view(&ep_buf);
    if (!jev_dec_http_url_valid(ep_view.ptr, ep_view.len, allow_local)) {
        jev_buf_free(&ep_buf);
        jev_err_set(err, 22,
                    "Invalid decision endpoint; HTTP requires exact loopback and allowLocal:true");
        return false;
    }
    if ((jev_str_eq_c(api, "llama-cpp") || jev_str_eq_c(api, "llama-system-one")) && !allow_local) {
        jev_buf_free(&ep_buf);
        jev_err_set(err, 22, "Local decision APIs require allowLocal:true");
        return false;
    }
    if ((jev_str_eq_c(api, "anthropic") || jev_str_eq_c(api, "google")) && !allow_generated) {
        jev_buf_free(&ep_buf);
        jev_err_set(err, 22, "Generated decisions require allowGenerated:true");
        return false;
    }

    bool images = false;
    if (!images_present(jev_json_field(request, "images"), &images, err)) {
        jev_buf_free(&ep_buf);
        return false;
    }
    bool has_image = false;
    bool has_non_image = false;
    if (!media_present(jev_json_field(request, "media"), &has_image, &has_non_image, err)) {
        jev_buf_free(&ep_buf);
        return false;
    }
    if ((images || has_image) &&
        !(jev_dec_cfg_image_capable(prov, api, selected_model) &&
          !jev_dec_cfg_vercel_endpoint(ep_view))) {
        jev_buf_free(&ep_buf);
        jev_err_set(err, 22, "Images are unsupported by this decision transport");
        return false;
    }
    if (has_non_image && !jev_str_eq_c(api, "gemini-decisions")) {
        jev_buf_free(&ep_buf);
        jev_err_set(err, 22,
                    "Audio, video and document media are supported only by gemini-decisions");
        return false;
    }
    if (question_images_present(jev_json_field(request, "questions")) &&
        !(jev_str_eq_c(api, "openai-decisions") &&
          !jev_str_eq_c(prov, "vercel-decisions") &&
          !jev_dec_cfg_vercel_endpoint(ep_view))) {
        jev_buf_free(&ep_buf);
        jev_err_set(err, 22,
                    "Per-question images are supported only by direct openai-decisions");
        return false;
    }
    if (!check_temperature(jev_json_field(request, "temperature"), api, err) ||
        !check_provider_options(jev_json_field(request, "providerOptions"), prov, api, err)) {
        jev_buf_free(&ep_buf);
        return false;
    }

    jev_dec_settings_init(out);
    out->provider = jev_xstrdup(settings->provider);
    out->api = jev_str_dup(api);
    out->endpoint = jev_buf_take(&ep_buf, NULL);
    out->model = jev_str_dup(selected_model);
    out->key_env = jev_xstrdup(settings->key_env);
    out->auth = jev_xstrdup(jev_dec_cfg_auth_for(api));
    out->allow_local = allow_local;
    return true;
}

bool jev_dec_cfg_configure_explicit(const jev_json_t *request,
                                    const jev_dec_settings_t *settings,
                                    jev_str_t model_env, jev_str_t endpoint_env,
                                    jev_str_t account, const jev_json_t *explicit_provider,
                                    jev_dec_settings_t *out, jev_err_t *err) {
    if (!explicit_provider) {
        return configure_inner(request, settings, model_env, endpoint_env, account, out, err);
    }
    jev_str_t empty = jev_str_make("", 0u);
    return configure_inner(request, settings, empty, empty, account, out, err);
}

bool jev_dec_cfg_resolve(const jev_json_t *request,
                         jev_str_t provider_env, jev_str_t model_env,
                         jev_str_t endpoint_env, jev_str_t account,
                         jev_dec_settings_t *out, jev_err_t *err) {
    if (!jev_codec_validate_with_limit(request, 16777216u, err)) return false;
    if (!request || request->kind != JEV_JSON_OBJ) {
        jev_err_set(err, 22, "Decision request must be an object");
        return false;
    }
    jev_str_t provider;
    if (!string_option(jev_json_field(request, "provider"),
                       jev_dec_cfg_fallback(provider_env, jev_str_c("typesafe")),
                       &provider, err)) {
        return false;
    }
    jev_dec_settings_t settings;
    if (!jev_dec_cfg_preset(jev_dec_cfg_canonical(provider), &settings, err)) return false;
    bool ok = jev_dec_cfg_configure_explicit(request, &settings, model_env, endpoint_env,
                                             account, jev_json_field(request, "provider"),
                                             out, err);
    jev_dec_settings_free(&settings);
    return ok;
}

static char *discovery_endpoint(const char *provider, const char *endpoint, const char *model) {
    if (strcmp(provider, "cloudflare-workers-ai") == 0) {
        return jev_xstrdup("https://api.cloudflare.com/client/v4/accounts/{account}/ai/run");
    }
    if (strcmp(provider, "google") == 0) {
        jev_buf_t b;
        jev_buf_init(&b);
        jev_buf_append_c(&b, "https://generativelanguage.googleapis.com/v1beta/models/");
        jev_buf_append_c(&b, model);
        jev_buf_append_c(&b, ":generateContent");
        return jev_buf_take(&b, NULL);
    }
    return jev_xstrdup(endpoint);
}

static const char *image_support_str(const char *provider, const char *api) {
    if (strcmp(provider, "custom") == 0 ||
        strcmp(api, "cloudflare") == 0 ||
        strcmp(api, "llama-system-one") == 0) {
        return "model-dependent";
    }
    if (strcmp(provider, "openai") == 0 ||
        strcmp(provider, "subq") == 0 ||
        strcmp(provider, "typesafe") == 0 ||
        strcmp(api, "gemini-decisions") == 0 ||
        strcmp(api, "anthropic") == 0 ||
        strcmp(api, "google") == 0) {
        return "supported";
    }
    return "unsupported";
}

jev_json_t *jev_dec_cfg_descriptor(const jev_dec_static_preset_t *p) {
    jev_json_t *obj = jev_json_obj();
    char *ep = discovery_endpoint(p->provider, p->endpoint, p->model);
    jev_json_obj_push_c(obj, "provider", jev_json_str_c(p->provider));
    jev_json_obj_push_c(obj, "api", jev_json_str_c(p->api));
    jev_json_obj_push_c(obj, "defaultModel", jev_json_str_c(p->model));
    jev_json_obj_push_c(obj, "endpoint", jev_json_str_c(ep));
    jev_json_obj_push_c(obj, "credentialEnv", jev_json_str_c(p->key_env));
    jev_json_obj_push_c(obj, "imageSupport", jev_json_str_c(image_support_str(p->provider, p->api)));
    jev_json_obj_push_c(obj, "generated",
                        jev_json_bool(strcmp(p->api, "anthropic") == 0 ||
                                      strcmp(p->api, "google") == 0));
    free(ep);
    return obj;
}

jev_json_t *jev_dec_cfg_providers(void) {
    jev_json_t *arr = jev_json_arr();
    for (size_t i = 0u; i < JEV_DEC_PRESET_COUNT; i++) {
        jev_json_arr_push(arr, jev_dec_cfg_descriptor(&JEV_DEC_PRESETS[i]));
    }
    return arr;
}
