#ifndef JEV_JEV_CORE_H
#define JEV_JEV_CORE_H

#include "jev_base.h"
#include "jev_codec.h"
#include "jev_wire.h"

/* =========================================================================
 * 1. Budget, Concurrency, State, Receipt, Monitor & Batch (jev_core.c)
 * ========================================================================= */

#define JEV_BATCH_LINE_MAX ((size_t)100u)

#define JEV_BUDGET_OVER_MSG \
    "Jev reported-token budget exceeded; final request may still be billed"

typedef struct jev_budget {
    uint64_t remaining;
    uint64_t evaluations;
    uint64_t tokens;
    uint64_t limit;
} jev_budget_t;

typedef enum jev_usage_kind {
    JEV_USAGE_KNOWN   = 0,
    JEV_USAGE_UNKNOWN = 1,
    JEV_USAGE_INVALID = 2,
} jev_usage_kind_t;

typedef struct jev_usage {
    uint64_t input;
    uint64_t output;
    jev_usage_kind_t kind;
    uint8_t _pad[4];
} jev_usage_t;

static inline jev_usage_t jev_usage_known(uint64_t input, uint64_t output) {
    jev_usage_t u = { .input = input, .output = output, .kind = JEV_USAGE_KNOWN, ._pad = {0} };
    return u;
}

static inline jev_usage_t jev_usage_unknown(void) {
    jev_usage_t u = { .input = 0u, .output = 0u, .kind = JEV_USAGE_UNKNOWN, ._pad = {0} };
    return u;
}

static inline jev_usage_t jev_usage_invalid(void) {
    jev_usage_t u = { .input = 0u, .output = 0u, .kind = JEV_USAGE_INVALID, ._pad = {0} };
    return u;
}

jev_budget_t jev_budget_make(uint64_t calls, uint64_t limit);
bool jev_budget_reserve(jev_budget_t b, jev_budget_t *out);
jev_budget_t jev_budget_account(jev_budget_t b, uint64_t reported);
bool jev_budget_within(jev_budget_t b);
jev_budget_t jev_budget_stop(jev_budget_t b);
jev_budget_t jev_budget_overshot(jev_budget_t b);
bool jev_budget_exhausted(jev_budget_t b);
const char *jev_budget_account_usage(jev_budget_t b, jev_usage_t u, jev_budget_t *out);

typedef struct jev_concurrent_budget {
    jev_budget_t budget;
    uint32_t concurrency;
    uint32_t in_flight;
    bool stopped;
    uint8_t _pad[7];
} jev_concurrent_budget_t;

jev_concurrent_budget_t jev_cbudget_make(uint32_t concurrency, jev_budget_t budget);
void jev_cbudget_init(jev_concurrent_budget_t *cb, uint32_t concurrency, jev_budget_t budget);
bool jev_cbudget_can_acquire(const jev_concurrent_budget_t *cb);
bool jev_cbudget_try_acquire_slot(jev_concurrent_budget_t *cb);
void jev_cbudget_release_slot(jev_concurrent_budget_t *cb);
bool jev_cbudget_try_reserve(jev_concurrent_budget_t *cb, jev_budget_t *out);
void jev_cbudget_abort_before_dispatch(jev_concurrent_budget_t *cb);
const char *jev_cbudget_account_decision(jev_concurrent_budget_t *cb, jev_usage_t u,
                                         jev_budget_t *out);
const char *jev_cbudget_account_decision_speculative(jev_concurrent_budget_t *cb, jev_usage_t u,
                                                     jev_budget_t *out);
jev_budget_t jev_cbudget_stop_budget(jev_concurrent_budget_t *cb);
bool jev_cbudget_account_jev(jev_concurrent_budget_t *cb, uint64_t input, uint64_t output,
                             jev_err_t *err);

typedef enum jev_state {
    JEV_STATE_RUNNING   = 0,
    JEV_STATE_COMPLETED = 1,
    JEV_STATE_ATTENTION = 2,
    JEV_STATE_FAILED    = 3,
    JEV_STATE_CANCELLED = 4,
    JEV_STATE_TIMED_OUT = 5,
} jev_state_t;

jev_state_t jev_state_settle(jev_state_t state, jev_state_t result);

typedef enum jev_receipt {
    JEV_RECEIPT_EXECUTED = 0,
    JEV_RECEIPT_STALE    = 1,
    JEV_RECEIPT_BLOCKED  = 2,
    JEV_RECEIPT_UNKNOWN  = 3,
} jev_receipt_t;

typedef enum jev_next {
    JEV_NEXT_VERIFY    = 0,
    JEV_NEXT_REOBSERVE = 1,
    JEV_NEXT_ESCALATE  = 2,
    JEV_NEXT_INSPECT   = 3,
} jev_next_t;

jev_next_t jev_receipt_after(jev_receipt_t receipt);

bool jev_monitor_line(jev_str_t line, jev_str_t literal, jev_str_t previous,
                      char **out, size_t *out_len);

typedef struct jev_batch {
    jev_strvec_t lines;
    size_t omitted;
    size_t clipped;
} jev_batch_t;

void jev_batch_init(jev_batch_t *b);
void jev_batch_free(jev_batch_t *b);
void jev_batch_push(jev_batch_t *b, const char *line, size_t line_len, size_t capacity);

/* =========================================================================
 * 2. Jev Client Policy & Step-Driven Evaluation (jev_client.c)
 * ========================================================================= */

typedef struct jev_route {
    const char *endpoint;
    const char *key_env;
    const char *model;
} jev_route_t;

extern const jev_route_t JEV_ROUTE_TYPESAFE;
extern const jev_route_t JEV_ROUTE_OPENROUTER;
extern const jev_route_t JEV_ROUTE_VERCEL;
extern const jev_route_t JEV_ROUTE_SUBQ;

bool jev_client_route(const char *provider, size_t len, jev_route_t *out, jev_err_t *err);
jev_str_t jev_client_pick_model(jev_str_t override_model, jev_str_t fallback);

typedef struct jev_settings {
    char *endpoint;
    char *model;
    char *command;
    uint64_t timeout;
} jev_settings_t;

void jev_settings_init(jev_settings_t *s);
void jev_settings_set(jev_settings_t *s, const char *endpoint, const char *model,
                      const char *command, uint64_t timeout);
void jev_settings_clone(const jev_settings_t *src, jev_settings_t *dst);
void jev_settings_free(jev_settings_t *s);

typedef struct jev_client {
    jev_settings_t settings;
    jev_budget_t budget;
    char *key;
} jev_client_t;

void jev_client_init(jev_client_t *c);
void jev_client_clone(const jev_client_t *src, jev_client_t *dst);
void jev_client_free(jev_client_t *c);

bool jev_client_make(const jev_settings_t *settings, const char *key, size_t key_len,
                     uint64_t calls, uint64_t tokens, bool valid,
                     jev_client_t *out, jev_err_t *err);

/* Takes ownership of `response` on both success and failure. */
bool jev_client_account(jev_client_t *client, jev_json_t *response,
                        uint64_t input, uint64_t output,
                        jev_json_t **out_response, jev_err_t *err);

/* Takes ownership of `reply->value` if reply_ok is true. */
bool jev_client_response_ready(jev_client_t *client, bool reply_ok, jev_wire_reply_t *reply,
                               jev_json_t **out_response, jev_err_t *err);

bool jev_client_decoded(jev_client_t *client, const jev_json_t *request,
                        bool text_ok, const char *text, size_t text_len,
                        jev_json_t **out_response, jev_err_t *err);

bool jev_client_received(jev_client_t *client, const jev_json_t *request,
                         bool raw_ok, const uint8_t *raw, size_t raw_len,
                         const jev_err_t *raw_err,
                         jev_json_t **out_response, jev_err_t *err);

typedef enum jev_eval_kind {
    JEV_EVAL_NEED_START_NOW  = 0,
    JEV_EVAL_NEED_CREDENTIAL = 1,
    JEV_EVAL_NEED_POST_NOW   = 2,
    JEV_EVAL_NEED_POST       = 3,
    JEV_EVAL_DONE            = 4,
} jev_eval_kind_t;

typedef struct jev_eval {
    jev_client_t client;
    jev_budget_t before;
    jev_budget_t reservation;
    jev_json_t *request;
    jev_json_t *result;
    char *body;
    size_t body_len;
    uint64_t started;
    uint64_t post_timeout_ms;
    jev_err_t err;
    jev_eval_kind_t kind;
    bool ok;
    uint8_t _pad[3];
} jev_eval_t;

/* Moves `client` into `ev` (resets `client` to empty). */
void jev_eval_start(jev_eval_t *ev, jev_client_t *client,
                    const char *request_json, size_t request_len);
void jev_eval_resume_start_now(jev_eval_t *ev, uint64_t started);
void jev_eval_resume_credential(jev_eval_t *ev, bool ok,
                                const char *resolved_key, size_t key_len,
                                const jev_err_t *cred_err);
void jev_eval_resume_post_now(jev_eval_t *ev, uint64_t now);
void jev_eval_resume_post(jev_eval_t *ev, bool ok,
                          const uint8_t *raw, size_t raw_len,
                          const jev_err_t *post_err);
bool jev_eval_take_done(jev_eval_t *ev, jev_client_t *out_client,
                        jev_json_t **out_result, jev_err_t *out_err);
void jev_eval_free(jev_eval_t *ev);

/* =========================================================================
 * 3. HTTPS Transport Policy & Credential Validation (jev_http.c)
 * ========================================================================= */

#define JEV_HTTP_BODY_LIMIT         ((size_t)1048576u)
#define JEV_HTTP_URL_MAX            ((size_t)4096u)
#define JEV_HTTP_KEY_MAX            ((size_t)16384u)
#define JEV_HTTP_CONNECT_TIMEOUT_MS UINT64_C(10000)
#define JEV_HTTP_TIMEOUT_MAX_MS     UINT64_C(3600000)
#define JEV_HTTP_CAPTURE_LIMIT      ((size_t)1048580u)
#define JEV_HTTP_ARGV_COUNT         ((size_t)19u)

extern const char *const JEV_HTTP_ARGV[JEV_HTTP_ARGV_COUNT];

typedef struct jev_http_request {
    char *config;
    size_t config_len;
    uint64_t timeout;
} jev_http_request_t;

typedef enum jev_http_transport {
    JEV_TRANSPORT_AUTO   = 0,
    JEV_TRANSPORT_POOLED = 1,
    JEV_TRANSPORT_EXEC   = 2,
} jev_http_transport_t;

void jev_http_quote_curl_into(jev_buf_t *out, const char *s, size_t len);
char *jev_http_quote_curl(const char *s, size_t len, size_t *out_len);
bool jev_http_visible(const char *s, size_t len);
bool jev_http_no_nul(const char *s, size_t len);
bool jev_http_key_valid(const char *key, size_t len);
void jev_http_config_into(jev_buf_t *out, jev_str_t url, jev_str_t key,
                          jev_str_t body, uint64_t ms);
bool jev_http_valid(jev_str_t url, jev_str_t key, jev_str_t body, uint64_t timeout);

void jev_http_request_free(jev_http_request_t *r);
bool jev_http_request(jev_str_t url, jev_str_t key, jev_str_t body, uint64_t timeout,
                      jev_http_request_t *out, jev_err_t *err);

void jev_http_error(uint16_t code, jev_err_t *err);
void jev_http_transport_failed(jev_err_t *err);
void jev_http_unavailable(jev_err_t *err);

bool jev_http_status(const uint8_t *bytes, size_t len, jev_buf_t *out_body, jev_err_t *err);
bool jev_http_captured(bool started_ok, int32_t exit_code, uint32_t flags,
                       const uint8_t *stdout_bytes, size_t stdout_len,
                       jev_buf_t *out_body, jev_err_t *err);
bool jev_http_transport_parse(const char *mode, size_t len,
                              jev_http_transport_t *out, jev_err_t *err);
bool jev_http_pooled_status(uint16_t code, const uint8_t *bytes, size_t len,
                            jev_buf_t *out_body, jev_err_t *err);

bool jev_http_check_credential(const char *raw, size_t len, jev_buf_t *out_key, jev_err_t *err);
bool jev_http_cred_output(const uint8_t *bytes, size_t len, bool ok,
                          jev_buf_t *out_key, jev_err_t *err);
bool jev_http_cred_captured(bool started_ok, int32_t exit_code, uint32_t flags,
                            const uint8_t *stdout_bytes, size_t stdout_len,
                            jev_buf_t *out_key, jev_err_t *err);
bool jev_http_cred_command(const char *text, size_t len,
                           jev_strvec_t *out_argv, jev_err_t *err);

#endif /* JEV_JEV_CORE_H */
