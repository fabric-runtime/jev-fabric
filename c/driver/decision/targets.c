#include "jev_decision.h"
#include "jev_jev.h"

#include <stdlib.h>
#include <string.h>

static const char *env_str(const char *name) {
    if (!name) return "";
    const char *v = getenv(name);
    return v ? v : "";
}

bool jev_dec_targets_profiles_source(jev_buf_t *out, jev_err_t *err) {
    jev_buf_clear(out);
    const char *inline_doc = getenv("DECISION_PROFILES");
    if (inline_doc != NULL) {
        size_t len = strlen(inline_doc);
        if (len == 0u) {
            jev_err_set(err, 22, "Configured decision profiles document is empty");
            return false;
        }
        jev_buf_append(out, inline_doc, len);
        return true;
    }

    const char *path = env_str("DECISION_PROFILES_FILE");
    if (path[0] == '\0') {
        return true;
    }

    if (!jev_read_input_limit(path, JEV_DEC_PROFILES_LIMIT, out, err)) {
        return false;
    }
    if (out->len == 0u) {
        jev_err_set(err, 22, "Configured decision profiles document is empty");
        return false;
    }
    return true;
}

void jev_dec_targets_ambient_from_env(jev_dec_ambient_t *out) {
    if (!out) return;
    out->selector = env_str("DECISION_PROFILE");
    out->provider = env_str("DECISION_PROVIDER");
    out->model = env_str("DECISION_MODEL");
    out->endpoint = env_str("DECISION_ENDPOINT");
    out->account = env_str("CLOUDFLARE_ACCOUNT_ID");
}

bool jev_dec_targets_resolve(const char *text, size_t text_len,
                             jev_dec_prepared_target_t *out,
                             jev_err_t *err) {
    jev_buf_t profiles;
    jev_buf_init(&profiles);
    if (!jev_dec_targets_profiles_source(&profiles, err)) {
        jev_buf_free(&profiles);
        return false;
    }
    jev_dec_ambient_t ambient;
    jev_dec_targets_ambient_from_env(&ambient);
    bool ok = jev_dec_target_resolve_with(text ? text : "", text ? text_len : 0u,
                                          jev_buf_cstr(&profiles), profiles.len,
                                          &ambient, out, err);
    jev_buf_free(&profiles);
    return ok;
}

bool jev_dec_targets_offline(const char *text, size_t text_len,
                             jev_buf_t *out, jev_err_t *err) {
    jev_dec_prepared_target_t ready;
    jev_dec_prepared_target_init(&ready);
    if (!jev_dec_targets_resolve(text, text_len, &ready, err)) {
        jev_dec_prepared_target_free(&ready);
        return false;
    }
    jev_json_t *res = jev_dec_target_resolution(&ready);
    jev_dec_prepared_target_free(&ready);
    bool ok = jev_codec_encode_with_limit(res, JEV_DEC_TARGETS_LIMIT, out, err);
    jev_json_free(res);
    return ok;
}
