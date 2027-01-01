#include "jev_decision.h"
#include "jev_jev.h"
#include "jev_sys.h"

#include <stdlib.h>
#include <string.h>

static const char *env_str(const char *name) {
    if (!name) return "";
    const char *v = getenv(name);
    return v ? v : "";
}

static uint64_t min_u64(uint64_t a, uint64_t b) {
    return a < b ? a : b;
}

static uint64_t elapsed_since(uint64_t started_ms) {
    uint64_t now = jev_sys_now_ms();
    return (now > started_ms) ? (now - started_ms) : UINT64_C(0);
}

static jev_dec_budget_t to_dec_budget(jev_budget_t b) {
    jev_dec_budget_t out = {
        .remaining = b.remaining,
        .evaluations = b.evaluations,
        .tokens = b.tokens,
        .limit = b.limit,
    };
    return out;
}

static jev_budget_t from_dec_budget(jev_dec_budget_t b) {
    jev_budget_t out = {
        .remaining = b.remaining,
        .evaluations = b.evaluations,
        .tokens = b.tokens,
        .limit = b.limit,
    };
    return out;
}

const char *jev_dec_credential_env(const char *name) {
    if (!name) return "";
    if (strcmp(name, "CLOUDFLARE_API_TOKEN") == 0) {
        const char *p = env_str("CLOUDFLARE_API_TOKEN");
        return p[0] != '\0' ? p : env_str("CLOUDFLARE_API_KEY");
    }
    if (strcmp(name, "GEMINI_API_KEY") == 0) {
        const char *p = env_str("GEMINI_API_KEY");
        return p[0] != '\0' ? p : env_str("GOOGLE_API_KEY");
    }
    return env_str(name);
}

static bool is_cancelled_flag(atomic_bool *cancelled) {
    return cancelled != NULL && atomic_load_explicit(cancelled, memory_order_seq_cst);
}

static bool resolve_decision_key(const jev_dec_settings_t *cfg,
                                 const char *credential, size_t credential_len,
                                 uint64_t left_ms,
                                 jev_buf_t *out_key, jev_err_t *err) {
    const char *inherited = jev_dec_credential_env(cfg->key_env);
    const char *command = env_str("DECISION_CREDENTIAL_COMMAND");
    jev_str_t key = jev_client_pick_model(
        jev_str_make(credential, credential_len),
        jev_str_c(inherited));
    const char *ep = cfg->endpoint ? cfg->endpoint : "";
    const char *auth = cfg->auth ? cfg->auth : "";
    bool anonymous = cfg->allow_local &&
                     strcmp(auth, "bearer") == 0 &&
                     jev_dec_http_is_local(ep, strlen(ep)) &&
                     key.len == 0u &&
                     command[0] == '\0';
    if (anonymous) {
        jev_buf_clear(out_key);
        return true;
    }
    return jev_resolve_credential(key.ptr, key.len, command, strlen(command),
                                  left_ms, out_key, err);
}

/* Takes ownership of `reply_val` when `reply_ok` is true. */
static jev_json_t *make_normalized(jev_dec_budget_t next_b,
                                   const char *reason,
                                   const jev_dec_prepared_target_t *prepared,
                                   const char *text, size_t text_len,
                                   jev_dec_usage_t usage,
                                   bool reply_ok,
                                   jev_json_t *reply_val,
                                   const jev_err_t *reply_err) {
    if (reply_ok) {
        jev_json_t *st = jev_dec_core_status(reply_val);
        jev_json_free(reply_val);
        jev_json_t *dec = jev_dec_core_decorate(st, next_b, reason);
        jev_json_free(st);
        return dec;
    }
    jev_json_t *inv = jev_dec_core_invalid_response(&prepared->config,
                                                    text, text_len,
                                                    usage, reply_err);
    jev_json_t *dec = jev_dec_core_decorate(inv, next_b, reason);
    jev_json_free(inv);
    return dec;
}

static bool eval_responded(jev_client_t *client,
                           jev_dec_budget_t b,
                           const jev_dec_prepared_target_t *prepared,
                           const char *text, size_t text_len,
                           uint16_t http_status,
                           jev_json_t **out_result) {
    const jev_dec_settings_t *cfg = &prepared->config;
    jev_str_t api_s = jev_str_c(cfg->api ? cfg->api : "");
    jev_str_t prov_s = jev_str_c(cfg->provider ? cfg->provider : "");
    jev_str_t model_s = jev_str_c(cfg->model ? cfg->model : "");

    jev_dec_counts_t counts = { .input = 0u, .output = 0u, .present = false, ._pad = {0} };
    jev_err_t tmp_err;
    jev_err_init(&tmp_err);
    bool counts_ok = jev_dec_wire_raw_usage(text, text_len, api_s, &counts, &tmp_err);
    jev_err_free(&tmp_err);
    jev_dec_usage_t usage = jev_dec_core_usage_of(counts_ok, &counts);

    jev_json_t *reply_val = NULL;
    jev_err_t reply_err;
    jev_err_init(&reply_err);
    bool reply_ok = false;
    if (http_status >= 200u && http_status < 300u) {
        reply_ok = jev_dec_wire_reply(text, text_len, prepared->request,
                                      prov_s, api_s, model_s,
                                      &reply_val, &reply_err);
    } else {
        jev_err_setf(&reply_err, (int32_t)http_status,
                     "decision HTTP status %u", (unsigned)http_status);
    }

    jev_dec_account_result_t acc = jev_dec_core_account(b, usage);
    client->budget = from_dec_budget(acc.budget);
    *out_result = make_normalized(acc.budget, acc.reason, prepared,
                                  text, text_len, usage,
                                  reply_ok, reply_val, &reply_err);
    jev_err_free(&reply_err);
    return true;
}

static bool eval_received(jev_client_t *client,
                          jev_dec_budget_t b,
                          const jev_dec_prepared_target_t *prepared,
                          bool ex_ok,
                          const jev_dec_http_exchange_t *ex,
                          const jev_err_t *ex_err,
                          jev_json_t **out_result,
                          jev_err_t *err) {
    if (!ex_ok) {
        client->budget = from_dec_budget(jev_dec_core_stop_budget(b));
        jev_err_clone(err, ex_err);
        return false;
    }

    uint16_t status = ex->status;
    jev_buf_t text;
    jev_buf_init(&text);
    bool utf8_ok = jev_codec_decode_utf8_with_limit(ex->bytes, ex->len,
                                                    JEV_DEC_CORE_LIMIT,
                                                    &text, err);
    if (!utf8_ok) {
        jev_buf_free(&text);
        client->budget = from_dec_budget(jev_dec_core_stop_budget(b));
        return false;
    }

    jev_json_t *inner = NULL;
    eval_responded(client, b, prepared, jev_buf_cstr(&text), text.len, status, &inner);
    jev_buf_free(&text);

    *out_result = jev_dec_core_with_http_status(inner, status);
    jev_json_free(inner);
    return true;
}

static bool eval_local_returned(jev_client_t *client,
                                jev_dec_budget_t b,
                                bool local_ok,
                                jev_json_t *value,
                                const jev_err_t *local_err,
                                jev_json_t **out_result,
                                jev_err_t *err) {
    if (!local_ok) {
        jev_json_free(value);
        client->budget = from_dec_budget(jev_dec_core_stop_budget(b));
        jev_err_clone(err, local_err);
        return false;
    }
    jev_dec_counts_t counts = { .input = 0u, .output = 0u, .present = false, ._pad = {0} };
    jev_err_t tmp_err;
    jev_err_init(&tmp_err);
    bool counts_ok = jev_dec_wire_maybe_usage(jev_json_field(value, "usage"),
                                              "input_tokens", "output_tokens",
                                              &counts, &tmp_err);
    jev_err_free(&tmp_err);
    jev_dec_usage_t u = jev_dec_core_usage_of(counts_ok, &counts);

    jev_dec_account_result_t acc = jev_dec_core_account(b, u);
    client->budget = from_dec_budget(acc.budget);

    jev_json_t *st = jev_dec_core_status(value);
    jev_json_free(value);
    *out_result = jev_dec_core_decorate(st, acc.budget, acc.reason);
    jev_json_free(st);
    return true;
}

bool jev_dec_evaluate(jev_client_t *client,
                      const char *request_json, size_t request_len,
                      const char *credential, size_t credential_len,
                      jev_http_client_t *cached,
                      jev_json_t **out_result, jev_err_t *err) {
    if (out_result) *out_result = NULL;
    uint64_t started = jev_sys_now_ms();
    uint64_t timeout = client->settings.timeout;
    jev_budget_t original = client->budget;

    jev_dec_prepared_target_t prepared;
    jev_dec_prepared_target_init(&prepared);
    if (!jev_dec_targets_resolve(request_json, request_len, &prepared, err)) {
        jev_dec_prepared_target_free(&prepared);
        return false;
    }

    jev_budget_t reservation;
    if (!jev_budget_reserve(original, &reservation)) {
        jev_dec_prepared_target_free(&prepared);
        jev_err_set(err, 1, "decision budget exhausted");
        return false;
    }

    uint64_t elapsed = elapsed_since(started);
    if (elapsed >= timeout) {
        jev_dec_prepared_target_free(&prepared);
        jev_err_set(err, 124, "decision deadline expired before credentials");
        return false;
    }
    uint64_t left = timeout - elapsed;

    jev_buf_t resolved_key;
    jev_buf_init(&resolved_key);
    if (!resolve_decision_key(&prepared.config, credential, credential_len,
                              left, &resolved_key, err)) {
        jev_buf_free(&resolved_key);
        jev_dec_prepared_target_free(&prepared);
        return false;
    }

    uint64_t elapsed2 = elapsed_since(started);
    if (elapsed2 >= timeout) {
        jev_buf_free(&resolved_key);
        jev_dec_prepared_target_free(&prepared);
        jev_err_set(err, 124, "decision deadline expired before dispatch");
        return false;
    }
    uint64_t dispatch_ms = timeout - elapsed2;

    const jev_dec_settings_t *cfg = &prepared.config;
    const char *api = cfg->api ? cfg->api : "";
    const char *provider = cfg->provider ? cfg->provider : "";
    const char *model = cfg->model ? cfg->model : "";
    const char *endpoint = cfg->endpoint ? cfg->endpoint : "";

    bool ok = false;
    if (strcmp(api, "llama-cpp") == 0) {
        jev_json_t *local_val = NULL;
        jev_err_t local_err;
        jev_err_init(&local_err);
        bool local_ok = jev_dec_local_evaluate(
            prepared.request,
            provider, strlen(provider),
            model, strlen(model),
            endpoint, strlen(endpoint),
            jev_buf_cstr(&resolved_key), resolved_key.len,
            dispatch_ms, cfg->allow_local, cached,
            &local_val, &local_err);
        ok = eval_local_returned(client, to_dec_budget(reservation),
                                 local_ok, local_val, &local_err,
                                 out_result, err);
        jev_err_free(&local_err);
    } else {
        jev_strvec_t extra;
        jev_strvec_init(&extra);
        jev_dec_wire_headers(prepared.request, jev_str_c(provider), jev_str_c(api), &extra);

        jev_dec_http_exchange_t ex;
        jev_dec_http_exchange_init(&ex);
        jev_err_t ex_err;
        jev_err_init(&ex_err);
        bool ex_ok = jev_dec_http_exchange_with(
            endpoint, strlen(endpoint),
            jev_buf_cstr(&resolved_key), resolved_key.len,
            prepared.body ? prepared.body : "", prepared.body_len,
            dispatch_ms, cfg->allow_local, cfg->auth,
            &extra, cached, &ex, &ex_err);
        jev_strvec_free(&extra);

        ok = eval_received(client, to_dec_budget(reservation), &prepared,
                           ex_ok, &ex, &ex_err, out_result, err);
        jev_dec_http_exchange_free(&ex);
        jev_err_free(&ex_err);
    }

    jev_buf_free(&resolved_key);
    jev_dec_prepared_target_free(&prepared);
    return ok;
}

bool jev_dec_evaluate_for(uint64_t scope_remaining,
                          jev_client_t *client,
                          const char *request_json, size_t request_len,
                          const char *credential, size_t credential_len,
                          uint64_t cap,
                          jev_http_client_t *cached,
                          jev_json_t **out_result, jev_err_t *err) {
    if (out_result) *out_result = NULL;
    uint64_t bounded = min_u64(cap, client->settings.timeout);
    if (bounded < UINT64_C(1) || bounded > UINT64_C(3600000)) {
        jev_err_set(err, 2, "timeout must be an integer within the operation limit");
        return false;
    }
    uint64_t ms = min_u64(scope_remaining, bounded);
    if (ms == UINT64_C(0)) {
        jev_err_set(err, 124, "scope deadline expired before decision");
        return false;
    }

    jev_settings_t orig_settings;
    jev_settings_clone(&client->settings, &orig_settings);
    client->settings.timeout = ms;
    bool ok = jev_dec_evaluate(client, request_json, request_len,
                               credential, credential_len, cached,
                               out_result, err);
    jev_settings_free(&client->settings);
    client->settings = orig_settings;
    return ok;
}

bool jev_dec_evaluate_prepared_concurrent(uint64_t started_ms,
                                          uint64_t ms,
                                          const jev_dec_prepared_target_t *prepared,
                                          const char *credential, size_t credential_len,
                                          const jev_dec_budget_sink_t *sink,
                                          jev_http_client_t *cached,
                                          jev_buf_t *out_encoded, jev_err_t *err) {
    return jev_dec_evaluate_prepared_concurrent_opts(
        started_ms, ms, prepared, credential, credential_len,
        sink, false, NULL, cached, out_encoded, err);
}

static const char *sink_account(const jev_dec_budget_sink_t *sink,
                                bool use_speculative,
                                jev_dec_usage_t usage,
                                jev_budget_t *out_b) {
    if (use_speculative && sink->account_speculative) {
        return sink->account_speculative(sink->ctx, usage, out_b);
    }
    return sink->account(sink->ctx, usage, out_b);
}

bool jev_dec_evaluate_prepared_concurrent_opts(uint64_t started_ms,
                                               uint64_t ms,
                                               const jev_dec_prepared_target_t *prepared,
                                               const char *credential, size_t credential_len,
                                               const jev_dec_budget_sink_t *sink,
                                               bool speculative,
                                               atomic_bool *cancelled,
                                               jev_http_client_t *cached,
                                               jev_buf_t *out_encoded, jev_err_t *err) {
    if (is_cancelled_flag(cancelled)) {
        jev_err_set(err, 130, "decision cancelled");
        return false;
    }

    jev_budget_t reserved_b;
    if (!sink->try_reserve(sink->ctx, &reserved_b)) {
        jev_err_set(err, 1, "decision budget exhausted");
        return false;
    }

    uint64_t elapsed = elapsed_since(started_ms);
    if (is_cancelled_flag(cancelled)) {
        sink->abort_before_dispatch(sink->ctx);
        jev_err_set(err, 130, "decision cancelled");
        return false;
    }
    if (elapsed >= ms) {
        sink->abort_before_dispatch(sink->ctx);
        jev_err_set(err, 124, "decision deadline expired before credentials");
        return false;
    }
    uint64_t left = ms - elapsed;

    const jev_dec_settings_t *cfg = &prepared->config;
    jev_buf_t resolved_key;
    jev_buf_init(&resolved_key);
    if (!resolve_decision_key(cfg, credential, credential_len, left, &resolved_key, err)) {
        sink->abort_before_dispatch(sink->ctx);
        jev_buf_free(&resolved_key);
        return false;
    }

    if (is_cancelled_flag(cancelled)) {
        sink->abort_before_dispatch(sink->ctx);
        jev_buf_free(&resolved_key);
        jev_err_set(err, 130, "decision cancelled");
        return false;
    }

    uint64_t elapsed2 = elapsed_since(started_ms);
    if (elapsed2 >= ms) {
        sink->abort_before_dispatch(sink->ctx);
        jev_buf_free(&resolved_key);
        jev_err_set(err, 124, "decision deadline expired before dispatch");
        return false;
    }
    uint64_t dispatch_ms = ms - elapsed2;

    const char *api = cfg->api ? cfg->api : "";
    const char *provider = cfg->provider ? cfg->provider : "";
    const char *model = cfg->model ? cfg->model : "";
    const char *endpoint = cfg->endpoint ? cfg->endpoint : "";

    jev_json_t *result_val = NULL;
    bool result_ok = false;

    if (strcmp(api, "llama-cpp") == 0) {
        jev_json_t *local_val = NULL;
        bool local_ok = jev_dec_local_evaluate(
            prepared->request,
            provider, strlen(provider),
            model, strlen(model),
            endpoint, strlen(endpoint),
            jev_buf_cstr(&resolved_key), resolved_key.len,
            dispatch_ms, cfg->allow_local, cached,
            &local_val, err);
        if (!local_ok) {
            if (!speculative && !is_cancelled_flag(cancelled)) {
                (void)sink->stop_budget(sink->ctx);
            }
            jev_json_free(local_val);
            result_ok = false;
        } else {
            jev_dec_counts_t counts = { .input = 0u, .output = 0u, .present = false, ._pad = {0} };
            jev_err_t tmp_err;
            jev_err_init(&tmp_err);
            bool counts_ok = jev_dec_wire_maybe_usage(jev_json_field(local_val, "usage"),
                                                      "input_tokens", "output_tokens",
                                                      &counts, &tmp_err);
            jev_err_free(&tmp_err);
            jev_dec_usage_t u = jev_dec_core_usage_of(counts_ok, &counts);

            jev_budget_t next_b;
            const char *reason = sink_account(sink, speculative || is_cancelled_flag(cancelled),
                                              u, &next_b);
            jev_json_t *st = jev_dec_core_status(local_val);
            jev_json_free(local_val);
            result_val = jev_dec_core_decorate(st, to_dec_budget(next_b), reason);
            jev_json_free(st);
            result_ok = true;
        }
    } else {
        jev_strvec_t extra;
        jev_strvec_init(&extra);
        jev_dec_wire_headers(prepared->request, jev_str_c(provider), jev_str_c(api), &extra);

        jev_dec_http_exchange_t ex;
        jev_dec_http_exchange_init(&ex);
        bool ex_ok = jev_dec_http_exchange_with(
            endpoint, strlen(endpoint),
            jev_buf_cstr(&resolved_key), resolved_key.len,
            prepared->body ? prepared->body : "", prepared->body_len,
            dispatch_ms, cfg->allow_local, cfg->auth,
            &extra, cached, &ex, err);
        jev_strvec_free(&extra);

        if (!ex_ok) {
            if (!speculative && !is_cancelled_flag(cancelled)) {
                (void)sink->stop_budget(sink->ctx);
            }
            jev_dec_http_exchange_free(&ex);
            result_ok = false;
        } else {
            uint16_t status = ex.status;
            jev_buf_t text;
            jev_buf_init(&text);
            bool utf8_ok = jev_codec_decode_utf8_with_limit(ex.bytes, ex.len,
                                                            JEV_DEC_CORE_LIMIT,
                                                            &text, err);
            jev_dec_http_exchange_free(&ex);
            if (!utf8_ok) {
                if (!speculative && !is_cancelled_flag(cancelled)) {
                    (void)sink->stop_budget(sink->ctx);
                }
                jev_buf_free(&text);
                result_ok = false;
            } else {
                jev_str_t api_s = jev_str_c(api);
                jev_str_t prov_s = jev_str_c(provider);
                jev_str_t model_s = jev_str_c(model);

                jev_dec_counts_t counts = { .input = 0u, .output = 0u, .present = false, ._pad = {0} };
                jev_err_t tmp_err;
                jev_err_init(&tmp_err);
                bool counts_ok = jev_dec_wire_raw_usage(jev_buf_cstr(&text), text.len,
                                                        api_s, &counts, &tmp_err);
                jev_err_free(&tmp_err);
                jev_dec_usage_t usage = jev_dec_core_usage_of(counts_ok, &counts);

                jev_json_t *reply_val = NULL;
                jev_err_t reply_err;
                jev_err_init(&reply_err);
                bool reply_ok = false;
                if (status >= 200u && status < 300u) {
                    reply_ok = jev_dec_wire_reply(jev_buf_cstr(&text), text.len,
                                                  prepared->request,
                                                  prov_s, api_s, model_s,
                                                  &reply_val, &reply_err);
                } else {
                    jev_err_setf(&reply_err, (int32_t)status,
                                 "decision HTTP status %u", (unsigned)status);
                }

                jev_budget_t next_b;
                const char *reason = sink_account(sink,
                                                  speculative || is_cancelled_flag(cancelled),
                                                  usage, &next_b);
                jev_json_t *inner = make_normalized(to_dec_budget(next_b), reason, prepared,
                                                    jev_buf_cstr(&text), text.len, usage,
                                                    reply_ok, reply_val, &reply_err);
                jev_err_free(&reply_err);
                jev_buf_free(&text);

                result_val = jev_dec_core_with_http_status(inner, status);
                jev_json_free(inner);
                result_ok = true;
            }
        }
    }

    jev_buf_free(&resolved_key);

    if (is_cancelled_flag(cancelled)) {
        jev_json_free(result_val);
        jev_err_set(err, 130, "decision cancelled");
        return false;
    }
    if (!result_ok) {
        jev_json_free(result_val);
        return false;
    }

    bool enc_ok = jev_dec_core_encode(result_val, out_encoded, err);
    jev_json_free(result_val);
    return enc_ok;
}
