#if !defined(_WIN32)
#  if defined(__APPLE__)
#    ifndef _DARWIN_C_SOURCE
#      define _DARWIN_C_SOURCE 1
#    endif
#  else
#    ifndef _POSIX_C_SOURCE
#      define _POSIX_C_SOURCE 200809L
#    endif
#  endif
#endif

#include "jev_jev.h"
#include "jev_cli_core.h"
#include "jev_decision.h"
#include "jev_proc.h"
#include "jev_sys.h"
#include "jev_text.h"
#include "jev_time_core.h"
#include "jev_wire.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
typedef CRITICAL_SECTION jev_mutex_t;
typedef CONDITION_VARIABLE jev_cond_t;

static void jev_mutex_init(jev_mutex_t *m) { InitializeCriticalSection(m); }
static void jev_mutex_destroy(jev_mutex_t *m) { DeleteCriticalSection(m); }
static void jev_mutex_lock(jev_mutex_t *m) { EnterCriticalSection(m); }
static void jev_mutex_unlock(jev_mutex_t *m) { LeaveCriticalSection(m); }
static void jev_cond_init(jev_cond_t *c) { InitializeConditionVariable(c); }
static void jev_cond_destroy(jev_cond_t *c) { (void)c; }
static void jev_cond_signal(jev_cond_t *c) { WakeConditionVariable(c); }
static void jev_cond_wait_ms(jev_cond_t *c, jev_mutex_t *m, uint64_t wait_ms) {
    DWORD ms = (wait_ms > 60000u) ? 60000u : (DWORD)wait_ms;
    (void)SleepConditionVariableCS(c, m, ms);
}
#else
#  include <pthread.h>
#  include <time.h>
typedef pthread_mutex_t jev_mutex_t;
typedef pthread_cond_t jev_cond_t;

static void jev_mutex_init(jev_mutex_t *m) { (void)pthread_mutex_init(m, NULL); }
static void jev_mutex_destroy(jev_mutex_t *m) { (void)pthread_mutex_destroy(m); }
static void jev_mutex_lock(jev_mutex_t *m) { (void)pthread_mutex_lock(m); }
static void jev_mutex_unlock(jev_mutex_t *m) { (void)pthread_mutex_unlock(m); }
static void jev_cond_init(jev_cond_t *c) { (void)pthread_cond_init(c, NULL); }
static void jev_cond_destroy(jev_cond_t *c) { (void)pthread_cond_destroy(c); }
static void jev_cond_signal(jev_cond_t *c) { (void)pthread_cond_signal(c); }
static void jev_cond_wait_ms(jev_cond_t *c, jev_mutex_t *m, uint64_t wait_ms) {
    uint64_t slice = (wait_ms > UINT64_C(1000)) ? UINT64_C(1000) : wait_ms;
    struct timespec ts;
    (void)clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t add_sec = slice / UINT64_C(1000);
    uint64_t add_nsec = (slice % UINT64_C(1000)) * UINT64_C(1000000);
    ts.tv_sec += (time_t)add_sec;
    ts.tv_nsec += (long)add_nsec;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    (void)pthread_cond_timedwait(c, m, &ts);
}
#endif

static const char *env_str(const char *name) {
    if (!name) return "";
    const char *v = getenv(name);
    return v ? v : "";
}

static uint64_t elapsed_since(uint64_t started_ms) {
    uint64_t now = jev_sys_now_ms();
    return (now > started_ms) ? (now - started_ms) : UINT64_C(0);
}

static uint64_t min_u64(uint64_t a, uint64_t b) {
    return a < b ? a : b;
}

static uint64_t sat_sub_u64(uint64_t a, uint64_t b) {
    return (a > b) ? (a - b) : UINT64_C(0);
}

/* =========================================================================
 * Bounded UTF-8 input files (src/jev/input.ts)
 * ========================================================================= */

#if !defined(_WIN32)
bool jev_read_input_limit(const char *path, size_t limit,
                          jev_buf_t *out, jev_err_t *err) {
    const char *argv[3] = { "/bin/cat", "--", path ? path : "" };
    jev_proc_raw_t raw;
    memset(&raw, 0, sizeof(raw));
    jev_err_t tmp_err;
    jev_err_init(&tmp_err);
    bool ok = jev_proc_capture(argv, NULL, 3u, NULL, 0u,
                               UINT64_C(5000), limit,
                               NULL, 0u, false, NULL,
                               &raw, &tmp_err);
    jev_err_free(&tmp_err);
    if (!ok) {
        jev_proc_raw_free(&raw);
        jev_err_set(err, 1, "Unable to read input file");
        return false;
    }
    if (raw.code != 0 || raw.flags != 0u) {
        jev_proc_raw_free(&raw);
        jev_err_set(err, 1, "Unable to read bounded UTF-8 input file");
        return false;
    }
    bool decoded = jev_codec_decode_utf8_with_limit(raw.stdout_bytes, raw.stdout_len,
                                                    limit, out, err);
    jev_proc_raw_free(&raw);
    return decoded;
}
#else
bool jev_read_input_limit(const char *path, size_t limit,
                          jev_buf_t *out, jev_err_t *err) {
    if (!path) {
        jev_err_set(err, 1, "Unable to read bounded UTF-8 input file");
        return false;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        jev_err_set(err, 1, "Unable to read bounded UTF-8 input file");
        return false;
    }
    jev_buf_t raw;
    jev_buf_init(&raw);
    uint8_t chunk[8192];
    bool io_err = false;
    for (;;) {
        size_t want = sizeof(chunk);
        size_t remaining = (limit + 1u) - raw.len;
        if (want > remaining) want = remaining;
        if (want == 0u) break;
        size_t n = fread(chunk, 1u, want, f);
        if (n > 0u) {
            jev_buf_append(&raw, chunk, n);
        }
        if (n < want) {
            if (ferror(f)) io_err = true;
            break;
        }
    }
    (void)fclose(f);
    if (io_err || raw.len > limit) {
        jev_buf_free(&raw);
        jev_err_set(err, 1, "Unable to read bounded UTF-8 input file");
        return false;
    }
    bool decoded = jev_codec_decode_utf8_with_limit((const uint8_t *)raw.data, raw.len,
                                                    limit, out, err);
    jev_buf_free(&raw);
    return decoded;
}
#endif

bool jev_read_input(const char *path, jev_buf_t *out, jev_err_t *err) {
    return jev_read_input_limit(path, JEV_READ_LIMIT, out, err);
}

/* =========================================================================
 * Credentials (src/jev/credentials.ts)
 * ========================================================================= */

bool jev_resolve_credential(const char *key, size_t key_len,
                            const char *command, size_t command_len,
                            uint64_t timeout_ms,
                            jev_buf_t *out_key, jev_err_t *err) {
    const char *k = key ? key : "";
    size_t klen = key ? key_len : 0u;
    if (jev_text_trim(k, klen).len > 0u) {
        return jev_http_check_credential(k, klen, out_key, err);
    }
    const char *cmd = command ? command : "";
    size_t clen = command ? command_len : 0u;
    if (clen == 0u) {
        jev_err_set(err, 1, "Missing provider key or JEV_CREDENTIAL_COMMAND");
        return false;
    }
    jev_strvec_t argv;
    jev_strvec_init(&argv);
    if (!jev_http_cred_command(cmd, clen, &argv, err)) {
        jev_strvec_free(&argv);
        return false;
    }
    jev_proc_raw_t raw;
    memset(&raw, 0, sizeof(raw));
    jev_err_t cap_err;
    jev_err_init(&cap_err);
    uint64_t cap_timeout = min_u64(timeout_ms, JEV_COMMAND_TIMEOUT_MS);
    bool started = jev_proc_capture((const char *const *)argv.items, argv.lens, argv.len,
                                    NULL, 0u, cap_timeout, JEV_CRED_OUTPUT_LIMIT,
                                    NULL, 0u, false, NULL, &raw, &cap_err);
    bool ok = jev_http_cred_captured(started, raw.code, raw.flags,
                                     raw.stdout_bytes, raw.stdout_len,
                                     out_key, err);
    jev_err_free(&cap_err);
    jev_proc_raw_free(&raw);
    jev_strvec_free(&argv);
    return ok;
}

/* =========================================================================
 * HTTPS POST (src/jev/http.ts)
 * ========================================================================= */

static bool post_exec(jev_str_t url, jev_str_t key, jev_str_t body,
                      uint64_t timeout_ms, jev_buf_t *out_bytes, jev_err_t *err) {
    jev_http_request_t plan = { .config = NULL, .config_len = 0u, .timeout = 0u };
    if (!jev_http_request(url, key, body, timeout_ms, &plan, err)) {
        return false;
    }
    jev_proc_raw_t raw;
    memset(&raw, 0, sizeof(raw));
    jev_err_t cap_err;
    jev_err_init(&cap_err);
    bool started = jev_proc_capture(JEV_HTTP_ARGV, NULL, JEV_HTTP_ARGV_COUNT,
                                    (const uint8_t *)plan.config, plan.config_len,
                                    plan.timeout, JEV_HTTP_CAPTURE_LIMIT,
                                    NULL, 0u, false, NULL, &raw, &cap_err);
    bool ok = jev_http_captured(started, raw.code, raw.flags,
                                raw.stdout_bytes, raw.stdout_len,
                                out_bytes, err);
    jev_err_free(&cap_err);
    jev_proc_raw_free(&raw);
    jev_http_request_free(&plan);
    return ok;
}

static bool post_pooled(jev_str_t url, jev_str_t key, jev_str_t body,
                        uint64_t timeout_ms, jev_http_client_t *cached_client,
                        uint16_t *out_status, jev_buf_t *out_body) {
    const char *ca = getenv("CURL_CA_BUNDLE");
    jev_http_client_t *owned = NULL;
    jev_http_client_t *client = NULL;
    if (cached_client && jev_http_client_matches_ca_bundle(cached_client, ca)) {
        client = cached_client;
    } else {
        jev_err_t tmp_err;
        jev_err_init(&tmp_err);
        bool ok = jev_http_client_new(ca, &owned, &tmp_err);
        jev_err_free(&tmp_err);
        if (!ok || !owned) {
            return false;
        }
        client = owned;
    }

    char *url_cstr = jev_xstrndup(url.ptr, url.len);
    jev_buf_t auth_buf;
    jev_buf_init_cap(&auth_buf, 7u + key.len);
    jev_buf_append_c(&auth_buf, "Bearer ");
    jev_buf_append(&auth_buf, key.ptr, key.len);

    const jev_http_header_t headers[3] = {
        { .name = "Content-Type",    .value = "application/json" },
        { .name = "Accept-Encoding", .value = "identity" },
        { .name = "Authorization",   .value = jev_buf_cstr(&auth_buf) },
    };

    jev_err_t req_err;
    jev_err_init(&req_err);
    bool ok = jev_http_client_post_bounded(client, url_cstr, headers, 3u,
                                           body.ptr, body.len,
                                           timeout_ms, JEV_HTTP_BODY_LIMIT,
                                           out_status, out_body, &req_err);
    jev_err_free(&req_err);
    jev_buf_free(&auth_buf);
    free(url_cstr);
    if (owned) jev_http_client_free(owned);
    return ok;
}

bool jev_post_https(const char *url, size_t url_len,
                    const char *key, size_t key_len,
                    const char *body, size_t body_len,
                    uint64_t timeout_ms,
                    jev_http_client_t *cached_client,
                    jev_buf_t *out_bytes, jev_err_t *err) {
    const char *raw_mode = env_str("JEV_FABRIC_HTTP");
    jev_http_transport_t mode = JEV_TRANSPORT_AUTO;
    if (!jev_http_transport_parse(raw_mode, strlen(raw_mode), &mode, err)) {
        return false;
    }
    jev_str_t url_s = jev_str_make(url, url_len);
    jev_str_t key_s = jev_str_make(key, key_len);
    jev_str_t body_s = jev_str_make(body, body_len);

    if (mode == JEV_TRANSPORT_EXEC || !jev_http_valid(url_s, key_s, body_s, timeout_ms)) {
        return post_exec(url_s, key_s, body_s, timeout_ms, out_bytes, err);
    }

    uint16_t status = 0u;
    jev_buf_t resp_body;
    jev_buf_init(&resp_body);
    if (!post_pooled(url_s, key_s, body_s, timeout_ms, cached_client, &status, &resp_body)) {
        jev_buf_free(&resp_body);
        jev_http_transport_failed(err);
        return false;
    }
    bool ok = jev_http_pooled_status(status, (const uint8_t *)resp_body.data, resp_body.len,
                                     out_bytes, err);
    jev_buf_free(&resp_body);
    return ok;
}

/* =========================================================================
 * Client creation & evaluation (src/jev/jev.ts)
 * ========================================================================= */

bool jev_timeout(uint64_t *out, jev_err_t *err) {
    const char *raw = env_str("JEV_FABRIC_JEV_TIMEOUT_MS");
    return jev_time_config(raw, strlen(raw), JEV_TIMEOUT_DEFAULT, JEV_MAX_TIMEOUT, out, err);
}

static bool settings_valid(uint64_t timeout, jev_str_t model) {
    return timeout >= UINT64_C(1) && timeout <= JEV_MAX_TIMEOUT &&
           jev_text_cp_length(model.ptr, model.len) <= 128u;
}

bool jev_from_env(uint64_t timeout_ms, uint64_t max_evaluations,
                  uint64_t max_tokens, jev_client_t *out, jev_err_t *err) {
    const char *prov = env_str("JEV_PROVIDER");
    jev_route_t route;
    if (!jev_client_route(prov, strlen(prov), &route, err)) {
        return false;
    }
    const char *override_model = env_str("JEV_MODEL");
    const char *command = env_str("JEV_CREDENTIAL_COMMAND");
    const char *key = env_str(route.key_env);
    jev_str_t model = jev_client_pick_model(jev_str_c(override_model),
                                            jev_str_c(route.model));
    bool valid = settings_valid(timeout_ms, model);

    char *model_cstr = jev_str_dup(model);
    jev_settings_t settings;
    jev_settings_init(&settings);
    jev_settings_set(&settings, route.endpoint, model_cstr, command, timeout_ms);
    free(model_cstr);

    bool ok = jev_client_make(&settings, key, strlen(key),
                              max_evaluations, max_tokens, valid, out, err);
    jev_settings_free(&settings);
    return ok;
}

bool jev_connect(uint64_t max_evaluations, uint64_t max_tokens,
                 jev_client_t *out, jev_err_t *err) {
    uint64_t ms = 0u;
    if (!jev_timeout(&ms, err)) {
        return false;
    }
    return jev_from_env(ms, max_evaluations, max_tokens, out, err);
}

bool jev_evaluate(jev_client_t *client,
                  const char *request_json, size_t request_len,
                  jev_http_client_t *cached_client,
                  jev_json_t **out_result, jev_err_t *err) {
    if (out_result) *out_result = NULL;
    uint64_t origin = jev_sys_now_ms();
    jev_eval_t ev;
    jev_eval_start(&ev, client, request_json, request_len);
    for (;;) {
        switch (ev.kind) {
        case JEV_EVAL_NEED_START_NOW:
            jev_eval_resume_start_now(&ev, elapsed_since(origin));
            break;
        case JEV_EVAL_NEED_CREDENTIAL: {
            jev_buf_t resolved;
            jev_buf_init(&resolved);
            jev_err_t cred_err;
            jev_err_init(&cred_err);
            const char *k = ev.client.key ? ev.client.key : "";
            const char *cmd = ev.client.settings.command ? ev.client.settings.command : "";
            bool ok = jev_resolve_credential(k, strlen(k), cmd, strlen(cmd),
                                             ev.client.settings.timeout,
                                             &resolved, &cred_err);
            jev_eval_resume_credential(&ev, ok, jev_buf_cstr(&resolved), resolved.len, &cred_err);
            jev_err_free(&cred_err);
            jev_buf_free(&resolved);
            break;
        }
        case JEV_EVAL_NEED_POST_NOW:
            jev_eval_resume_post_now(&ev, elapsed_since(origin));
            break;
        case JEV_EVAL_NEED_POST: {
            jev_buf_t raw;
            jev_buf_init(&raw);
            jev_err_t post_err;
            jev_err_init(&post_err);
            const char *ep = ev.client.settings.endpoint ? ev.client.settings.endpoint : "";
            const char *k = ev.client.key ? ev.client.key : "";
            bool ok = jev_post_https(ep, strlen(ep), k, strlen(k),
                                     ev.body ? ev.body : "", ev.body_len,
                                     ev.post_timeout_ms, cached_client,
                                     &raw, &post_err);
            jev_eval_resume_post(&ev, ok, (const uint8_t *)raw.data, raw.len, &post_err);
            jev_err_free(&post_err);
            jev_buf_free(&raw);
            break;
        }
        case JEV_EVAL_DONE: {
            bool ok = jev_eval_take_done(&ev, client, out_result, err);
            jev_eval_free(&ev);
            return ok;
        }
        }
    }
}

bool jev_evaluate_within(jev_client_t *client,
                         const char *request_json, size_t request_len,
                         uint64_t ms,
                         jev_http_client_t *cached_client,
                         jev_json_t **out_result, jev_err_t *err) {
    if (out_result) *out_result = NULL;
    if (ms == UINT64_C(0)) {
        jev_err_set(err, 124, "scope deadline expired before Jev evaluation");
        return false;
    }
    jev_settings_t orig_settings;
    jev_settings_clone(&client->settings, &orig_settings);
    client->settings.timeout = ms;
    bool ok = jev_evaluate(client, request_json, request_len, cached_client, out_result, err);
    jev_settings_free(&client->settings);
    client->settings = orig_settings;
    return ok;
}

bool jev_evaluate_for(uint64_t scope_remaining,
                      jev_client_t *client,
                      const char *request_json, size_t request_len,
                      uint64_t cap,
                      jev_http_client_t *cached_client,
                      jev_json_t **out_result, jev_err_t *err) {
    if (out_result) *out_result = NULL;
    if (cap < UINT64_C(1) || cap > JEV_MAX_TIMEOUT) {
        jev_err_set(err, 2, "timeout must be an integer within the operation limit");
        return false;
    }
    uint64_t ms = min_u64(min_u64(scope_remaining, cap), client->settings.timeout);
    return jev_evaluate_within(client, request_json, request_len, ms,
                               cached_client, out_result, err);
}

bool jev_evaluate_request(uint64_t scope_remaining,
                          jev_client_t *client,
                          const char *request_json, size_t request_len,
                          uint64_t cap,
                          const char *provider, size_t provider_len,
                          const char *credential, size_t credential_len,
                          jev_http_client_t *cached_client,
                          jev_json_t **out_result, jev_err_t *err) {
    if (out_result) *out_result = NULL;
    const char *prov = provider ? provider : "";
    size_t plen = provider ? provider_len : 0u;
    const char *cred = credential ? credential : "";
    size_t clen = credential ? credential_len : 0u;

    if (plen == 0u && clen == 0u) {
        return jev_evaluate_for(scope_remaining, client, request_json, request_len,
                                cap, cached_client, out_result, err);
    }

    jev_settings_t orig_settings;
    jev_settings_clone(&client->settings, &orig_settings);
    char *orig_key = jev_xstrdup(client->key ? client->key : "");

    if (plen == 0u) {
        jev_client_t borrowed;
        jev_client_init(&borrowed);
        jev_settings_clone(&client->settings, &borrowed.settings);
        borrowed.budget = client->budget;
        borrowed.key = jev_xstrndup(cred, clen);

        bool ok = jev_evaluate_for(scope_remaining, &borrowed, request_json, request_len,
                                   cap, cached_client, out_result, err);
        client->budget = borrowed.budget;
        jev_client_free(&borrowed);
        jev_settings_free(&client->settings);
        client->settings = orig_settings;
        free(client->key);
        client->key = orig_key;
        return ok;
    }

    jev_route_t route;
    if (!jev_client_route(prov, plen, &route, err)) {
        jev_settings_free(&orig_settings);
        free(orig_key);
        return false;
    }

    const char *override_model = env_str("JEV_MODEL");
    jev_str_t model = jev_client_pick_model(jev_str_c(override_model),
                                            jev_str_c(route.model));
    char *model_cstr = jev_str_dup(model);
    const char *provider_key = env_str(route.key_env);

    jev_client_t borrowed;
    jev_client_init(&borrowed);
    jev_settings_set(&borrowed.settings, route.endpoint, model_cstr,
                     client->settings.command ? client->settings.command : "",
                     client->settings.timeout);
    free(model_cstr);
    borrowed.budget = client->budget;
    borrowed.key = (clen == 0u) ? jev_xstrdup(provider_key) : jev_xstrndup(cred, clen);

    bool ok = jev_evaluate_for(scope_remaining, &borrowed, request_json, request_len,
                               cap, cached_client, out_result, err);
    client->budget = borrowed.budget;
    jev_client_free(&borrowed);
    jev_settings_free(&client->settings);
    client->settings = orig_settings;
    free(client->key);
    client->key = orig_key;
    return ok;
}

/* =========================================================================
 * Session client (serialized N=1 or concurrent N>1)
 * ========================================================================= */

struct jev_session {
    jev_mutex_t inner_lock;
    jev_cond_t slot_cv;
    jev_mutex_t cred_lock;
    jev_client_t client;
    jev_concurrent_budget_t state;
    jev_http_client_t *http;
    uint32_t concurrency;
    uint8_t _pad[4];
};

static jev_usage_t usage_from_dec(jev_dec_usage_t u) {
    jev_usage_t out = {
        .input = u.input,
        .output = u.output,
        .kind = JEV_USAGE_INVALID,
        ._pad = {0},
    };
    switch (u.kind) {
    case JEV_DEC_USAGE_KNOWN:   out.kind = JEV_USAGE_KNOWN; break;
    case JEV_DEC_USAGE_UNKNOWN: out.kind = JEV_USAGE_UNKNOWN; break;
    case JEV_DEC_USAGE_INVALID: out.kind = JEV_USAGE_INVALID; break;
    }
    return out;
}

static bool session_sink_try_reserve(void *ctx, jev_budget_t *out) {
    jev_session_t *s = (jev_session_t *)ctx;
    jev_mutex_lock(&s->inner_lock);
    bool ok = jev_cbudget_try_reserve(&s->state, out);
    if (ok) {
        s->client.budget = s->state.budget;
    }
    jev_mutex_unlock(&s->inner_lock);
    return ok;
}

static void session_sink_abort_before_dispatch(void *ctx) {
    jev_session_t *s = (jev_session_t *)ctx;
    jev_mutex_lock(&s->inner_lock);
    jev_cbudget_abort_before_dispatch(&s->state);
    s->client.budget = s->state.budget;
    jev_mutex_unlock(&s->inner_lock);
}

static const char *session_sink_account(void *ctx, jev_dec_usage_t usage, jev_budget_t *out) {
    jev_session_t *s = (jev_session_t *)ctx;
    jev_mutex_lock(&s->inner_lock);
    const char *reason = jev_cbudget_account_decision(&s->state, usage_from_dec(usage), out);
    s->client.budget = s->state.budget;
    jev_mutex_unlock(&s->inner_lock);
    return reason;
}

static const char *session_sink_account_speculative(void *ctx, jev_dec_usage_t usage,
                                                    jev_budget_t *out) {
    jev_session_t *s = (jev_session_t *)ctx;
    jev_mutex_lock(&s->inner_lock);
    const char *reason = jev_cbudget_account_decision_speculative(
        &s->state, usage_from_dec(usage), out);
    s->client.budget = s->state.budget;
    jev_mutex_unlock(&s->inner_lock);
    return reason;
}

static jev_budget_t session_sink_stop_budget(void *ctx) {
    jev_session_t *s = (jev_session_t *)ctx;
    jev_mutex_lock(&s->inner_lock);
    jev_budget_t b = jev_cbudget_stop_budget(&s->state);
    s->client.budget = b;
    jev_mutex_unlock(&s->inner_lock);
    return b;
}

static jev_dec_budget_sink_t session_budget_sink(jev_session_t *s) {
    jev_dec_budget_sink_t sink = {
        .ctx = s,
        .try_reserve = session_sink_try_reserve,
        .abort_before_dispatch = session_sink_abort_before_dispatch,
        .account = session_sink_account,
        .account_speculative = session_sink_account_speculative,
        .stop_budget = session_sink_stop_budget,
    };
    return sink;
}

jev_session_t *jev_session_with_concurrency(jev_client_t *client, uint32_t concurrency) {
    if (concurrency < 1u) concurrency = 1u;
    if (concurrency > JEV_CLI_DECISION_CONCURRENCY_MAX) {
        concurrency = JEV_CLI_DECISION_CONCURRENCY_MAX;
    }

    jev_session_t *s = (jev_session_t *)jev_xcalloc(1u, sizeof(jev_session_t));
    jev_mutex_init(&s->inner_lock);
    jev_cond_init(&s->slot_cv);
    jev_mutex_init(&s->cred_lock);

    if (client) {
        s->client = *client;
        jev_client_init(client);
    } else {
        jev_client_init(&s->client);
    }
    jev_cbudget_init(&s->state, concurrency, s->client.budget);
    s->concurrency = concurrency;

    jev_err_t tmp_err;
    jev_err_init(&tmp_err);
    if (!jev_http_client_new_with_pool(getenv("CURL_CA_BUNDLE"),
                                       (size_t)concurrency, &s->http, &tmp_err)) {
        s->http = NULL;
    }
    jev_err_free(&tmp_err);
    return s;
}

jev_session_t *jev_session_new(jev_client_t *client) {
    return jev_session_with_concurrency(client, 1u);
}

void jev_session_free(jev_session_t *s) {
    if (!s) return;
    if (s->http) {
        jev_http_client_free(s->http);
        s->http = NULL;
    }
    jev_client_free(&s->client);
    jev_mutex_destroy(&s->cred_lock);
    jev_cond_destroy(&s->slot_cv);
    jev_mutex_destroy(&s->inner_lock);
    free(s);
}

uint32_t jev_session_concurrency(const jev_session_t *s) {
    return s ? s->concurrency : 0u;
}

jev_concurrent_budget_t jev_session_state_snapshot(jev_session_t *s) {
    jev_mutex_lock(&s->inner_lock);
    jev_concurrent_budget_t snap = s->state;
    jev_mutex_unlock(&s->inner_lock);
    return snap;
}

void jev_session_use_client(jev_session_t *s, jev_client_fn fn, void *ctx) {
    if (!s || !fn) return;
    jev_mutex_lock(&s->inner_lock);
    fn(&s->client, ctx);
    s->state.budget = s->client.budget;
    jev_mutex_unlock(&s->inner_lock);
}

static bool session_acquire_slot(jev_session_t *s, uint64_t started_ms, uint64_t timeout_ms) {
    jev_mutex_lock(&s->inner_lock);
    while (!jev_cbudget_try_acquire_slot(&s->state)) {
        uint64_t elapsed = elapsed_since(started_ms);
        if (elapsed >= timeout_ms) {
            jev_mutex_unlock(&s->inner_lock);
            return false;
        }
        jev_cond_wait_ms(&s->slot_cv, &s->inner_lock, timeout_ms - elapsed);
    }
    jev_mutex_unlock(&s->inner_lock);
    return true;
}

static void session_release_slot(jev_session_t *s) {
    jev_mutex_lock(&s->inner_lock);
    jev_cbudget_release_slot(&s->state);
    jev_cond_signal(&s->slot_cv);
    jev_mutex_unlock(&s->inner_lock);
}

bool jev_session_evaluate_encoded(jev_session_t *s,
                                  uint64_t scope_remaining,
                                  const char *request_json, size_t request_len,
                                  uint64_t cap,
                                  const char *provider, size_t provider_len,
                                  const char *credential, size_t credential_len,
                                  jev_buf_t *out_encoded, jev_err_t *err) {
    if (s->concurrency == 1u) {
        jev_mutex_lock(&s->inner_lock);
        jev_json_t *val = NULL;
        bool ok = jev_evaluate_request(scope_remaining, &s->client,
                                       request_json, request_len,
                                       cap, provider, provider_len,
                                       credential, credential_len,
                                       s->http, &val, err);
        s->state.budget = s->client.budget;
        jev_mutex_unlock(&s->inner_lock);
        if (!ok) {
            jev_json_free(val);
            return false;
        }
        bool enc_ok = jev_codec_encode(val, out_encoded, err);
        jev_json_free(val);
        return enc_ok;
    }

    if (cap < UINT64_C(1) || cap > JEV_MAX_TIMEOUT) {
        jev_err_set(err, 2, "timeout must be an integer within the operation limit");
        return false;
    }

    jev_settings_t base_settings;
    jev_mutex_lock(&s->inner_lock);
    jev_settings_clone(&s->client.settings, &base_settings);
    jev_mutex_unlock(&s->inner_lock);

    uint64_t ms = min_u64(min_u64(scope_remaining, cap), base_settings.timeout);
    if (ms == UINT64_C(0)) {
        jev_settings_free(&base_settings);
        jev_err_set(err, 124, "scope deadline expired before Jev evaluation");
        return false;
    }

    const char *prov = provider ? provider : "";
    size_t plen = provider ? provider_len : 0u;
    const char *cred = credential ? credential : "";
    size_t clen = credential ? credential_len : 0u;

    char *endpoint = NULL;
    char *model = NULL;
    const char *provider_key_env = NULL;

    if (plen == 0u) {
        endpoint = jev_xstrdup(base_settings.endpoint ? base_settings.endpoint : "");
        model = jev_xstrdup(base_settings.model ? base_settings.model : "");
    } else {
        jev_route_t r;
        if (!jev_client_route(prov, plen, &r, err)) {
            jev_settings_free(&base_settings);
            return false;
        }
        endpoint = jev_xstrdup(r.endpoint);
        const char *ov = env_str("JEV_MODEL");
        jev_str_t picked = jev_client_pick_model(jev_str_c(ov), jev_str_c(r.model));
        model = jev_str_dup(picked);
        provider_key_env = r.key_env;
    }

    jev_json_t *request = NULL;
    jev_err_t tmp_err;
    jev_err_init(&tmp_err);
    if (!jev_wire_request(request_json ? request_json : "",
                          request_json ? request_len : 0u,
                          &request, &tmp_err)) {
        jev_err_free(&tmp_err);
        free(endpoint);
        free(model);
        jev_settings_free(&base_settings);
        jev_err_set(err, 1, "Invalid Jev request");
        return false;
    }

    jev_buf_t body;
    jev_buf_init(&body);
    if (!jev_wire_body(request, model, &body, &tmp_err)) {
        jev_err_free(&tmp_err);
        jev_buf_free(&body);
        jev_json_free(request);
        free(endpoint);
        free(model);
        jev_settings_free(&base_settings);
        jev_err_set(err, 1, "Invalid Jev request model");
        return false;
    }
    jev_err_free(&tmp_err);

    uint64_t started = jev_sys_now_ms();
    if (!session_acquire_slot(s, started, ms)) {
        jev_buf_free(&body);
        jev_json_free(request);
        free(endpoint);
        free(model);
        jev_settings_free(&base_settings);
        jev_err_set(err, 1, "Jev request timed out before dispatch");
        return false;
    }

    bool reserved = false;
    jev_mutex_lock(&s->inner_lock);
    reserved = jev_cbudget_try_reserve(&s->state, NULL);
    if (reserved) {
        s->client.budget = s->state.budget;
    }
    jev_mutex_unlock(&s->inner_lock);

    if (!reserved) {
        session_release_slot(s);
        jev_buf_free(&body);
        jev_json_free(request);
        free(endpoint);
        free(model);
        jev_settings_free(&base_settings);
        jev_err_set(err, 1, "Jev budget exhausted");
        return false;
    }

    uint64_t elapsed = elapsed_since(started);
    if (elapsed >= ms) {
        session_sink_abort_before_dispatch(s);
        session_release_slot(s);
        jev_buf_free(&body);
        jev_json_free(request);
        free(endpoint);
        free(model);
        jev_settings_free(&base_settings);
        jev_err_set(err, 1, "Jev request timed out before dispatch");
        return false;
    }
    uint64_t cred_left = ms - elapsed;

    jev_buf_t resolved_key;
    jev_buf_init(&resolved_key);
    bool cred_ok = false;
    const char *cmd = base_settings.command ? base_settings.command : "";
    size_t cmd_len = strlen(cmd);

    if (clen > 0u) {
        cred_ok = jev_http_check_credential(cred, clen, &resolved_key, err);
    } else if (provider_key_env != NULL) {
        const char *pk = env_str(provider_key_env);
        cred_ok = jev_resolve_credential(pk, strlen(pk), cmd, cmd_len,
                                         cred_left, &resolved_key, err);
    } else {
        jev_mutex_lock(&s->cred_lock);
        jev_mutex_lock(&s->inner_lock);
        char *current_key = jev_xstrdup(s->client.key ? s->client.key : "");
        jev_mutex_unlock(&s->inner_lock);

        uint64_t left = sat_sub_u64(ms, elapsed_since(started));
        cred_ok = jev_resolve_credential(current_key, strlen(current_key),
                                         cmd, cmd_len, left,
                                         &resolved_key, err);
        free(current_key);
        if (cred_ok) {
            jev_mutex_lock(&s->inner_lock);
            free(s->client.key);
            s->client.key = jev_xstrndup(jev_buf_cstr(&resolved_key), resolved_key.len);
            jev_mutex_unlock(&s->inner_lock);
        }
        jev_mutex_unlock(&s->cred_lock);
    }

    if (!cred_ok) {
        session_sink_abort_before_dispatch(s);
        session_release_slot(s);
        jev_buf_free(&resolved_key);
        jev_buf_free(&body);
        jev_json_free(request);
        free(endpoint);
        free(model);
        jev_settings_free(&base_settings);
        return false;
    }

    uint64_t elapsed2 = elapsed_since(started);
    if (elapsed2 >= ms) {
        session_sink_abort_before_dispatch(s);
        session_release_slot(s);
        jev_buf_free(&resolved_key);
        jev_buf_free(&body);
        jev_json_free(request);
        free(endpoint);
        free(model);
        jev_settings_free(&base_settings);
        jev_err_set(err, 1, "Jev request timed out before dispatch");
        return false;
    }
    uint64_t post_timeout = ms - elapsed2;

    jev_buf_t raw_bytes;
    jev_buf_init(&raw_bytes);
    bool post_ok = jev_post_https(endpoint, strlen(endpoint),
                                  jev_buf_cstr(&resolved_key), resolved_key.len,
                                  jev_buf_cstr(&body), body.len,
                                  post_timeout, s->http,
                                  &raw_bytes, err);
    jev_buf_free(&resolved_key);
    jev_buf_free(&body);
    free(endpoint);
    free(model);
    jev_settings_free(&base_settings);

    if (!post_ok) {
        session_release_slot(s);
        jev_buf_free(&raw_bytes);
        jev_json_free(request);
        return false;
    }

    jev_buf_t text;
    jev_buf_init(&text);
    jev_err_init(&tmp_err);
    bool utf8_ok = jev_codec_decode_utf8((const uint8_t *)raw_bytes.data, raw_bytes.len,
                                         &text, &tmp_err);
    jev_err_free(&tmp_err);
    jev_buf_free(&raw_bytes);
    if (!utf8_ok) {
        session_release_slot(s);
        jev_buf_free(&text);
        jev_json_free(request);
        jev_err_set(err, 1, "Invalid UTF-8 Jev response");
        return false;
    }

    jev_wire_reply_t reply = { .value = NULL, .input_tokens = 0u, .output_tokens = 0u };
    jev_err_init(&tmp_err);
    bool reply_ok = jev_wire_reply(jev_buf_cstr(&text), text.len, request, &reply, &tmp_err);
    jev_err_free(&tmp_err);
    jev_buf_free(&text);
    jev_json_free(request);
    if (!reply_ok) {
        session_release_slot(s);
        jev_wire_reply_free(&reply);
        jev_err_set(err, 1, "Invalid typed Jev response");
        return false;
    }

    uint64_t input_toks = 0u;
    uint64_t output_toks = 0u;
    jev_err_init(&tmp_err);
    bool usage_ok = jev_wire_reply_usage(&reply, &input_toks, &output_toks, &tmp_err);
    jev_err_free(&tmp_err);
    if (!usage_ok) {
        session_release_slot(s);
        jev_wire_reply_free(&reply);
        jev_err_set(err, 1, "Invalid Jev usage");
        return false;
    }

    jev_mutex_lock(&s->inner_lock);
    bool acc_ok = jev_cbudget_account_jev(&s->state, input_toks, output_toks, err);
    s->client.budget = s->state.budget;
    jev_mutex_unlock(&s->inner_lock);

    if (!acc_ok) {
        session_release_slot(s);
        jev_wire_reply_free(&reply);
        return false;
    }

    bool enc_ok = jev_codec_encode(reply.value, out_encoded, err);
    jev_wire_reply_free(&reply);
    session_release_slot(s);
    return enc_ok;
}

bool jev_session_evaluate_decision_encoded(jev_session_t *s,
                                           uint64_t scope_remaining,
                                           const char *request_json, size_t request_len,
                                           const char *credential, size_t credential_len,
                                           uint64_t cap,
                                           jev_buf_t *out_encoded, jev_err_t *err) {
    return jev_session_evaluate_decision_encoded_opts(s, scope_remaining,
                                                      request_json, request_len,
                                                      credential, credential_len,
                                                      cap, false, NULL,
                                                      out_encoded, err);
}

bool jev_session_evaluate_decision_encoded_opts(jev_session_t *s,
                                                uint64_t scope_remaining,
                                                const char *request_json, size_t request_len,
                                                const char *credential, size_t credential_len,
                                                uint64_t cap,
                                                bool speculative,
                                                atomic_bool *cancelled,
                                                jev_buf_t *out_encoded, jev_err_t *err) {
    jev_mutex_lock(&s->inner_lock);
    uint64_t settings_timeout = s->client.settings.timeout;
    jev_mutex_unlock(&s->inner_lock);

    uint64_t bounded = min_u64(cap, settings_timeout);
    if (bounded < UINT64_C(1) || bounded > JEV_MAX_TIMEOUT) {
        jev_err_set(err, 2, "timeout must be an integer within the operation limit");
        return false;
    }
    uint64_t ms = min_u64(scope_remaining, bounded);
    if (ms == UINT64_C(0)) {
        jev_err_set(err, 124, "scope deadline expired before decision");
        return false;
    }

    uint64_t started = jev_sys_now_ms();
    jev_dec_prepared_target_t prepared;
    jev_dec_prepared_target_init(&prepared);
    if (!jev_dec_targets_resolve(request_json, request_len, &prepared, err)) {
        jev_dec_prepared_target_free(&prepared);
        return false;
    }

    if (!session_acquire_slot(s, started, ms)) {
        jev_dec_prepared_target_free(&prepared);
        jev_err_set(err, 124, "decision deadline expired before credentials");
        return false;
    }

    jev_dec_budget_sink_t sink = session_budget_sink(s);
    bool ok = jev_dec_evaluate_prepared_concurrent_opts(
        started, ms, &prepared,
        credential, credential_len,
        &sink, speculative, cancelled,
        s->http, out_encoded, err);

    session_release_slot(s);
    jev_dec_prepared_target_free(&prepared);
    return ok;
}

/* =========================================================================
 * CLI entry points (src/jev/cli.ts)
 * ========================================================================= */

bool jev_jev_file(const char *timeout, size_t timeout_len,
                  const char *path,
                  const char *tokens, size_t tokens_len, bool has_tokens,
                  jev_buf_t *out, jev_err_t *err) {
    uint32_t ms = 0u;
    uint32_t limit = 100000u;
    bool ms_ok = jev_time_read_u32(timeout ? timeout : "", timeout ? timeout_len : 0u, &ms);
    bool limit_ok = has_tokens
        ? jev_time_read_u32(tokens ? tokens : "", tokens ? tokens_len : 0u, &limit)
        : true;
    if (!ms_ok || !limit_ok) {
        jev_err_set(err, 2, "Jev timeout and token limit must be integers");
        return false;
    }

    jev_buf_t request;
    jev_buf_init(&request);
    if (!jev_read_input(path, &request, err)) {
        jev_buf_free(&request);
        return false;
    }

    jev_client_t client;
    jev_client_init(&client);
    if (!jev_from_env((uint64_t)ms, UINT64_C(1), (uint64_t)limit, &client, err)) {
        jev_buf_free(&request);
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
    bool ok = jev_evaluate(&client, jev_buf_cstr(&request), request.len,
                           http, &value, err);
    if (http) jev_http_client_free(http);
    jev_client_free(&client);
    jev_buf_free(&request);
    if (!ok) {
        jev_json_free(value);
        return false;
    }

    bool enc_ok = jev_codec_encode(value, out, err);
    jev_json_free(value);
    return enc_ok;
}

bool jev_validate_file(const char *path, jev_buf_t *out, jev_err_t *err) {
    jev_buf_t text;
    jev_buf_init(&text);
    if (!jev_read_input(path, &text, err)) {
        jev_buf_free(&text);
        return false;
    }
    jev_json_t *value = NULL;
    bool ok = jev_wire_request(jev_buf_cstr(&text), text.len, &value, err);
    jev_buf_free(&text);
    if (!ok) {
        jev_json_free(value);
        return false;
    }
    bool enc_ok = jev_codec_encode(value, out, err);
    jev_json_free(value);
    return enc_ok;
}
