#include "jev_decision_core.h"

#include <stdlib.h>
#include <string.h>

void jev_dec_cli_args_init(jev_dec_cli_args_t *a) {
    if (!a) return;
    a->path = NULL;
    a->tokens = NULL;
    a->overrides = NULL;
    a->timeout = 0u;
    a->has_timeout = false;
    memset(a->_pad, 0, sizeof(a->_pad));
}

void jev_dec_cli_args_free(jev_dec_cli_args_t *a) {
    if (!a) return;
    free(a->path);
    free(a->tokens);
    free(a->overrides);
    jev_dec_cli_args_init(a);
}

static const char *flag_key(const char *text) {
    if (strcmp(text, "--provider") == 0) return "provider";
    if (strcmp(text, "--model") == 0) return "model";
    if (strcmp(text, "--profile") == 0) return "profile";
    if (strcmp(text, "--api") == 0) return "api";
    if (strcmp(text, "--endpoint") == 0) return "endpoint";
    if (strcmp(text, "--timeout-ms") == 0) return "timeout";
    return "";
}

static bool unique_timeout(bool has_prev, uint64_t value, uint64_t *out, jev_err_t *err) {
    if (has_prev) {
        jev_err_set(err, 2, "specify the timeout only once");
        return false;
    }
    *out = value;
    return true;
}

static bool parse_timeout(const char *raw, size_t len, uint64_t max_ms,
                          uint64_t *out, jev_err_t *err) {
    return jev_time_parse(raw, len, max_ms, out, err);
}

bool jev_dec_cli_parse(const char *const *args, size_t argc, bool offline,
                       jev_dec_cli_args_t *out, jev_err_t *err) {
    jev_strvec_t field_keys, field_vals, positional;
    jev_strvec_init(&field_keys);
    jev_strvec_init(&field_vals);
    jev_strvec_init(&positional);

    uint64_t timeout = 0u;
    bool has_timeout = false;
    const char *pending = "";
    bool literal = false;

    for (size_t i = 0u; i < argc; i++) {
        const char *text = args[i] ? args[i] : "";
        size_t tlen = strlen(text);
        if (pending[0] != '\0') {
            if (strcmp(pending, "timeout") == 0) {
                uint64_t ms = 0u;
                if (!parse_timeout(text, tlen, UINT64_C(3600000), &ms, err) ||
                    !unique_timeout(has_timeout, ms, &timeout, err)) {
                    jev_strvec_free(&field_keys);
                    jev_strvec_free(&field_vals);
                    jev_strvec_free(&positional);
                    return false;
                }
                has_timeout = true;
            } else {
                if (tlen == 0u) {
                    jev_strvec_free(&field_keys);
                    jev_strvec_free(&field_vals);
                    jev_strvec_free(&positional);
                    jev_err_set(err, 22, "Decision flag requires a nonempty value");
                    return false;
                }
                jev_strvec_push(&field_keys, pending);
                jev_strvec_push_n(&field_vals, text, tlen);
            }
            pending = "";
            jev_strvec_free(&positional);
            jev_strvec_init(&positional);
            literal = false;
            continue;
        }
        if (literal || tlen == 0u || text[0] != '-') {
            jev_strvec_push_n(&positional, text, tlen);
            continue;
        }
        if (positional.len > 0u) {
            jev_strvec_free(&field_keys);
            jev_strvec_free(&field_vals);
            jev_strvec_free(&positional);
            jev_err_set(err, 22, "Decision flags must precede the request file");
            return false;
        }
        const char *key = flag_key(text);
        if (key[0] == '\0' && strcmp(text, "--") != 0) {
            jev_strvec_free(&field_keys);
            jev_strvec_free(&field_vals);
            jev_strvec_free(&positional);
            jev_err_set(err, 22, "Unknown decision flag");
            return false;
        }
        if (key[0] != '\0' && jev_strvec_contains(&field_keys, key, strlen(key))) {
            jev_strvec_free(&field_keys);
            jev_strvec_free(&field_vals);
            jev_strvec_free(&positional);
            jev_err_set(err, 22, "Duplicate decision flag");
            return false;
        }
        pending = key;
        literal = (strcmp(text, "--") == 0);
    }

    if (pending[0] != '\0') {
        jev_strvec_free(&field_keys);
        jev_strvec_free(&field_vals);
        jev_strvec_free(&positional);
        jev_err_set(err, 22, "Decision flag requires a value");
        return false;
    }

    /* Rust inserts each flag at index 0 (reverse order of appearance). */
    jev_json_t *ov_obj = jev_json_obj();
    for (size_t i = field_keys.len; i > 0u; i--) {
        size_t idx = i - 1u;
        jev_json_obj_push(ov_obj, field_keys.items[idx], field_keys.lens[idx],
                          jev_json_str(field_vals.items[idx], field_vals.lens[idx]));
    }
    jev_strvec_free(&field_keys);
    jev_strvec_free(&field_vals);

    jev_buf_t ov_buf;
    jev_buf_init(&ov_buf);
    bool enc_ok = jev_codec_encode(ov_obj, &ov_buf, err);
    jev_json_free(ov_obj);
    if (!enc_ok) {
        jev_buf_free(&ov_buf);
        jev_strvec_free(&positional);
        return false;
    }

    jev_dec_cli_args_init(out);
    if (positional.len == 1u) {
        out->path = jev_xstrndup(positional.items[0], positional.lens[0]);
        out->tokens = jev_xstrdup("100000");
        out->timeout = timeout;
        out->has_timeout = has_timeout;
        out->overrides = jev_buf_take(&ov_buf, NULL);
        jev_strvec_free(&positional);
        return true;
    }
    if (positional.len == 2u) {
        if (offline) {
            jev_buf_free(&ov_buf);
            jev_strvec_free(&positional);
            jev_err_set(err, 22, "resolve-decision requires one request file");
            return false;
        }
        const char *first = positional.items[0];
        size_t flen = positional.lens[0];
        const char *second = positional.items[1];
        size_t slen = positional.lens[1];
        if (!literal && flen > 0u && jev_text_is_ascii_digits(first, flen)) {
            uint64_t parsed_ms = 0u;
            uint64_t ms = 0u;
            if (!parse_timeout(first, flen, UINT64_C(3600000), &parsed_ms, err) ||
                !unique_timeout(has_timeout, parsed_ms, &ms, err)) {
                jev_buf_free(&ov_buf);
                jev_strvec_free(&positional);
                return false;
            }
            out->path = jev_xstrndup(second, slen);
            out->tokens = jev_xstrdup("100000");
            out->timeout = ms;
            out->has_timeout = true;
            out->overrides = jev_buf_take(&ov_buf, NULL);
            jev_strvec_free(&positional);
            return true;
        }
        out->path = jev_xstrndup(first, flen);
        out->tokens = jev_xstrndup(second, slen);
        out->timeout = timeout;
        out->has_timeout = has_timeout;
        out->overrides = jev_buf_take(&ov_buf, NULL);
        jev_strvec_free(&positional);
        return true;
    }
    if (positional.len == 3u) {
        if (offline || literal) {
            jev_buf_free(&ov_buf);
            jev_strvec_free(&positional);
            jev_err_set(err, 22, "Unexpected decision arguments");
            return false;
        }
        uint64_t parsed_ms = 0u;
        uint64_t ms = 0u;
        if (!parse_timeout(positional.items[0], positional.lens[0],
                           UINT64_C(3600000), &parsed_ms, err) ||
            !unique_timeout(has_timeout, parsed_ms, &ms, err)) {
            jev_buf_free(&ov_buf);
            jev_strvec_free(&positional);
            return false;
        }
        out->path = jev_xstrndup(positional.items[1], positional.lens[1]);
        out->tokens = jev_xstrndup(positional.items[2], positional.lens[2]);
        out->timeout = ms;
        out->has_timeout = true;
        out->overrides = jev_buf_take(&ov_buf, NULL);
        jev_strvec_free(&positional);
        return true;
    }

    jev_buf_free(&ov_buf);
    jev_strvec_free(&positional);
    jev_err_set(err, 2, "Decision command requires a request file");
    return false;
}

static bool different_provider(const jev_json_t *old_val, const jev_json_t *next_val) {
    if (!old_val || old_val->kind != JEV_JSON_STR) return false;
    if (!next_val || next_val->kind != JEV_JSON_STR) return false;
    jev_str_t a = jev_dec_cfg_canonical(jev_str_make(old_val->u.s.ptr, old_val->u.s.len));
    jev_str_t b = jev_dec_cfg_canonical(jev_str_make(next_val->u.s.ptr, next_val->u.s.len));
    return !jev_str_eq(a, b);
}

bool jev_dec_cli_request(const char *text, size_t text_len,
                         const char *overrides, size_t overrides_len,
                         jev_buf_t *out, jev_err_t *err) {
    jev_json_t *value = NULL;
    if (!jev_codec_read_with_limit(text, text_len, 16777216u, &value, err)) return false;
    jev_json_t *flags = NULL;
    if (!jev_codec_read(overrides, overrides_len, &flags, err)) {
        jev_json_free(value);
        return false;
    }
    jev_json_t *base = NULL;
    if (different_provider(jev_json_field(value, "provider"), jev_json_field(flags, "provider"))) {
        const jev_json_member_t *fields = NULL;
        size_t flen = 0u;
        if (!jev_dec_w_object(value, &fields, &flen, err)) {
            jev_json_free(value);
            jev_json_free(flags);
            return false;
        }
        base = jev_dec_prof_remove(fields, flen, "providerOptions");
        jev_json_free(value);
    } else {
        base = value;
    }
    jev_json_t *merged = NULL;
    bool ok = jev_dec_prof_merge(base, flags, &merged, err);
    jev_json_free(base);
    jev_json_free(flags);
    if (!ok) return false;

    ok = jev_codec_encode_with_limit(merged, 16777216u, out, err);
    jev_json_free(merged);
    return ok;
}
