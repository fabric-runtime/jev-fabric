#include "jev_jev_core.h"
#include "jev_text.h"

#include <stdlib.h>
#include <string.h>

const char *const JEV_HTTP_ARGV[JEV_HTTP_ARGV_COUNT] = {
    "curl",
    "--disable",
    "--silent",
    "--show-error",
    "--globoff",
    "--proto",
    "=https",
    "--proxy",
    "",
    "--noproxy",
    "*",
    "--connect-timeout",
    "10",
    "--max-filesize",
    "1048576",
    "--write-out",
    "\n%{http_code}",
    "--config",
    "-",
};

void jev_http_quote_curl_into(jev_buf_t *out, const char *s, size_t len) {
    if (!out) return;
    jev_buf_reserve(out, len + 2u);
    jev_buf_push(out, '"');
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"':    jev_buf_append_c(out, "\\\""); break;
        case '\\':   jev_buf_append_c(out, "\\\\"); break;
        case '\n':   jev_buf_append_c(out, "\\n");  break;
        case '\r':   jev_buf_append_c(out, "\\r");  break;
        case '\t':   jev_buf_append_c(out, "\\t");  break;
        case 0x0bu:  jev_buf_append_c(out, "\\v");  break;
        default:     jev_buf_push(out, (char)c);    break;
        }
    }
    jev_buf_push(out, '"');
}

char *jev_http_quote_curl(const char *s, size_t len, size_t *out_len) {
    jev_buf_t b;
    jev_buf_init_cap(&b, len + 2u);
    jev_http_quote_curl_into(&b, s ? s : "", s ? len : 0u);
    return jev_buf_take(&b, out_len);
}

bool jev_http_visible(const char *s, size_t len) {
    for (size_t i = 0u; i < len; i++) {
        unsigned char b = (unsigned char)s[i];
        if (b < 33u || b > 126u) {
            return false;
        }
    }
    return true;
}

bool jev_http_no_nul(const char *s, size_t len) {
    if (len == 0u || !s) return true;
    return memchr(s, 0, len) == NULL;
}

bool jev_http_key_valid(const char *key, size_t len) {
    if (!key || len == 0u) return false;
    return jev_text_cp_length(key, len) <= JEV_HTTP_KEY_MAX && jev_http_visible(key, len);
}

void jev_http_config_into(jev_buf_t *out, jev_str_t url, jev_str_t key,
                          jev_str_t body, uint64_t ms) {
    if (!out) return;
    uint64_t seconds = (ms <= UINT64_MAX - 999u) ? ((ms + 999u) / 1000u) : (UINT64_MAX / 1000u);

    jev_buf_t auth;
    jev_buf_init_cap(&auth, 22u + key.len);
    jev_buf_append_c(&auth, "Authorization: Bearer ");
    jev_buf_append_str(&auth, key);

    jev_buf_append_c(out, "url = ");
    jev_http_quote_curl_into(out, url.ptr, url.len);
    jev_buf_append_c(out, "\nrequest = \"POST\"\nheader = \"Content-Type: application/json\"\nheader = ");
    jev_http_quote_curl_into(out, jev_buf_cstr(&auth), auth.len);
    jev_buf_append_c(out, "\ndata-binary = ");
    jev_http_quote_curl_into(out, body.ptr, body.len);
    jev_buf_append_c(out, "\nmax-time = ");
    jev_buf_append_u64(out, seconds);
    jev_buf_push(out, '\n');

    jev_buf_free(&auth);
}

bool jev_http_valid(jev_str_t url, jev_str_t key, jev_str_t body, uint64_t timeout) {
    return jev_str_starts_with(url, "https://")
        && jev_http_visible(url.ptr, url.len)
        && jev_text_cp_length(url.ptr, url.len) <= JEV_HTTP_URL_MAX
        && jev_http_key_valid(key.ptr, key.len)
        && body.len > 0u && body.ptr[0] == '{'
        && jev_http_no_nul(body.ptr, body.len)
        && jev_text_cp_length(body.ptr, body.len) <= JEV_HTTP_BODY_LIMIT
        && timeout >= 1u && timeout <= JEV_HTTP_TIMEOUT_MAX_MS;
}

void jev_http_request_free(jev_http_request_t *r) {
    if (!r) return;
    free(r->config);
    r->config = NULL;
    r->config_len = 0u;
    r->timeout = 0u;
}

bool jev_http_request(jev_str_t url, jev_str_t key, jev_str_t body, uint64_t timeout,
                      jev_http_request_t *out, jev_err_t *err) {
    if (!jev_http_valid(url, key, body, timeout)) {
        jev_err_set(err, 1, "Invalid HTTPS request configuration");
        return false;
    }
    if (out) {
        jev_buf_t cfg;
        jev_buf_init(&cfg);
        jev_http_config_into(&cfg, url, key, body, timeout);
        out->config = jev_buf_take(&cfg, &out->config_len);
        out->timeout = timeout;
    }
    return true;
}

void jev_http_error(uint16_t code, jev_err_t *err) {
    jev_err_setf(err, 1, "Jev HTTP %u; no automatic retry", (unsigned int)code);
}

void jev_http_transport_failed(jev_err_t *err) {
    jev_err_set(err, 1, "Jev transport failed, was interrupted, or exceeded its output bound");
}

void jev_http_unavailable(jev_err_t *err) {
    jev_err_set(err, 1, "Pooled HTTPS transport unavailable: libcurl could not be loaded");
}

static bool is_ascii_digit_u8(uint8_t b) {
    return b >= (uint8_t)'0' && b <= (uint8_t)'9';
}

bool jev_http_status(const uint8_t *bytes, size_t len, jev_buf_t *out_body, jev_err_t *err) {
    if (len < 4u || !bytes) {
        jev_err_set(err, 1, "Missing HTTP transport status");
        return false;
    }
    uint8_t nl = bytes[len - 4u];
    uint8_t a  = bytes[len - 3u];
    uint8_t b  = bytes[len - 2u];
    uint8_t c  = bytes[len - 1u];
    if (nl != (uint8_t)'\n' || !is_ascii_digit_u8(a) || !is_ascii_digit_u8(b) || !is_ascii_digit_u8(c)) {
        jev_err_set(err, 1, "Invalid HTTP transport status");
        return false;
    }
    uint16_t code = (uint16_t)(((uint16_t)(a - (uint8_t)'0') * 100u)
                             + ((uint16_t)(b - (uint8_t)'0') * 10u)
                             + ((uint16_t)(c - (uint8_t)'0')));
    if (code >= 200u && code < 300u) {
        if (out_body) {
            jev_buf_clear(out_body);
            jev_buf_append(out_body, bytes, len - 4u);
        }
        return true;
    }
    jev_http_error(code, err);
    return false;
}

bool jev_http_captured(bool started_ok, int32_t exit_code, uint32_t flags,
                       const uint8_t *stdout_bytes, size_t stdout_len,
                       jev_buf_t *out_body, jev_err_t *err) {
    if (!started_ok) {
        jev_err_set(err, 1, "Jev transport could not start");
        return false;
    }
    if (exit_code != 0 || flags != 0u) {
        jev_http_transport_failed(err);
        return false;
    }
    return jev_http_status(stdout_bytes, stdout_len, out_body, err);
}

bool jev_http_transport_parse(const char *mode, size_t len,
                              jev_http_transport_t *out, jev_err_t *err) {
    jev_str_t m = jev_str_make(mode, len);
    if (m.len == 0u || jev_str_eq_c(m, "auto")) {
        if (out) *out = JEV_TRANSPORT_AUTO;
        return true;
    }
    if (jev_str_eq_c(m, "pooled")) {
        if (out) *out = JEV_TRANSPORT_POOLED;
        return true;
    }
    if (jev_str_eq_c(m, "exec")) {
        if (out) *out = JEV_TRANSPORT_EXEC;
        return true;
    }
    jev_err_set(err, 1, "JEV_FABRIC_HTTP must be auto, pooled or exec");
    return false;
}

bool jev_http_pooled_status(uint16_t code, const uint8_t *bytes, size_t len,
                            jev_buf_t *out_body, jev_err_t *err) {
    if (code >= 200u && code < 300u) {
        if (out_body) {
            jev_buf_clear(out_body);
            if (bytes && len > 0u) {
                jev_buf_append(out_body, bytes, len);
            }
        }
        return true;
    }
    jev_http_error(code, err);
    return false;
}

/* ---- Credential validation ---------------------------------------------- */

bool jev_http_check_credential(const char *raw, size_t len, jev_buf_t *out_key, jev_err_t *err) {
    jev_str_t key = jev_text_trim(raw ? raw : "", raw ? len : 0u);
    if (jev_http_key_valid(key.ptr, key.len)) {
        if (out_key) {
            jev_buf_clear(out_key);
            jev_buf_append_str(out_key, key);
        }
        return true;
    }
    jev_err_set(err, 1, "Invalid private credential");
    return false;
}

bool jev_http_cred_output(const uint8_t *bytes, size_t len, bool ok,
                          jev_buf_t *out_key, jev_err_t *err) {
    if (!ok) {
        jev_err_set(err, 1, "Private credential command failed");
        return false;
    }
    jev_buf_t decoded;
    jev_buf_init(&decoded);
    jev_err_t tmp;
    jev_err_init(&tmp);
    bool utf8_ok = jev_codec_decode_utf8(bytes, len, &decoded, &tmp);
    jev_err_free(&tmp);
    if (!utf8_ok) {
        jev_buf_free(&decoded);
        jev_err_set(err, 1, "Private credential command returned invalid text");
        return false;
    }
    bool res = jev_http_check_credential(jev_buf_cstr(&decoded), decoded.len, out_key, err);
    jev_buf_free(&decoded);
    return res;
}

bool jev_http_cred_captured(bool started_ok, int32_t exit_code, uint32_t flags,
                            const uint8_t *stdout_bytes, size_t stdout_len,
                            jev_buf_t *out_key, jev_err_t *err) {
    if (!started_ok) {
        jev_err_set(err, 1, "Private credential command failed");
        return false;
    }
    return jev_http_cred_output(stdout_bytes, stdout_len,
                                exit_code == 0 && flags == 0u,
                                out_key, err);
}

static const char *const JEV_HTTP_CRED_ARGV_ERROR = "Credential command must be a JSON argv array";

bool jev_http_cred_command(const char *text, size_t len,
                           jev_strvec_t *out_argv, jev_err_t *err) {
    jev_json_t *doc = NULL;
    jev_err_t tmp;
    jev_err_init(&tmp);
    bool ok = jev_codec_read(text ? text : "", text ? len : 0u, &doc, &tmp);
    jev_err_free(&tmp);
    if (!ok || !doc || doc->kind != JEV_JSON_ARR) {
        jev_json_free(doc);
        jev_err_set(err, 1, JEV_HTTP_CRED_ARGV_ERROR);
        return false;
    }
    jev_strvec_t list;
    jev_strvec_init(&list);
    for (size_t i = 0u; i < doc->u.arr.len; i++) {
        const jev_json_t *item = doc->u.arr.items[i];
        if (!item || item->kind != JEV_JSON_STR) {
            jev_strvec_free(&list);
            jev_json_free(doc);
            jev_err_set(err, 1, JEV_HTTP_CRED_ARGV_ERROR);
            return false;
        }
        jev_strvec_push_n(&list, item->u.s.ptr, item->u.s.len);
    }
    jev_json_free(doc);
    if (out_argv) {
        jev_strvec_free(out_argv);
        *out_argv = list;
    } else {
        jev_strvec_free(&list);
    }
    return true;
}
