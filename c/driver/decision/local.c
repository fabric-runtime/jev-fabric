#include "jev_decision.h"
#include "jev_decision_math.h"
#include "jev_spool_core.h"
#include "jev_sys.h"

#include <stdlib.h>
#include <string.h>

typedef struct local_bag {
    jev_json_t **raw;
    size_t raw_len;
    size_t raw_cap;
    size_t left;
    uint64_t input;
    uint64_t output;
    bool has_input;
    bool has_output;
    bool had;
    bool pending;
    uint8_t _pad[4];
} local_bag_t;

typedef struct local_ctx {
    char *root;
    size_t root_len;
    const char *key;
    size_t key_len;
    const char *model;
    size_t model_len;
    const char *temperature;
    size_t temperature_len;
    const char *prefix;
    size_t prefix_len;
    uint64_t started;
    uint64_t timeout;
    bool allow_local;
    uint8_t _pad[7];
} local_ctx_t;

static void bag_init(local_bag_t *bag) {
    bag->raw = NULL;
    bag->raw_len = 0u;
    bag->raw_cap = 0u;
    bag->left = (size_t)8388608u;
    bag->input = UINT64_C(0);
    bag->output = UINT64_C(0);
    bag->has_input = true;
    bag->has_output = true;
    bag->had = false;
    bag->pending = false;
    memset(bag->_pad, 0, sizeof(bag->_pad));
}

static void bag_free(local_bag_t *bag) {
    for (size_t i = 0u; i < bag->raw_len; i++) {
        jev_json_free(bag->raw[i]);
    }
    free(bag->raw);
    bag->raw = NULL;
    bag->raw_len = 0u;
    bag->raw_cap = 0u;
}

static void bag_prepend(local_bag_t *bag, jev_json_t *entry) {
    if (bag->raw_len == bag->raw_cap) {
        size_t ncap = bag->raw_cap == 0u ? 8u : (bag->raw_cap * 2u);
        bag->raw = (jev_json_t **)jev_xrealloc(bag->raw, ncap * sizeof(jev_json_t *));
        bag->raw_cap = ncap;
    }
    if (bag->raw_len > 0u) {
        memmove(bag->raw + 1, bag->raw, bag->raw_len * sizeof(jev_json_t *));
    }
    bag->raw[0] = entry;
    bag->raw_len++;
}

static bool ctx_remaining(const local_ctx_t *ctx, uint64_t *out_ms, jev_err_t *err) {
    uint64_t now = jev_sys_now_ms();
    uint64_t elapsed = (now > ctx->started) ? (now - ctx->started) : UINT64_C(0);
    if (elapsed >= ctx->timeout) {
        jev_err_set(err, 22, "local evaluation deadline expired");
        return false;
    }
    if (out_ms) *out_ms = ctx->timeout - elapsed;
    return true;
}

/* Takes ownership of `depth` and `body`. */
static bool bag_retain(local_bag_t *bag,
                       const char *path,
                       jev_json_t *depth,
                       jev_json_t *body,
                       const char *text, size_t text_len,
                       uint16_t status,
                       jev_err_t *err) {
    jev_json_t *entry = jev_json_obj();
    jev_json_obj_push_c(entry, "path", jev_json_str_c(path));
    jev_json_obj_push_c(entry, "n_probs", depth);
    jev_json_obj_push_c(entry, "httpStatus", jev_json_num_u64((uint64_t)status));
    jev_json_obj_push_c(entry, "body", body);
    jev_json_obj_push_c(entry, "text", jev_json_str(text ? text : "", text ? text_len : 0u));

    bool ok = false;
    size_t next_left = 0u;
    jev_err_t tmp_err;
    jev_err_init(&tmp_err);

    jev_buf_t serialized;
    jev_buf_init(&serialized);
    if (jev_codec_encode_profile(entry, JEV_DEC_LOCAL_LIMIT, 400000u, &serialized, &tmp_err)) {
        jev_json_t *charged_obj = jev_json_obj();
        jev_json_obj_push_c(charged_obj, "raw", jev_json_clone(entry));
        jev_json_obj_push_c(charged_obj, "rawJson",
                            jev_json_str(jev_buf_cstr(&serialized), serialized.len));
        jev_buf_t charged;
        jev_buf_init(&charged);
        if (jev_codec_encode_profile(charged_obj, JEV_DEC_LOCAL_LIMIT, 400000u,
                                     &charged, &tmp_err)) {
            jev_json_t *preview = jev_json_arr();
            jev_json_arr_push(preview, jev_json_clone(entry));
            for (size_t i = 0u; i < bag->raw_len; i++) {
                jev_json_arr_push(preview, jev_json_clone(bag->raw[i]));
            }
            jev_buf_t preview_buf;
            jev_buf_init(&preview_buf);
            if (jev_codec_encode_profile(preview, JEV_DEC_LOCAL_LIMIT, 400000u,
                                         &preview_buf, &tmp_err)) {
                if (charged.len <= bag->left) {
                    next_left = bag->left - charged.len;
                    ok = true;
                }
            }
            jev_buf_free(&preview_buf);
            jev_json_free(preview);
        }
        jev_buf_free(&charged);
        jev_json_free(charged_obj);
    }
    jev_buf_free(&serialized);
    jev_err_free(&tmp_err);

    if (!ok) {
        jev_json_free(entry);
        jev_err_set(err, 22, "local raw retention byte/work limit; current response not retained");
        return false;
    }

    bag->left = next_left;
    bag_prepend(bag, entry);
    return true;
}

static bool captured_count(const jev_json_t *value, uint64_t *out) {
    if (!value) return false;
    jev_err_t tmp_err;
    jev_err_init(&tmp_err);
    bool ok = jev_dec_w_scalar(value, 0u, JEV_DEC_W_NAT_MAX, out, &tmp_err);
    jev_err_free(&tmp_err);
    return ok;
}

static void add_count(bool *has_a, uint64_t *a, bool has_b, uint64_t b) {
    if (!(*has_a) || !has_b) {
        *has_a = false;
        *a = UINT64_C(0);
        return;
    }
    if (b <= JEV_DEC_W_NAT_MAX - *a) {
        *a += b;
    } else {
        *has_a = false;
        *a = UINT64_C(0);
    }
}

static void bag_account(local_bag_t *bag, bool completion, const jev_json_t *value) {
    if (!completion) return;
    uint64_t in_val = 0u;
    uint64_t out_val = 0u;
    bool has_in = captured_count(jev_json_field(value, "tokens_evaluated"), &in_val);
    bool has_out = captured_count(jev_json_field(value, "tokens_predicted"), &out_val);
    add_count(&bag->has_input, &bag->input, has_in, in_val);
    add_count(&bag->has_output, &bag->output, has_out, out_val);
    bag->had = true;
    bag->pending = false;
}

static bool local_readout(const char *text, size_t len, bool large,
                          jev_json_t **out, jev_err_t *err) {
    if (large) {
        return jev_codec_read_profile(text, len, JEV_DEC_LOCAL_LIMIT, 524288u, out, err);
    }
    return jev_codec_read_with_limit(text, len, JEV_DEC_LOCAL_LIMIT, out, err);
}

static bool local_post(local_bag_t *bag, const local_ctx_t *ctx,
                       const char *path, const jev_json_t *body,
                       jev_http_client_t *cached,
                       jev_json_t **out_parsed, jev_err_t *err) {
    *out_parsed = NULL;
    jev_buf_t encoded;
    jev_buf_init(&encoded);
    if (!jev_codec_encode_with_limit(body, JEV_DEC_LOCAL_LIMIT, &encoded, err)) {
        jev_buf_free(&encoded);
        return false;
    }

    uint64_t ms = 0u;
    if (!ctx_remaining(ctx, &ms, err)) {
        jev_buf_free(&encoded);
        return false;
    }

    bool completion = (strcmp(path, "/completion") == 0);
    if (completion) {
        bag->pending = true;
    }

    jev_buf_t url;
    jev_buf_init_cap(&url, ctx->root_len + strlen(path));
    jev_buf_append(&url, ctx->root, ctx->root_len);
    jev_buf_append_c(&url, path);

    jev_dec_http_exchange_t ex;
    jev_dec_http_exchange_init(&ex);
    bool ex_ok = jev_dec_http_exchange(jev_buf_cstr(&url), url.len,
                                       ctx->key, ctx->key_len,
                                       jev_buf_cstr(&encoded), encoded.len,
                                       ms, ctx->allow_local, "bearer",
                                       cached, &ex, err);
    jev_buf_free(&url);
    jev_buf_free(&encoded);
    if (!ex_ok) {
        jev_dec_http_exchange_free(&ex);
        return false;
    }

    const jev_json_t *np = jev_json_field(body, "n_probs");
    jev_json_t *depth = np ? jev_json_clone(np) : jev_json_null();

    jev_buf_t text;
    jev_buf_init(&text);
    jev_err_t dec_err;
    jev_err_init(&dec_err);
    bool utf8_ok = jev_codec_decode_utf8_with_limit(ex.bytes, ex.len,
                                                    JEV_DEC_LOCAL_LIMIT,
                                                    &text, &dec_err);
    if (!utf8_ok) {
        size_t b64_len = 0u;
        char *b64 = jev_spool_base64_encode(ex.bytes, ex.len, &b64_len);
        jev_json_t *b64_obj = jev_json_obj();
        jev_json_obj_push_c(b64_obj, "encoding", jev_json_str_c("base64"));
        jev_json_obj_push_c(b64_obj, "data", jev_json_str(b64, b64_len));
        free(b64);

        uint16_t status = ex.status;
        jev_dec_http_exchange_free(&ex);
        jev_buf_free(&text);

        if (!bag_retain(bag, path, depth, b64_obj, "", 0u, status, err)) {
            jev_err_free(&dec_err);
            return false;
        }
        jev_err_move(err, &dec_err);
        return false;
    }
    jev_err_free(&dec_err);
    uint16_t status = ex.status;
    jev_dec_http_exchange_free(&ex);

    jev_json_t *parsed = NULL;
    jev_err_t parse_err;
    jev_err_init(&parse_err);
    if (!local_readout(jev_buf_cstr(&text), text.len, completion, &parsed, &parse_err)) {
        bool ret_ok = bag_retain(bag, path, depth, jev_json_null(),
                                 jev_buf_cstr(&text), text.len, status, err);
        jev_buf_free(&text);
        if (!ret_ok) {
            jev_err_free(&parse_err);
            return false;
        }
        jev_err_move(err, &parse_err);
        return false;
    }
    jev_err_free(&parse_err);

    bag_account(bag, completion, parsed);
    if (!bag_retain(bag, path, depth, jev_json_clone(parsed),
                    jev_buf_cstr(&text), text.len, status, err)) {
        jev_buf_free(&text);
        jev_json_free(parsed);
        return false;
    }
    jev_buf_free(&text);

    if (status < 200u || status >= 300u) {
        jev_json_free(parsed);
        jev_err_setf(err, (int32_t)status, "local decision HTTP status %u", (unsigned)status);
        return false;
    }
    if (!ctx_remaining(ctx, NULL, err)) {
        jev_json_free(parsed);
        return false;
    }
    *out_parsed = parsed;
    return true;
}

static bool local_tokenize(local_bag_t *bag, const local_ctx_t *ctx,
                           const char *content, size_t content_len,
                           jev_http_client_t *cached,
                           jev_strvec_t *out, jev_err_t *err) {
    jev_json_t *req = jev_json_obj();
    jev_json_obj_push_c(req, "model", jev_json_str(ctx->model, ctx->model_len));
    jev_json_obj_push_c(req, "content", jev_json_str(content, content_len));
    jev_json_obj_push_c(req, "add_special", jev_json_bool(false));
    jev_json_obj_push_c(req, "parse_special", jev_json_bool(false));

    jev_json_t *value = NULL;
    bool ok = local_post(bag, ctx, "/tokenize", req, cached, &value, err);
    jev_json_free(req);
    if (!ok) return false;

    const jev_json_t *tfield = jev_dec_w_need(value, "tokens", err);
    if (!tfield) {
        jev_json_free(value);
        return false;
    }
    jev_json_t *const *arr = NULL;
    size_t arr_len = 0u;
    if (!jev_dec_w_array(tfield, &arr, &arr_len, err)) {
        jev_json_free(value);
        return false;
    }

    jev_strvec_init(out);
    for (size_t i = 0u; i < arr_len; i++) {
        char *id = NULL;
        size_t id_len = 0u;
        if (!jev_dec_local_token_value(arr[i], &id, &id_len, err)) {
            jev_strvec_free(out);
            jev_json_free(value);
            return false;
        }
        jev_strvec_push_take(out, id, id_len);
    }
    jev_json_free(value);
    return true;
}

static bool local_label_tokens(local_bag_t *bag, const local_ctx_t *ctx,
                               const jev_dec_local_label_t *labels, size_t labels_len,
                               const jev_strvec_t *newline,
                               jev_http_client_t *cached,
                               jev_strvec_t *out_seen, jev_err_t *err) {
    jev_strvec_init(out_seen);
    for (size_t i = 0u; i < labels_len; i++) {
        const char *tok = labels[i].token ? labels[i].token : "";
        size_t tlen = strlen(tok);

        jev_buf_t with_nl;
        jev_buf_init_cap(&with_nl, 1u + tlen);
        jev_buf_push(&with_nl, '\n');
        jev_buf_append(&with_nl, tok, tlen);

        jev_strvec_t tokens;
        jev_strvec_init(&tokens);
        bool ok = local_tokenize(bag, ctx, jev_buf_cstr(&with_nl), with_nl.len,
                                 cached, &tokens, err);
        jev_buf_free(&with_nl);
        if (!ok) {
            jev_strvec_free(&tokens);
            jev_strvec_free(out_seen);
            return false;
        }

        char *id = NULL;
        size_t id_len = 0u;
        bool has_prefixed = jev_dec_local_prefixed_id(newline, &tokens, &id, &id_len);
        jev_strvec_free(&tokens);

        if (!has_prefixed) {
            jev_strvec_t alone;
            jev_strvec_init(&alone);
            if (!local_tokenize(bag, ctx, tok, tlen, cached, &alone, err)) {
                jev_strvec_free(&alone);
                jev_strvec_free(out_seen);
                return false;
            }
            if (alone.len != 1u) {
                jev_strvec_free(&alone);
                jev_strvec_free(out_seen);
                jev_err_set(err, 22, "local answer label is not a single token");
                return false;
            }
            id = jev_xstrndup(alone.items[0], alone.lens[0]);
            id_len = alone.lens[0];
            jev_strvec_free(&alone);
        }

        if (jev_strvec_contains(out_seen, id, id_len)) {
            free(id);
            jev_strvec_free(out_seen);
            jev_err_set(err, 22, "local answer labels share a token");
            return false;
        }
        jev_strvec_push_take(out_seen, id, id_len);
    }
    return true;
}

static bool local_render_prompt(local_bag_t *bag, const local_ctx_t *ctx,
                                const char *task,
                                jev_http_client_t *cached,
                                char **out_prompt, size_t *out_len,
                                jev_err_t *err) {
    size_t task_len = task ? strlen(task) : 0u;
    jev_buf_t user_msg;
    jev_buf_init_cap(&user_msg, ctx->prefix_len + task_len);
    jev_buf_append(&user_msg, ctx->prefix, ctx->prefix_len);
    if (task_len > 0u) jev_buf_append(&user_msg, task, task_len);

    jev_json_t *sys_msg = jev_json_obj();
    jev_json_obj_push_c(sys_msg, "role", jev_json_str_c("system"));
    jev_json_obj_push_c(sys_msg, "content", jev_json_str_c(JEV_DEC_LOCAL_SYSTEM));

    jev_json_t *usr_msg = jev_json_obj();
    jev_json_obj_push_c(usr_msg, "role", jev_json_str_c("user"));
    jev_json_obj_push_c(usr_msg, "content", jev_json_str(jev_buf_cstr(&user_msg), user_msg.len));
    jev_buf_free(&user_msg);

    jev_json_t *messages = jev_json_arr();
    jev_json_arr_push(messages, sys_msg);
    jev_json_arr_push(messages, usr_msg);

    jev_json_t *kwargs = jev_json_obj();
    jev_json_obj_push_c(kwargs, "enable_thinking", jev_json_bool(false));

    jev_json_t *req = jev_json_obj();
    jev_json_obj_push_c(req, "model", jev_json_str(ctx->model, ctx->model_len));
    jev_json_obj_push_c(req, "messages", messages);
    jev_json_obj_push_c(req, "chat_template_kwargs", kwargs);

    jev_json_t *value = NULL;
    bool ok = local_post(bag, ctx, "/apply-template", req, cached, &value, err);
    jev_json_free(req);
    if (!ok) return false;

    const jev_json_t *pfield = jev_dec_w_need(value, "prompt", err);
    jev_str_t prompt_s;
    if (!pfield || !jev_dec_w_string(pfield, &prompt_s, err)) {
        jev_json_free(value);
        return false;
    }

    *out_prompt = jev_dec_local_close_think(prompt_s.ptr, prompt_s.len, out_len);
    jev_json_free(value);
    return true;
}

static bool local_read_depths(local_bag_t *bag, const local_ctx_t *ctx,
                              const char *prompt, size_t prompt_len,
                              const jev_strvec_t *ids,
                              const size_t *depths, size_t depths_len,
                              jev_http_client_t *cached,
                              jev_strvec_t *out_logs, jev_err_t *err) {
    for (size_t i = 0u; i < depths_len; i++) {
        jev_json_t *req = jev_json_obj();
        jev_json_obj_push_c(req, "model", jev_json_str(ctx->model, ctx->model_len));
        jev_json_obj_push_c(req, "prompt", jev_json_str(prompt, prompt_len));
        jev_json_obj_push_c(req, "n_predict", jev_json_num_c("1"));
        jev_json_obj_push_c(req, "n_probs", jev_json_num_u64((uint64_t)depths[i]));
        jev_json_obj_push_c(req, "post_sampling_probs", jev_json_bool(false));
        jev_json_obj_push_c(req, "cache_prompt", jev_json_bool(true));
        jev_json_obj_push_c(req, "temperature", jev_json_num_c("0"));

        jev_json_t *value = NULL;
        bool ok = local_post(bag, ctx, "/completion", req, cached, &value, err);
        jev_json_free(req);
        if (!ok) return false;

        jev_dec_local_dist_t dist;
        jev_dec_local_dist_init(&dist);
        bool dist_ok = jev_dec_local_distribution(value, &dist, err);
        jev_json_free(value);
        if (!dist_ok) {
            jev_dec_local_dist_free(&dist);
            return false;
        }

        jev_strvec_t logs;
        jev_strvec_init(&logs);
        bool collected = jev_dec_local_collect_logs(ids, &dist, &logs);
        jev_dec_local_dist_free(&dist);
        if (collected) {
            *out_logs = logs;
            return true;
        }
        jev_strvec_free(&logs);
    }

    jev_err_set(err, 22, "local labels missing from top 32768 tokens");
    return false;
}

static bool local_answer_one(local_bag_t *bag, const local_ctx_t *ctx,
                             const jev_dec_local_plan_t *plan,
                             jev_http_client_t *cached,
                             jev_json_t **out_ans, jev_err_t *err) {
    *out_ans = NULL;
    jev_strvec_t newline;
    jev_strvec_init(&newline);
    if (!local_tokenize(bag, ctx, "\n", 1u, cached, &newline, err)) {
        jev_strvec_free(&newline);
        return false;
    }

    jev_strvec_t ids;
    jev_strvec_init(&ids);
    if (!local_label_tokens(bag, ctx, plan->labels, plan->labels_len,
                            &newline, cached, &ids, err)) {
        jev_strvec_free(&newline);
        jev_strvec_free(&ids);
        return false;
    }
    jev_strvec_free(&newline);

    char *prompt = NULL;
    size_t prompt_len = 0u;
    if (!local_render_prompt(bag, ctx, plan->task, cached, &prompt, &prompt_len, err)) {
        jev_strvec_free(&ids);
        return false;
    }

    size_t depth = 16u * ids.len;
    if (depth < 256u) depth = 256u;
    const size_t depths[3] = { depth, 4096u, 32768u };

    jev_strvec_t logs;
    jev_strvec_init(&logs);
    bool rd_ok = local_read_depths(bag, ctx, prompt, prompt_len, &ids,
                                   depths, 3u, cached, &logs, err);
    free(prompt);
    if (!rd_ok) {
        jev_strvec_free(&ids);
        jev_strvec_free(&logs);
        return false;
    }

    jev_buf_t joined;
    jev_buf_init(&joined);
    for (size_t i = 0u; i < logs.len; i++) {
        if (i > 0u) jev_buf_push(&joined, '\n');
        jev_buf_append(&joined, logs.items[i], logs.lens[i]);
    }

    jev_buf_t encoded_stats;
    jev_buf_init(&encoded_stats);
    bool math_ok = jev_decision_math_statistics(ctx->temperature, ctx->temperature_len,
                                                jev_buf_cstr(&joined), joined.len,
                                                &encoded_stats, err);
    jev_buf_free(&joined);
    if (!math_ok) {
        jev_buf_free(&encoded_stats);
        jev_strvec_free(&ids);
        jev_strvec_free(&logs);
        return false;
    }

    jev_json_t *stats = NULL;
    bool read_ok = jev_codec_read(jev_buf_cstr(&encoded_stats), encoded_stats.len,
                                  &stats, err);
    jev_buf_free(&encoded_stats);
    if (!read_ok) {
        jev_json_free(stats);
        jev_strvec_free(&ids);
        jev_strvec_free(&logs);
        return false;
    }

    jev_json_t *ans = NULL;
    bool fields_ok = jev_dec_local_answer_fields(jev_str_c(plan->kind ? plan->kind : ""),
                                                 plan->labels, plan->labels_len,
                                                 stats, &ans, err);
    jev_json_free(stats);
    if (!fields_ok) {
        jev_json_free(ans);
        jev_strvec_free(&ids);
        jev_strvec_free(&logs);
        return false;
    }

    if (!ctx_remaining(ctx, NULL, err)) {
        jev_json_free(ans);
        jev_strvec_free(&ids);
        jev_strvec_free(&logs);
        return false;
    }

    jev_json_t *prov = jev_json_obj();
    jev_json_obj_push_c(prov, "kind", jev_json_str_c("token-logprobs"));
    jev_json_obj_push_c(prov, "nativeProbabilities", jev_json_bool(false));
    jev_json_obj_push_c(prov, "method", jev_json_str_c("label-softmax"));
    jev_json_obj_push_c(prov, "temperature", jev_json_num(ctx->temperature, ctx->temperature_len));
    jev_json_obj_push_c(prov, "labels",
                        jev_dec_local_label_mapping(plan->labels, plan->labels_len, &ids, &logs));
    jev_json_obj_push_c(ans, "provenance", prov);

    jev_strvec_free(&ids);
    jev_strvec_free(&logs);
    *out_ans = ans;
    return true;
}

static jev_json_t *count_json(bool has_val, uint64_t val, bool known) {
    if (has_val && known) {
        return jev_json_num_u64(val);
    }
    return jev_json_null();
}

/* Takes ownership of `answers` and `error_json`. */
static bool local_envelope(const char *provider, size_t provider_len,
                           const char *model, size_t model_len,
                           const local_bag_t *bag,
                           jev_json_t *answers,
                           const char *status,
                           jev_json_t *error_json,
                           jev_json_t **out_doc,
                           jev_err_t *err) {
    *out_doc = NULL;
    jev_json_t *original = jev_json_arr();
    for (size_t i = bag->raw_len; i > 0u; i--) {
        jev_json_arr_push(original, jev_json_clone(bag->raw[i - 1u]));
    }

    jev_buf_t raw_json;
    jev_buf_init(&raw_json);
    if (!jev_codec_encode_profile(original, JEV_DEC_LOCAL_LIMIT, 524288u, &raw_json, err)) {
        jev_buf_free(&raw_json);
        jev_json_free(original);
        jev_json_free(answers);
        jev_json_free(error_json);
        return false;
    }

    bool known = bag->had && !bag->pending;

    jev_json_t *usage = jev_json_obj();
    jev_json_obj_push_c(usage, "input_tokens", count_json(bag->has_input, bag->input, known));
    jev_json_obj_push_c(usage, "output_tokens", count_json(bag->has_output, bag->output, known));

    jev_json_t *prov = jev_json_obj();
    jev_json_obj_push_c(prov, "kind", jev_json_str_c("token-logprobs"));
    jev_json_obj_push_c(prov, "nativeProbabilities", jev_json_bool(false));
    jev_json_obj_push_c(prov, "method", jev_json_str_c("label-softmax"));

    jev_json_t *doc = jev_json_obj();
    jev_json_obj_push_c(doc, "provider", jev_json_str(provider, provider_len));
    jev_json_obj_push_c(doc, "api", jev_json_str_c("llama-cpp"));
    jev_json_obj_push_c(doc, "model", jev_json_str(model, model_len));
    jev_json_obj_push_c(doc, "status", jev_json_str_c(status));
    jev_json_obj_push_c(doc, "error", error_json);
    jev_json_obj_push_c(doc, "answers", answers);
    jev_json_obj_push_c(doc, "usage", usage);
    jev_json_obj_push_c(doc, "provenance", prov);
    jev_json_obj_push_c(doc, "raw", original);
    jev_json_obj_push_c(doc, "rawJson", jev_json_str(jev_buf_cstr(&raw_json), raw_json.len));
    jev_json_obj_push_c(doc, "rawComplete", jev_json_bool(strcmp(status, "ok") == 0));
    jev_buf_free(&raw_json);

    if (!jev_codec_validate_profile(doc, JEV_DEC_LOCAL_LIMIT, 524288u, err)) {
        jev_json_free(doc);
        return false;
    }

    *out_doc = doc;
    return true;
}

bool jev_dec_local_evaluate(const jev_json_t *request,
                            const char *provider, size_t provider_len,
                            const char *model, size_t model_len,
                            const char *endpoint, size_t endpoint_len,
                            const char *key, size_t key_len,
                            uint64_t timeout, bool allow_local,
                            jev_http_client_t *cached,
                            jev_json_t **out,
                            jev_err_t *err) {
    if (out) *out = NULL;
    uint64_t started = jev_sys_now_ms();

    const char *prov = provider ? provider : "";
    size_t plen = provider ? provider_len : 0u;
    const char *mod = model ? model : "";
    size_t mlen = model ? model_len : 0u;
    const char *ep = endpoint ? endpoint : "";
    size_t elen = endpoint ? endpoint_len : 0u;
    const char *k = key ? key : "";
    size_t klen = key ? key_len : 0u;

    jev_dec_local_prepared_t prepared;
    jev_dec_local_prepared_init(&prepared);
    if (!jev_dec_local_prepared_for(request, jev_str_make(prov, plen),
                                    jev_str_make(mod, mlen),
                                    timeout, allow_local, &prepared, err)) {
        jev_dec_local_prepared_free(&prepared);
        return false;
    }

    size_t root_len = 0u;
    char *root = jev_dec_local_server_root(ep, elen, &root_len);

    local_ctx_t ctx = {
        .root = root,
        .root_len = root_len,
        .key = k,
        .key_len = klen,
        .model = mod,
        .model_len = mlen,
        .temperature = prepared.temperature ? prepared.temperature : "",
        .temperature_len = prepared.temperature ? strlen(prepared.temperature) : 0u,
        .prefix = prepared.prefix ? prepared.prefix : "",
        .prefix_len = prepared.prefix ? strlen(prepared.prefix) : 0u,
        .started = started,
        .timeout = timeout,
        .allow_local = allow_local,
        ._pad = {0},
    };

    local_bag_t bag;
    bag_init(&bag);

    jev_json_t *answers = jev_json_obj();
    for (size_t i = 0u; i < prepared.plans_len; i++) {
        jev_json_t *ans = NULL;
        jev_err_t ans_err;
        jev_err_init(&ans_err);
        if (local_answer_one(&bag, &ctx, &prepared.plans[i], cached, &ans, &ans_err)) {
            jev_json_obj_push_c(answers, prepared.plans[i].id ? prepared.plans[i].id : "", ans);
            jev_err_free(&ans_err);
        } else {
            jev_json_free(answers);
            jev_json_t *err_obj = jev_json_obj();
            jev_json_obj_push_c(err_obj, "code", jev_json_num_i64((int64_t)ans_err.code));
            jev_json_obj_push_c(err_obj, "message", jev_json_str_c(jev_err_msg(&ans_err)));
            jev_err_free(&ans_err);

            bool ok = local_envelope(prov, plen, mod, mlen, &bag,
                                     jev_json_obj(), "error", err_obj,
                                     out, err);
            bag_free(&bag);
            free(root);
            jev_dec_local_prepared_free(&prepared);
            return ok;
        }
    }

    bool ok = local_envelope(prov, plen, mod, mlen, &bag,
                             answers, "ok", jev_json_null(),
                             out, err);
    bag_free(&bag);
    free(root);
    jev_dec_local_prepared_free(&prepared);
    return ok;
}
