#ifndef JEV_JEV_H
#define JEV_JEV_H

#include "jev_base.h"
#include "jev_codec.h"
#include "jev_http.h"
#include "jev_jev_core.h"

#include <stdatomic.h>

/* =========================================================================
 * Legacy Jev Client, Credentials, Bounded Input, HTTPS Transport Dispatch,
 * Concurrent/Serialized Session, and CLI Entry Points (ISO C23 + FTLC)
 *
 * Port of crates/jev-fabric/src/jev.rs
 * ========================================================================= */

#define JEV_MAX_TIMEOUT        UINT64_C(3600000)
#define JEV_TIMEOUT_DEFAULT    UINT64_C(30000)
#define JEV_COMMAND_TIMEOUT_MS UINT64_C(5000)
#define JEV_CRED_OUTPUT_LIMIT  ((size_t)16384u)
#define JEV_READ_LIMIT         ((size_t)1048577u)

/* ---- Bounded UTF-8 input files ------------------------------------------ */

bool jev_read_input_limit(const char *path, size_t limit,
                          jev_buf_t *out, jev_err_t *err);
bool jev_read_input(const char *path, jev_buf_t *out, jev_err_t *err);

/* ---- Credentials -------------------------------------------------------- */

bool jev_resolve_credential(const char *key, size_t key_len,
                            const char *command, size_t command_len,
                            uint64_t timeout_ms,
                            jev_buf_t *out_key, jev_err_t *err);

/* ---- HTTPS POST (auto / pooled / exec dispatch) ------------------------- */

bool jev_post_https(const char *url, size_t url_len,
                    const char *key, size_t key_len,
                    const char *body, size_t body_len,
                    uint64_t timeout_ms,
                    jev_http_client_t *cached_client,
                    jev_buf_t *out_bytes, jev_err_t *err);

/* ---- Client creation & evaluation --------------------------------------- */

bool jev_timeout(uint64_t *out, jev_err_t *err);
bool jev_from_env(uint64_t timeout_ms, uint64_t max_evaluations,
                  uint64_t max_tokens, jev_client_t *out, jev_err_t *err);
bool jev_connect(uint64_t max_evaluations, uint64_t max_tokens,
                 jev_client_t *out, jev_err_t *err);

bool jev_evaluate(jev_client_t *client,
                  const char *request_json, size_t request_len,
                  jev_http_client_t *cached_client,
                  jev_json_t **out_result, jev_err_t *err);

bool jev_evaluate_within(jev_client_t *client,
                         const char *request_json, size_t request_len,
                         uint64_t ms,
                         jev_http_client_t *cached_client,
                         jev_json_t **out_result, jev_err_t *err);

bool jev_evaluate_for(uint64_t scope_remaining,
                      jev_client_t *client,
                      const char *request_json, size_t request_len,
                      uint64_t cap,
                      jev_http_client_t *cached_client,
                      jev_json_t **out_result, jev_err_t *err);

bool jev_evaluate_request(uint64_t scope_remaining,
                          jev_client_t *client,
                          const char *request_json, size_t request_len,
                          uint64_t cap,
                          const char *provider, size_t provider_len,
                          const char *credential, size_t credential_len,
                          jev_http_client_t *cached_client,
                          jev_json_t **out_result, jev_err_t *err);

/* ---- Session client (serialized N=1 or concurrent N>1) ------------------ */

typedef struct jev_session jev_session_t;
typedef void (*jev_client_fn)(jev_client_t *client, void *ctx);

/* Takes ownership of *client (resets *client to empty). */
jev_session_t *jev_session_new(jev_client_t *client);
jev_session_t *jev_session_with_concurrency(jev_client_t *client,
                                            uint32_t concurrency);
void jev_session_free(jev_session_t *s);

uint32_t jev_session_concurrency(const jev_session_t *s);
jev_concurrent_budget_t jev_session_state_snapshot(jev_session_t *s);
void jev_session_use_client(jev_session_t *s, jev_client_fn fn, void *ctx);

bool jev_session_evaluate_encoded(jev_session_t *s,
                                  uint64_t scope_remaining,
                                  const char *request_json, size_t request_len,
                                  uint64_t cap,
                                  const char *provider, size_t provider_len,
                                  const char *credential, size_t credential_len,
                                  jev_buf_t *out_encoded, jev_err_t *err);

bool jev_session_evaluate_decision_encoded(jev_session_t *s,
                                           uint64_t scope_remaining,
                                           const char *request_json, size_t request_len,
                                           const char *credential, size_t credential_len,
                                           uint64_t cap,
                                           jev_buf_t *out_encoded, jev_err_t *err);

bool jev_session_evaluate_decision_encoded_opts(jev_session_t *s,
                                                uint64_t scope_remaining,
                                                const char *request_json, size_t request_len,
                                                const char *credential, size_t credential_len,
                                                uint64_t cap,
                                                bool speculative,
                                                atomic_bool *cancelled,
                                                jev_buf_t *out_encoded, jev_err_t *err);

/* ---- CLI entry points --------------------------------------------------- */

bool jev_jev_file(const char *timeout, size_t timeout_len,
                  const char *path,
                  const char *tokens, size_t tokens_len, bool has_tokens,
                  jev_buf_t *out, jev_err_t *err);

bool jev_validate_file(const char *path, jev_buf_t *out, jev_err_t *err);

#endif /* JEV_JEV_H */
