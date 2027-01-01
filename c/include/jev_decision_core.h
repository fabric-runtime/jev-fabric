#ifndef JEV_DECISION_CORE_H
#define JEV_DECISION_CORE_H

#include "jev_base.h"
#include "jev_codec.h"
#include "jev_text.h"
#include "jev_time_core.h"
#include "jev_wire.h"

/* =========================================================================
 * Multi-Provider Decision Policy Core (ISO C23 + FTLC)
 * All structs ordered largest-alignment-first with explicit padding.
 * ========================================================================= */

/* ---- 1. Shared Decision Wire Helpers (w.c) ------------------------------ */

#define JEV_DEC_W_NAT_MAX JEV_WIRE_NAT_MAX

typedef struct jev_dec_mantissa {
    char *digits;
    size_t digits_len;
    size_t fractional;
    bool negative;
    uint8_t _pad[7];
} jev_dec_mantissa_t;

void jev_dec_mantissa_free(jev_dec_mantissa_t *m);

typedef struct jev_dec_exponent {
    size_t up;
    size_t down;
} jev_dec_exponent_t;

const jev_json_t *jev_dec_w_field_n(const jev_json_t *value, const char *key, size_t key_len);
const jev_json_t *jev_dec_w_need(const jev_json_t *value, const char *key, jev_err_t *err);
const jev_json_t *jev_dec_w_need_n(const jev_json_t *value, const char *key, size_t key_len,
                                   jev_err_t *err);
bool jev_dec_w_object(const jev_json_t *value, const jev_json_member_t **out_fields,
                      size_t *out_len, jev_err_t *err);
bool jev_dec_w_string(const jev_json_t *value, jev_str_t *out, jev_err_t *err);
bool jev_dec_w_array(const jev_json_t *value, jev_json_t *const **out_items,
                     size_t *out_len, jev_err_t *err);
bool jev_dec_w_label(const char *s, size_t len, size_t limit);
bool jev_dec_w_description(const jev_json_t *v);
bool jev_dec_w_described_or_null(const jev_json_t *v);
bool jev_dec_w_only(const jev_json_member_t *fields, size_t len,
                    const char *const *keys, size_t keys_len);
bool jev_dec_w_named(const jev_json_member_t *fields, size_t len, const char *key);
bool jev_dec_w_named_n(const jev_json_member_t *fields, size_t len,
                       const char *key, size_t key_len);
jev_json_t *jev_dec_w_indexed(jev_json_t *const *items, size_t len);
bool jev_dec_w_noul_criteria(const jev_json_t *value, jev_err_t *err);
bool jev_dec_w_question_kind(const char *kind, size_t kind_len, const jev_json_t *q,
                             jev_err_t *err);
bool jev_dec_w_model(const jev_json_t *value, jev_err_t *err);
bool jev_dec_w_scalar(const jev_json_t *value, size_t scale, uint64_t maximum,
                      uint64_t *out, jev_err_t *err);
bool jev_dec_w_decimal(const jev_json_t *value, uint64_t maximum,
                       jev_decimal_t *out, jev_err_t *err);
bool jev_dec_w_probability(const jev_json_t *value, jev_decimal_t *out, jev_err_t *err);
bool jev_dec_w_probability_sum(const jev_json_member_t *expected, size_t expected_len,
                               const jev_json_t *actual, jev_decimal_t *out, jev_err_t *err);
bool jev_dec_w_ordered(const jev_json_member_t *expected, size_t expected_len,
                       const jev_json_t *actual, jev_json_t **out_obj, jev_err_t *err);
bool jev_dec_w_within_tolerance(const jev_decimal_t *sum);
bool jev_dec_w_decimal_le(const jev_decimal_t *a, const jev_decimal_t *b);
jev_str_t jev_dec_w_zeros(const char *s, size_t len);
void jev_dec_w_plain_mantissa(const char *s, size_t len, jev_dec_mantissa_t *out);
bool jev_dec_w_exponent(const char *s, size_t len, jev_dec_exponent_t *out, jev_err_t *err);

/* ---- 2. Decision HTTP Policy (http_core.c) ------------------------------ */

#define JEV_DEC_HTTP_BYTES_MAX     ((size_t)16777216u)
#define JEV_DEC_HTTP_CAPTURE_LIMIT ((size_t)16777220u)
#define JEV_DEC_HTTP_TRANSPORT_FAILED \
    "Decision transport failed, timed out, was interrupted, or exceeded its output bound"

#define JEV_DEC_HTTP_EXTRA_HEADERS_COUNT 2u
#define JEV_DEC_HTTP_ARGV_COUNT          23u

extern const char *const JEV_DEC_HTTP_EXTRA_HEADERS[JEV_DEC_HTTP_EXTRA_HEADERS_COUNT];
extern const char *const JEV_DEC_HTTP_ARGV[JEV_DEC_HTTP_ARGV_COUNT];

typedef struct jev_dec_http_req {
    char *url;
    char *key;
    char *body;
    char *auth;
    char *config;
    jev_strvec_t extra;
    uint64_t timeout;
    size_t body_len;
    size_t config_len;
} jev_dec_http_req_t;

void jev_dec_http_req_init(jev_dec_http_req_t *r);
void jev_dec_http_req_free(jev_dec_http_req_t *r);

typedef struct jev_dec_http_exchange {
    uint8_t *bytes;
    size_t len;
    uint16_t status;
    uint8_t _pad[6];
} jev_dec_http_exchange_t;

void jev_dec_http_exchange_init(jev_dec_http_exchange_t *e);
void jev_dec_http_exchange_free(jev_dec_http_exchange_t *e);

bool jev_dec_http_visible(const char *s, size_t len);
bool jev_dec_http_key_valid(const char *key, size_t len);
void jev_dec_http_quote_curl_into(jev_buf_t *out, const char *s, size_t len);
bool jev_dec_http_host_chars(const char *s, size_t len);
jev_str_t jev_dec_http_authority(const char *url, size_t len);
bool jev_dec_http_is_local(const char *url, size_t len);
bool jev_dec_http_url_valid(const char *url, size_t len, bool allow_local);
bool jev_dec_http_auth_valid(const char *key, size_t key_len, bool local, const char *auth);
void jev_dec_http_auth_headers(const char *key, size_t key_len, const char *auth,
                               jev_strvec_t *out_names, jev_strvec_t *out_values);
void jev_dec_http_headers_config(const char *key, size_t key_len, const char *auth,
                                 jev_buf_t *out);
void jev_dec_http_safe_chunk(const char *s, size_t len, jev_buf_t *out);
bool jev_dec_http_body_config(const char *body, size_t len, size_t budget,
                              jev_buf_t *out, jev_err_t *err);
bool jev_dec_http_extra_valid(const jev_strvec_t *extra);
void jev_dec_http_config(const char *url, size_t url_len,
                         const char *key, size_t key_len,
                         const char *data, size_t data_len,
                         uint64_t ms, const char *auth,
                         const jev_strvec_t *extra, jev_buf_t *out);
bool jev_dec_http_request_with(const char *url, size_t url_len,
                               const char *key, size_t key_len,
                               const char *body, size_t body_len,
                               uint64_t timeout, bool allow_local,
                               const char *auth, const jev_strvec_t *extra,
                               jev_dec_http_req_t *out, jev_err_t *err);
bool jev_dec_http_exchange_of(uint16_t status, const uint8_t *bytes, size_t len,
                              jev_dec_http_exchange_t *out, jev_err_t *err);
bool jev_dec_http_exchange_status(const uint8_t *bytes, size_t len,
                                  jev_dec_http_exchange_t *out, jev_err_t *err);
bool jev_dec_http_captured_exchange(bool started_ok, int32_t code, uint32_t flags,
                                    const uint8_t *stdout_bytes, size_t stdout_len,
                                    jev_dec_http_exchange_t *out, jev_err_t *err);
bool jev_dec_http_accept_exchange(const jev_dec_http_exchange_t *ex,
                                  uint8_t **out_bytes, size_t *out_len, jev_err_t *err);

/* ---- 3. Provider Presets & Target Config (config.c) --------------------- */

#define JEV_DEC_API_COUNT    9u
#define JEV_DEC_PRESET_COUNT 15u

typedef struct jev_dec_static_preset {
    const char *provider;
    const char *api;
    const char *endpoint;
    const char *model;
    const char *key_env;
    const char *auth;
} jev_dec_static_preset_t;

extern const char *const JEV_DEC_APIS[JEV_DEC_API_COUNT];
extern const jev_dec_static_preset_t JEV_DEC_PRESETS[JEV_DEC_PRESET_COUNT];

typedef struct jev_dec_settings {
    char *provider;
    char *api;
    char *endpoint;
    char *model;
    char *key_env;
    char *auth;
    bool allow_local;
    uint8_t _pad[7];
} jev_dec_settings_t;

void jev_dec_settings_init(jev_dec_settings_t *s);
void jev_dec_settings_free(jev_dec_settings_t *s);
void jev_dec_settings_clone(const jev_dec_settings_t *src, jev_dec_settings_t *dst);

jev_str_t jev_dec_cfg_fallback(jev_str_t value, jev_str_t other);
jev_str_t jev_dec_cfg_canonical(jev_str_t provider);
bool jev_dec_cfg_api_valid(jev_str_t api);
const char *jev_dec_cfg_auth_for(jev_str_t api);
bool jev_dec_cfg_preset(jev_str_t provider, jev_dec_settings_t *out, jev_err_t *err);
bool jev_dec_cfg_model_valid(jev_str_t model);
jev_str_t jev_dec_cfg_canonical_model(jev_str_t model, jev_str_t api);
bool jev_dec_cfg_cloud_model(jev_str_t model);
bool jev_dec_cfg_image_capable(jev_str_t provider, jev_str_t api, jev_str_t model);
bool jev_dec_cfg_vercel_endpoint(jev_str_t endpoint);
bool jev_dec_cfg_configure_explicit(const jev_json_t *request,
                                    const jev_dec_settings_t *settings,
                                    jev_str_t model_env, jev_str_t endpoint_env,
                                    jev_str_t account, const jev_json_t *explicit_provider,
                                    jev_dec_settings_t *out, jev_err_t *err);
bool jev_dec_cfg_resolve(const jev_json_t *request,
                         jev_str_t provider_env, jev_str_t model_env,
                         jev_str_t endpoint_env, jev_str_t account,
                         jev_dec_settings_t *out, jev_err_t *err);
jev_json_t *jev_dec_cfg_descriptor(const jev_dec_static_preset_t *p);
jev_json_t *jev_dec_cfg_providers(void);

/* ---- 4. Decision Profiles (profiles.c) ---------------------------------- */

#define JEV_DEC_PROFILES_LIMIT ((size_t)65536u)

typedef struct jev_dec_profiles_doc {
    jev_json_t *profiles; /* JEV_JSON_OBJ */
    char *default_profile;
} jev_dec_profiles_doc_t;

void jev_dec_profiles_doc_init(jev_dec_profiles_doc_t *d);
void jev_dec_profiles_doc_free(jev_dec_profiles_doc_t *d);

typedef struct jev_dec_profiles_selected {
    jev_json_t *request;
    char *profile;
} jev_dec_profiles_selected_t;

void jev_dec_profiles_selected_init(jev_dec_profiles_selected_t *s);
void jev_dec_profiles_selected_free(jev_dec_profiles_selected_t *s);

bool jev_dec_prof_secret_key(const char *text, size_t len);
bool jev_dec_prof_secret_free(size_t fuel, const jev_json_t *root);
bool jev_dec_prof_document(const jev_json_t *value, jev_dec_profiles_doc_t *out, jev_err_t *err);
bool jev_dec_prof_read(const char *text, size_t len, jev_dec_profiles_doc_t *out, jev_err_t *err);
jev_json_t *jev_dec_prof_missing(const jev_json_member_t *fields, size_t len,
                                 const jev_json_t *overrides);
bool jev_dec_prof_merge(const jev_json_t *base, const jev_json_t *overrides,
                        jev_json_t **out, jev_err_t *err);
jev_json_t *jev_dec_prof_remove(const jev_json_member_t *fields, size_t len, const char *key);
jev_str_t jev_dec_prof_choose_profile(jev_str_t explicit_prof, const jev_json_t *provider,
                                      jev_str_t ambient, jev_str_t dflt);
bool jev_dec_prof_apply_document(const jev_json_t *request, const jev_dec_profiles_doc_t *doc,
                                 jev_str_t ambient, jev_dec_profiles_selected_t *out,
                                 jev_err_t *err);
bool jev_dec_prof_apply(const jev_json_t *request, const char *text, size_t len,
                        jev_str_t ambient, jev_dec_profiles_selected_t *out, jev_err_t *err);

/* ---- 5. Generated-Decision Adapters (generated.c) ----------------------- */

#define JEV_DEC_GEN_LIMIT ((size_t)16777216u)

extern const char *const JEV_DEC_GEN_SYSTEM;

bool jev_dec_gen_base64(const char *s, size_t len);
bool jev_dec_gen_body(const jev_json_t *request, jev_str_t api, jev_str_t model,
                      jev_buf_t *out, jev_err_t *err);
bool jev_dec_gen_raw_usage(const jev_json_t *value, jev_str_t api,
                           jev_json_t **out, jev_err_t *err);
bool jev_dec_gen_unwrap(const jev_json_t *value, jev_str_t api,
                        jev_json_t **out, jev_err_t *err);

/* ---- 6. Multi-Provider Wire Protocol (wire.c) --------------------------- */

#define JEV_DEC_WIRE_BYTES_MAX             ((size_t)16777216u)
#define JEV_DEC_WIRE_TYPESAFE_IMAGES       "TypeSafe-Danger-Zone-Images: true"
#define JEV_DEC_WIRE_TYPESAFE_LONG_CONTEXT "TypeSafe-Danger-Zone-Long-Context: true"

typedef struct jev_dec_counts {
    uint64_t input;
    uint64_t output;
    bool present;
    uint8_t _pad[7];
} jev_dec_counts_t;

jev_str_t jev_dec_wire_kind(jev_str_t value);
bool jev_dec_wire_clean(const char *s, size_t len);
bool jev_dec_wire_identifier(const char *s, size_t len, size_t limit);
bool jev_dec_wire_optional_model(const jev_json_t *value, jev_err_t *err);
bool jev_dec_wire_optional_string(const jev_json_t *value, size_t limit, jev_err_t *err);
bool jev_dec_wire_profile_name(const char *text, size_t len);
bool jev_dec_wire_optional_bool(const jev_json_t *value, jev_err_t *err);
bool jev_dec_wire_optional_temperature(const jev_json_t *value, jev_err_t *err);
bool jev_dec_wire_check_options(const jev_json_t *value, jev_err_t *err);
bool jev_dec_wire_base64(const char *s, size_t len);
bool jev_dec_wire_string_cost(size_t len, size_t budget, size_t *out_left);
size_t jev_dec_wire_decoded_bytes(const char *data, size_t len);
bool jev_dec_wire_typesafe_route(jev_str_t provider, jev_str_t api);
bool jev_dec_wire_validate_request(const jev_json_t *value, jev_json_t **out, jev_err_t *err);
bool jev_dec_wire_request(const char *text, size_t len, jev_json_t **out, jev_err_t *err);
bool jev_dec_wire_body(const jev_json_t *value, jev_str_t api, jev_str_t model,
                       jev_buf_t *out, jev_err_t *err);
void jev_dec_wire_headers(const jev_json_t *req, jev_str_t provider, jev_str_t api,
                          jev_strvec_t *out);
bool jev_dec_wire_maybe_usage(const jev_json_t *value, const char *in_key, const char *out_key,
                              jev_dec_counts_t *out, jev_err_t *err);
bool jev_dec_wire_raw_usage(const char *text, size_t len, jev_str_t api,
                            jev_dec_counts_t *out, jev_err_t *err);
const char *jev_dec_wire_provenance(jev_str_t api);
bool jev_dec_wire_reply(const char *text, size_t len, const jev_json_t *req,
                        jev_str_t provider, jev_str_t api, jev_str_t model,
                        jev_json_t **out, jev_err_t *err);

/* ---- 7. Local llama.cpp Readout Core (local_core.c) --------------------- */

#define JEV_DEC_LOCAL_LIMIT ((size_t)16777216u)

extern const char *const JEV_DEC_LOCAL_SYSTEM;

typedef struct jev_dec_local_label {
    char *token;
    char *key;
    jev_json_t *description;
} jev_dec_local_label_t;

typedef struct jev_dec_local_plan {
    char *id;
    char *kind;
    char *task;
    jev_dec_local_label_t *labels;
    size_t labels_len;
} jev_dec_local_plan_t;

typedef struct jev_dec_local_prepared {
    jev_dec_local_plan_t *plans;
    size_t plans_len;
    char *prefix;
    char *temperature;
} jev_dec_local_prepared_t;

void jev_dec_local_prepared_init(jev_dec_local_prepared_t *p);
void jev_dec_local_prepared_free(jev_dec_local_prepared_t *p);

typedef struct jev_dec_local_dist_entry {
    char *id;
    char *logprob;
    size_t id_len;
    size_t logprob_len;
} jev_dec_local_dist_entry_t;

typedef struct jev_dec_local_dist {
    jev_dec_local_dist_entry_t *entries;
    size_t len;
    size_t cap;
} jev_dec_local_dist_t;

void jev_dec_local_dist_init(jev_dec_local_dist_t *d);
void jev_dec_local_dist_free(jev_dec_local_dist_t *d);
const jev_dec_local_dist_entry_t *jev_dec_local_dist_get(const jev_dec_local_dist_t *d,
                                                         const char *id, size_t id_len);

bool jev_dec_local_readout_number(const jev_json_t *value, jev_str_t *out, jev_err_t *err);
bool jev_dec_local_enabled(const jev_json_t *value);
bool jev_dec_local_prepare(const jev_json_t *request, jev_str_t model,
                           uint64_t timeout, bool allow_local,
                           jev_dec_local_prepared_t *out, jev_err_t *err);
bool jev_dec_local_preflight(const jev_json_t *request, jev_err_t *err);
bool jev_dec_local_prepared_for(const jev_json_t *request, jev_str_t provider,
                                jev_str_t model, uint64_t timeout, bool allow_local,
                                jev_dec_local_prepared_t *out, jev_err_t *err);
char *jev_dec_local_server_root(const char *endpoint, size_t len, size_t *out_len);
char *jev_dec_local_close_think(const char *prompt, size_t len, size_t *out_len);
bool jev_dec_local_prefixed_id(const jev_strvec_t *prefix, const jev_strvec_t *tokens,
                               char **out_id, size_t *out_len);
bool jev_dec_local_token_id(const jev_json_t *value, char **out_id, size_t *out_len,
                            jev_err_t *err);
bool jev_dec_local_token_value(const jev_json_t *value, char **out_id, size_t *out_len,
                               jev_err_t *err);
bool jev_dec_local_distribution(const jev_json_t *value, jev_dec_local_dist_t *out,
                                jev_err_t *err);
bool jev_dec_local_collect_logs(const jev_strvec_t *ids, const jev_dec_local_dist_t *dist,
                                jev_strvec_t *out);
bool jev_dec_local_answer_fields(jev_str_t kind, const jev_dec_local_label_t *labels,
                                 size_t labels_len, const jev_json_t *stats,
                                 jev_json_t **out_obj, jev_err_t *err);
jev_json_t *jev_dec_local_label_mapping(const jev_dec_local_label_t *labels, size_t labels_len,
                                        const jev_strvec_t *ids, const jev_strvec_t *logs);

/* ---- 8. Pure Target Resolution (targets_core.c) ------------------------- */

#define JEV_DEC_TARGETS_LIMIT ((size_t)16777216u)

typedef struct jev_dec_ambient {
    const char *selector;
    const char *provider;
    const char *model;
    const char *endpoint;
    const char *account;
} jev_dec_ambient_t;

typedef struct jev_dec_prepared_target {
    jev_dec_settings_t config;
    jev_json_t *request;
    char *body;
    size_t body_len;
    char *profile;
} jev_dec_prepared_target_t;

void jev_dec_prepared_target_init(jev_dec_prepared_target_t *t);
void jev_dec_prepared_target_free(jev_dec_prepared_target_t *t);

bool jev_dec_target_resolve_with(const char *text, size_t text_len,
                                 const char *profiles_text, size_t profiles_len,
                                 const jev_dec_ambient_t *ambient,
                                 jev_dec_prepared_target_t *out, jev_err_t *err);
jev_json_t *jev_dec_target_resolution(const jev_dec_prepared_target_t *ready);

/* ---- 9. Budget Accounting & Response Decoration (decision_core.c) ------- */

#define JEV_DEC_CORE_LIMIT ((size_t)16777216u)

typedef struct jev_dec_budget {
    uint64_t remaining;
    uint64_t evaluations;
    uint64_t tokens;
    uint64_t limit;
} jev_dec_budget_t;

typedef enum jev_dec_usage_kind {
    JEV_DEC_USAGE_KNOWN   = 0,
    JEV_DEC_USAGE_UNKNOWN = 1,
    JEV_DEC_USAGE_INVALID = 2,
} jev_dec_usage_kind_t;

typedef struct jev_dec_usage {
    uint64_t input;
    uint64_t output;
    jev_dec_usage_kind_t kind;
    uint8_t _pad[4];
} jev_dec_usage_t;

typedef struct jev_dec_account_result {
    jev_dec_budget_t budget;
    const char *reason;
} jev_dec_account_result_t;

bool jev_dec_core_encode(const jev_json_t *value, jev_buf_t *out, jev_err_t *err);
jev_dec_budget_t jev_dec_core_stop_budget(jev_dec_budget_t b);
jev_dec_usage_t jev_dec_core_usage_of(bool ok, const jev_dec_counts_t *counts);
jev_json_t *jev_dec_core_usage_value(jev_dec_usage_t u);
jev_dec_budget_t jev_dec_core_overshot(jev_dec_budget_t b);
jev_dec_account_result_t jev_dec_core_account(jev_dec_budget_t b, jev_dec_usage_t u);
bool jev_dec_core_exhausted(jev_dec_budget_t b);
jev_json_t *jev_dec_core_decorate(const jev_json_t *value, jev_dec_budget_t b, const char *reason);
jev_json_t *jev_dec_core_status(const jev_json_t *value);
jev_json_t *jev_dec_core_invalid_response(const jev_dec_settings_t *config,
                                          const char *text, size_t text_len,
                                          jev_dec_usage_t usage, const jev_err_t *error);
jev_json_t *jev_dec_core_with_http_status(const jev_json_t *value, uint16_t http_status);

/* ---- 10. CLI Argument Parser & Overrides (cli_core.c) ------------------- */

typedef struct jev_dec_cli_args {
    char *path;
    char *tokens;
    char *overrides;
    uint64_t timeout;
    bool has_timeout;
    uint8_t _pad[7];
} jev_dec_cli_args_t;

void jev_dec_cli_args_init(jev_dec_cli_args_t *a);
void jev_dec_cli_args_free(jev_dec_cli_args_t *a);

bool jev_dec_cli_parse(const char *const *args, size_t argc, bool offline,
                       jev_dec_cli_args_t *out, jev_err_t *err);
bool jev_dec_cli_request(const char *text, size_t text_len,
                         const char *overrides, size_t overrides_len,
                         jev_buf_t *out, jev_err_t *err);

#endif /* JEV_DECISION_CORE_H */
