#include "jev_decision.h"
#include "jev_jev.h"
#include "jev_time_core.h"

#include <stdlib.h>

static bool target_file(const char *path,
                        const char *overrides, size_t overrides_len,
                        jev_buf_t *out, jev_err_t *err) {
    jev_buf_t text;
    jev_buf_init(&text);
    if (!jev_read_input_limit(path, JEV_DEC_CORE_LIMIT, &text, err)) {
        jev_buf_free(&text);
        return false;
    }
    bool ok = jev_dec_cli_request(jev_buf_cstr(&text), text.len,
                                  overrides ? overrides : "",
                                  overrides ? overrides_len : 0u,
                                  out, err);
    jev_buf_free(&text);
    return ok;
}

static bool decided(const char *req, size_t req_len,
                    uint64_t ms, uint64_t limit,
                    jev_buf_t *out, jev_err_t *err) {
    jev_client_t client;
    jev_client_init(&client);
    if (!jev_from_env(ms, UINT64_C(1), limit, &client, err)) {
        jev_client_free(&client);
        return false;
    }

    jev_http_client_t *http = NULL;
    jev_err_t tmp_err;
    jev_err_init(&tmp_err);
    if (!jev_http_client_new(getenv("CURL_CA_BUNDLE"), &http, &tmp_err)) {
        http = NULL;
    }
    jev_err_free(&tmp_err);

    jev_json_t *value = NULL;
    bool ok = jev_dec_evaluate(&client, req, req_len, "", 0u, http, &value, err);
    if (http) jev_http_client_free(http);
    jev_client_free(&client);
    if (!ok) {
        jev_json_free(value);
        return false;
    }

    bool enc_ok = jev_dec_core_encode(value, out, err);
    jev_json_free(value);
    return enc_ok;
}

bool jev_dec_cli_decide_flags_file(const char *timeout, size_t timeout_len,
                                   const char *path,
                                   const char *tokens, size_t tokens_len,
                                   const char *overrides, size_t overrides_len,
                                   jev_buf_t *out, jev_err_t *err) {
    uint32_t ms = 0u;
    uint32_t limit = 0u;
    bool ms_ok = jev_time_read_u32(timeout ? timeout : "", timeout ? timeout_len : 0u, &ms);
    bool lim_ok = jev_time_read_u32(tokens ? tokens : "", tokens ? tokens_len : 0u, &limit);
    if (!ms_ok || !lim_ok) {
        jev_err_set(err, 2, "decision timeout and token limit must be integers");
        return false;
    }

    jev_buf_t req;
    jev_buf_init(&req);
    if (!target_file(path, overrides, overrides_len, &req, err)) {
        jev_buf_free(&req);
        return false;
    }
    bool ok = decided(jev_buf_cstr(&req), req.len, (uint64_t)ms, (uint64_t)limit, out, err);
    jev_buf_free(&req);
    return ok;
}

bool jev_dec_cli_decide_file(const char *timeout, size_t timeout_len,
                             const char *path,
                             const char *tokens, size_t tokens_len,
                             bool has_tokens,
                             jev_buf_t *out, jev_err_t *err) {
    uint32_t ms = 0u;
    uint32_t limit = 100000u;
    bool ms_ok = jev_time_read_u32(timeout ? timeout : "", timeout ? timeout_len : 0u, &ms);
    bool lim_ok = has_tokens
        ? jev_time_read_u32(tokens ? tokens : "", tokens ? tokens_len : 0u, &limit)
        : true;
    if (!ms_ok || !lim_ok) {
        jev_err_set(err, 2, "decision timeout and token limit must be integers");
        return false;
    }

    jev_buf_t req;
    jev_buf_init(&req);
    if (!jev_read_input_limit(path, JEV_DEC_CORE_LIMIT, &req, err)) {
        jev_buf_free(&req);
        return false;
    }
    bool ok = decided(jev_buf_cstr(&req), req.len, (uint64_t)ms, (uint64_t)limit, out, err);
    jev_buf_free(&req);
    return ok;
}

bool jev_dec_cli_resolve_decision_file(const char *path,
                                       const char *overrides, size_t overrides_len,
                                       jev_buf_t *out, jev_err_t *err) {
    jev_buf_t req;
    jev_buf_init(&req);
    if (!target_file(path, overrides, overrides_len, &req, err)) {
        jev_buf_free(&req);
        return false;
    }
    bool ok = jev_dec_targets_offline(jev_buf_cstr(&req), req.len, out, err);
    jev_buf_free(&req);
    return ok;
}

bool jev_dec_cli_validate_decision_file(const char *path,
                                        jev_buf_t *out, jev_err_t *err) {
    jev_buf_t text;
    jev_buf_init(&text);
    if (!jev_read_input_limit(path, JEV_DEC_CORE_LIMIT, &text, err)) {
        jev_buf_free(&text);
        return false;
    }
    jev_json_t *value = NULL;
    bool ok = jev_dec_wire_request(jev_buf_cstr(&text), text.len, &value, err);
    jev_buf_free(&text);
    if (!ok) {
        jev_json_free(value);
        return false;
    }
    bool enc_ok = jev_dec_core_encode(value, out, err);
    jev_json_free(value);
    return enc_ok;
}

bool jev_dec_cli_decision_providers(jev_buf_t *out, jev_err_t *err) {
    jev_json_t *provs = jev_dec_cfg_providers();
    bool ok = jev_codec_encode(provs, out, err);
    jev_json_free(provs);
    return ok;
}
