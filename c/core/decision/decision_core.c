#include "jev_decision_core.h"

#include <string.h>

bool jev_dec_core_encode(const jev_json_t *value, jev_buf_t *out, jev_err_t *err) {
    const jev_json_t *api = jev_json_field(value, "api");
    if (api && api->kind == JEV_JSON_STR &&
        jev_str_eq_c(jev_str_make(api->u.s.ptr, api->u.s.len), "llama-cpp")) {
        return jev_codec_encode_profile(value, JEV_DEC_CORE_LIMIT, 524288u, out, err);
    }
    return jev_codec_encode_with_limit(value, JEV_DEC_CORE_LIMIT, out, err);
}

jev_dec_budget_t jev_dec_core_stop_budget(jev_dec_budget_t b) {
    b.remaining = 0u;
    return b;
}

jev_dec_usage_t jev_dec_core_usage_of(bool ok, const jev_dec_counts_t *counts) {
    jev_dec_usage_t u = { .input = 0u, .output = 0u, .kind = JEV_DEC_USAGE_INVALID, ._pad = {0} };
    if (!ok) {
        u.kind = JEV_DEC_USAGE_INVALID;
        return u;
    }
    if (!counts || !counts->present) {
        u.kind = JEV_DEC_USAGE_UNKNOWN;
        return u;
    }
    u.kind = JEV_DEC_USAGE_KNOWN;
    u.input = counts->input;
    u.output = counts->output;
    return u;
}

jev_json_t *jev_dec_core_usage_value(jev_dec_usage_t u) {
    jev_json_t *obj = jev_json_obj();
    if (u.kind == JEV_DEC_USAGE_KNOWN) {
        jev_json_obj_push_c(obj, "input_tokens", jev_json_num_u64(u.input));
        jev_json_obj_push_c(obj, "output_tokens", jev_json_num_u64(u.output));
    } else {
        jev_json_obj_push_c(obj, "input_tokens", jev_json_null());
        jev_json_obj_push_c(obj, "output_tokens", jev_json_null());
    }
    return obj;
}

static uint64_t sat_add(uint64_t a, uint64_t b) {
    return (a > UINT64_MAX - b) ? UINT64_MAX : (a + b);
}

jev_dec_budget_t jev_dec_core_overshot(jev_dec_budget_t b) {
    jev_dec_budget_t res;
    res.remaining = 0u;
    res.evaluations = b.evaluations;
    res.tokens = sat_add(b.limit, UINT64_C(1));
    res.limit = b.limit;
    return res;
}

jev_dec_account_result_t jev_dec_core_account(jev_dec_budget_t b, jev_dec_usage_t u) {
    jev_dec_account_result_t res;
    if (u.kind == JEV_DEC_USAGE_UNKNOWN) {
        res.budget = jev_dec_core_stop_budget(b);
        res.reason = "unknown-usage";
        return res;
    }
    if (u.kind == JEV_DEC_USAGE_INVALID) {
        res.budget = jev_dec_core_stop_budget(b);
        res.reason = "invalid-usage";
        return res;
    }
    uint64_t left = (b.limit >= b.tokens) ? (b.limit - b.tokens) : UINT64_C(0);
    uint64_t sum = sat_add(u.input, u.output);
    if (u.input > b.limit || u.output > b.limit || sum > left) {
        res.budget = jev_dec_core_overshot(b);
        res.reason = "reported-token-limit";
        return res;
    }
    b.tokens = sat_add(b.tokens, sum);
    res.budget = b;
    res.reason = "";
    return res;
}

bool jev_dec_core_exhausted(jev_dec_budget_t b) {
    return b.remaining == 0u || b.tokens >= b.limit;
}

jev_json_t *jev_dec_core_decorate(const jev_json_t *value, jev_dec_budget_t b, const char *reason) {
    if (!value || value->kind != JEV_JSON_OBJ) {
        return jev_json_clone(value);
    }
    jev_json_t *budget_obj = jev_json_obj();
    jev_json_obj_push_c(budget_obj, "exhausted", jev_json_bool(jev_dec_core_exhausted(b)));
    jev_json_obj_push_c(budget_obj, "reason", jev_json_str_c(reason ? reason : ""));

    jev_json_t *out = jev_json_obj();
    jev_json_obj_push_c(out, "budget", budget_obj);
    for (size_t i = 0u; i < value->u.obj.len; i++) {
        const jev_json_member_t *m = &value->u.obj.fields[i];
        jev_json_obj_push(out, m->key, m->key_len, jev_json_clone(m->val));
    }
    return out;
}

jev_json_t *jev_dec_core_status(const jev_json_t *value) {
    if (!value || value->kind != JEV_JSON_OBJ) {
        return jev_json_clone(value);
    }
    if (jev_json_find_field(value->u.obj.fields, value->u.obj.len, "status")) {
        return jev_json_clone(value);
    }
    jev_json_t *out = jev_json_obj();
    jev_json_obj_push_c(out, "status", jev_json_str_c("ok"));
    for (size_t i = 0u; i < value->u.obj.len; i++) {
        const jev_json_member_t *m = &value->u.obj.fields[i];
        jev_json_obj_push(out, m->key, m->key_len, jev_json_clone(m->val));
    }
    return out;
}

jev_json_t *jev_dec_core_invalid_response(const jev_dec_settings_t *config,
                                          const char *text, size_t text_len,
                                          jev_dec_usage_t usage, const jev_err_t *error) {
    jev_json_t *parsed = NULL;
    jev_err_t tmp_err;
    jev_err_init(&tmp_err);
    bool has_parsed = jev_codec_read_with_limit(text, text_len, JEV_DEC_CORE_LIMIT,
                                                &parsed, &tmp_err);
    jev_err_free(&tmp_err);

    jev_json_t *err_obj = jev_json_obj();
    jev_json_obj_push_c(err_obj, "code", jev_json_num_i64(error ? (int64_t)error->code : 0));
    jev_json_obj_push_c(err_obj, "message", jev_json_str_c(jev_err_msg(error)));

    jev_json_t *out = jev_json_obj();
    jev_json_obj_push_c(out, "status", jev_json_str_c("error"));
    jev_json_obj_push_c(out, "provider", jev_json_str_c(config && config->provider ? config->provider : ""));
    jev_json_obj_push_c(out, "api", jev_json_str_c(config && config->api ? config->api : ""));
    jev_json_obj_push_c(out, "model", jev_json_str_c(config && config->model ? config->model : ""));
    jev_json_obj_push_c(out, "answers", jev_json_obj());
    jev_json_obj_push_c(out, "usage", jev_dec_core_usage_value(usage));
    jev_json_obj_push_c(out, "rawJson", jev_json_str(text, text_len));
    jev_json_obj_push_c(out, "error", err_obj);
    if (has_parsed && parsed) {
        jev_json_obj_push_c(out, "raw", parsed);
    } else {
        jev_json_obj_push_c(out, "rawText", jev_json_str(text, text_len));
    }
    return out;
}

jev_json_t *jev_dec_core_with_http_status(const jev_json_t *value, uint16_t http_status) {
    if (!value || value->kind != JEV_JSON_OBJ) {
        return jev_json_clone(value);
    }
    jev_json_t *out = jev_json_obj();
    jev_json_obj_push_c(out, "httpStatus", jev_json_num_u64((uint64_t)http_status));
    for (size_t i = 0u; i < value->u.obj.len; i++) {
        const jev_json_member_t *m = &value->u.obj.fields[i];
        jev_json_obj_push(out, m->key, m->key_len, jev_json_clone(m->val));
    }
    return out;
}
