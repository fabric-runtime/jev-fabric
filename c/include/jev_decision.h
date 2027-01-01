#ifndef JEV_DECISION_H
#define JEV_DECISION_H

#include "jev_base.h"
#include "jev_codec.h"
#include "jev_decision_core.h"
#include "jev_http.h"
#include "jev_jev_core.h"

#include <stdatomic.h>

/* =========================================================================
 * Multi-Provider Decision Drivers: HTTP, Local llama.cpp, Targets,
 * Decision Evaluation, and CLI Verbs (ISO C23 + FTLC)
 *
 * Port of crates/jev-fabric/src/decision/{http,local,targets,decision,cli}.rs
 * ========================================================================= */

/* ---- 1. Decision HTTP Exchange Driver (decision/http.c) ----------------- */

bool jev_dec_http_exchange_with(const char *url, size_t url_len,
                                const char *key, size_t key_len,
                                const char *body, size_t body_len,
                                uint64_t timeout, bool allow_local,
                                const char *auth,
                                const jev_strvec_t *headers,
                                jev_http_client_t *cached,
                                jev_dec_http_exchange_t *out,
                                jev_err_t *err);

bool jev_dec_http_exchange(const char *url, size_t url_len,
                           const char *key, size_t key_len,
                           const char *body, size_t body_len,
                           uint64_t timeout, bool allow_local,
                           const char *auth,
                           jev_http_client_t *cached,
                           jev_dec_http_exchange_t *out,
                           jev_err_t *err);

bool jev_dec_http_post(const char *url, size_t url_len,
                       const char *key, size_t key_len,
                       const char *body, size_t body_len,
                       uint64_t timeout, bool allow_local,
                       const char *auth,
                       jev_http_client_t *cached,
                       uint8_t **out_bytes, size_t *out_len,
                       jev_err_t *err);

/* ---- 2. Local llama.cpp Chat Readout Driver (decision/local.c) ---------- */

bool jev_dec_local_evaluate(const jev_json_t *request,
                            const char *provider, size_t provider_len,
                            const char *model, size_t model_len,
                            const char *endpoint, size_t endpoint_len,
                            const char *key, size_t key_len,
                            uint64_t timeout, bool allow_local,
                            jev_http_client_t *cached,
                            jev_json_t **out,
                            jev_err_t *err);

/* ---- 3. Decision Target Resolution Driver (decision/targets.c) ---------- */

bool jev_dec_targets_profiles_source(jev_buf_t *out, jev_err_t *err);
void jev_dec_targets_ambient_from_env(jev_dec_ambient_t *out);
bool jev_dec_targets_resolve(const char *text, size_t text_len,
                             jev_dec_prepared_target_t *out,
                             jev_err_t *err);
bool jev_dec_targets_offline(const char *text, size_t text_len,
                             jev_buf_t *out, jev_err_t *err);

/* ---- 4. Decision Evaluation & Budget Sink (decision/decision.c) --------- */

typedef struct jev_dec_budget_sink {
    void *ctx;
    bool (*try_reserve)(void *ctx, jev_budget_t *out);
    void (*abort_before_dispatch)(void *ctx);
    const char *(*account)(void *ctx, jev_dec_usage_t usage, jev_budget_t *out);
    const char *(*account_speculative)(void *ctx, jev_dec_usage_t usage, jev_budget_t *out);
    jev_budget_t (*stop_budget)(void *ctx);
} jev_dec_budget_sink_t;

const char *jev_dec_credential_env(const char *name);

bool jev_dec_evaluate(jev_client_t *client,
                      const char *request_json, size_t request_len,
                      const char *credential, size_t credential_len,
                      jev_http_client_t *cached,
                      jev_json_t **out_result, jev_err_t *err);

bool jev_dec_evaluate_for(uint64_t scope_remaining,
                          jev_client_t *client,
                          const char *request_json, size_t request_len,
                          const char *credential, size_t credential_len,
                          uint64_t cap,
                          jev_http_client_t *cached,
                          jev_json_t **out_result, jev_err_t *err);

bool jev_dec_evaluate_prepared_concurrent(uint64_t started_ms,
                                          uint64_t ms,
                                          const jev_dec_prepared_target_t *prepared,
                                          const char *credential, size_t credential_len,
                                          const jev_dec_budget_sink_t *sink,
                                          jev_http_client_t *cached,
                                          jev_buf_t *out_encoded, jev_err_t *err);

bool jev_dec_evaluate_prepared_concurrent_opts(uint64_t started_ms,
                                               uint64_t ms,
                                               const jev_dec_prepared_target_t *prepared,
                                               const char *credential, size_t credential_len,
                                               const jev_dec_budget_sink_t *sink,
                                               bool speculative,
                                               atomic_bool *cancelled,
                                               jev_http_client_t *cached,
                                               jev_buf_t *out_encoded, jev_err_t *err);

/* ---- 5. Decision CLI Verbs (decision/cli.c) ----------------------------- */

bool jev_dec_cli_decide_flags_file(const char *timeout, size_t timeout_len,
                                   const char *path,
                                   const char *tokens, size_t tokens_len,
                                   const char *overrides, size_t overrides_len,
                                   jev_buf_t *out, jev_err_t *err);

bool jev_dec_cli_decide_file(const char *timeout, size_t timeout_len,
                             const char *path,
                             const char *tokens, size_t tokens_len,
                             bool has_tokens,
                             jev_buf_t *out, jev_err_t *err);

bool jev_dec_cli_resolve_decision_file(const char *path,
                                       const char *overrides, size_t overrides_len,
                                       jev_buf_t *out, jev_err_t *err);

bool jev_dec_cli_validate_decision_file(const char *path,
                                        jev_buf_t *out, jev_err_t *err);

bool jev_dec_cli_decision_providers(jev_buf_t *out, jev_err_t *err);

#endif /* JEV_DECISION_H */
