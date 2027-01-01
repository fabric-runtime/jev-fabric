#include "jev_decision_core.h"

#include <stdlib.h>
#include <string.h>

#define JEV_DEC_HTTP_KEY_MAX ((size_t)16384u)

const char *const JEV_DEC_HTTP_EXTRA_HEADERS[JEV_DEC_HTTP_EXTRA_HEADERS_COUNT] = {
    "TypeSafe-Danger-Zone-Images: true",
    "TypeSafe-Danger-Zone-Long-Context: true",
};

const char *const JEV_DEC_HTTP_ARGV[JEV_DEC_HTTP_ARGV_COUNT] = {
    "curl",
    "--disable",
    "--silent",
    "--show-error",
    "--globoff",
    "--proto",
    "=https,http",
    "--proto-redir",
    "=https",
    "--max-redirs",
    "0",
    "--proxy",
    "",
    "--noproxy",
    "*",
    "--connect-timeout",
    "10",
    "--max-filesize",
    "16777216",
    "--write-out",
    "\n%{http_code}",
    "--config",
    "-",
};

void jev_dec_http_req_init(jev_dec_http_req_t *r) {
    if (!r) return;
    r->url = NULL;
    r->key = NULL;
    r->body = NULL;
    r->auth = NULL;
    r->config = NULL;
    jev_strvec_init(&r->extra);
    r->timeout = 0u;
    r->body_len = 0u;
    r->config_len = 0u;
}

void jev_dec_http_req_free(jev_dec_http_req_t *r) {
    if (!r) return;
    free(r->url);
    free(r->key);
    free(r->body);
    free(r->auth);
    free(r->config);
    jev_strvec_free(&r->extra);
    jev_dec_http_req_init(r);
}

void jev_dec_http_exchange_init(jev_dec_http_exchange_t *e) {
    if (!e) return;
    e->bytes = NULL;
    e->len = 0u;
    e->status = 0u;
    memset(e->_pad, 0, sizeof(e->_pad));
}

void jev_dec_http_exchange_free(jev_dec_http_exchange_t *e) {
    if (!e) return;
    free(e->bytes);
    jev_dec_http_exchange_init(e);
}

bool jev_dec_http_visible(const char *s, size_t len) {
    for (size_t i = 0u; i < len; i++) {
        unsigned char b = (unsigned char)s[i];
        if (b < 33u || b > 126u) return false;
    }
    return true;
}

bool jev_dec_http_key_valid(const char *key, size_t len) {
    return len > 0u &&
           jev_text_cp_length(key, len) <= JEV_DEC_HTTP_KEY_MAX &&
           jev_dec_http_visible(key, len);
}

void jev_dec_http_quote_curl_into(jev_buf_t *out, const char *s, size_t len) {
    jev_buf_reserve(out, len + 2u);
    jev_buf_push(out, '"');
    for (size_t i = 0u; i < len; i++) {
        unsigned char b = (unsigned char)s[i];
        switch (b) {
            case '"':  jev_buf_append_c(out, "\\\""); break;
            case '\\': jev_buf_append_c(out, "\\\\"); break;
            case '\n': jev_buf_append_c(out, "\\n");  break;
            case '\r': jev_buf_append_c(out, "\\r");  break;
            case '\t': jev_buf_append_c(out, "\\t");  break;
            case 0x0bu: jev_buf_append_c(out, "\\v"); break;
            default:   jev_buf_push(out, (char)b);    break;
        }
    }
    jev_buf_push(out, '"');
}

static bool port_valid(const char *s, size_t len) {
    if (len == 0u) return false;
    uint32_t value = 0u;
    for (size_t i = 0u; i < len; i++) {
        unsigned char b = (unsigned char)s[i];
        if (b < '0' || b > '9' || value > 6553u) return false;
        value = value * 10u + (uint32_t)(b - '0');
    }
    return value >= 1u && value <= 65535u;
}

static bool suffix_valid(const char *s, size_t len) {
    if (len == 0u) return true;
    return s[0] == ':' && port_valid(s + 1, len - 1u);
}

static bool is_ascii_alnum(unsigned char b) {
    return (b >= '0' && b <= '9') ||
           (b >= 'A' && b <= 'Z') ||
           (b >= 'a' && b <= 'z');
}

bool jev_dec_http_host_chars(const char *s, size_t len) {
    for (size_t i = 0u; i < len; i++) {
        unsigned char b = (unsigned char)s[i];
        if (!is_ascii_alnum(b) && b != '.' && b != '-') return false;
    }
    return true;
}

static bool host_valid(const char *s, size_t len) {
    return len > 0u && jev_dec_http_host_chars(s, len);
}

static bool host_port_valid(const char *a, size_t len) {
    const char *colon = NULL;
    for (size_t i = 0u; i < len; i++) {
        if (a[i] == ':') {
            if (colon) return false;
            colon = a + i;
        }
    }
    if (!colon) {
        return host_valid(a, len);
    }
    size_t hlen = (size_t)(colon - a);
    size_t plen = len - hlen - 1u;
    return host_valid(a, hlen) && port_valid(colon + 1, plen);
}

static bool authority_valid(jev_str_t a, bool ipv6) {
    if (ipv6) {
        if (!jev_str_starts_with(a, "[::1]")) return false;
        return suffix_valid(a.ptr + 5, a.len - 5u);
    }
    return host_port_valid(a.ptr, a.len);
}

jev_str_t jev_dec_http_authority(const char *url, size_t len) {
    jev_str_t u = jev_str_make(url, len);
    const char *rest = NULL;
    size_t rlen = 0u;
    if (jev_str_starts_with(u, "https://")) {
        rest = u.ptr + 8;
        rlen = u.len - 8u;
    } else {
        size_t skip = jev_text_cp_take_bytes(u.ptr, u.len, 7u);
        rest = u.ptr + skip;
        rlen = u.len - skip;
    }
    size_t alen = rlen;
    for (size_t i = 0u; i < rlen; i++) {
        if (rest[i] == '/') {
            alen = i;
            break;
        }
    }
    return jev_str_make(rest, alen);
}

static bool local_authority(jev_str_t a) {
    if (jev_str_starts_with(a, "127.0.0.1") && suffix_valid(a.ptr + 9, a.len - 9u)) {
        return true;
    }
    if (jev_str_starts_with(a, "[::1]") && suffix_valid(a.ptr + 5, a.len - 5u)) {
        return true;
    }
    return false;
}

bool jev_dec_http_is_local(const char *url, size_t len) {
    jev_str_t u = jev_str_make(url, len);
    if (!jev_str_starts_with(u, "https://") && !jev_str_starts_with(u, "http://")) {
        return false;
    }
    return local_authority(jev_dec_http_authority(url, len));
}

static bool contains_char(const char *s, size_t len, char target) {
    for (size_t i = 0u; i < len; i++) {
        if (s[i] == target) return true;
    }
    return false;
}

bool jev_dec_http_url_valid(const char *url, size_t len, bool allow_local) {
    jev_str_t u = jev_str_make(url, len);
    jev_str_t a = jev_dec_http_authority(url, len);
    if (jev_text_cp_length(url, len) > 4096u) return false;
    if (!jev_dec_http_visible(url, len)) return false;
    if (contains_char(url, len, '?') || contains_char(url, len, '#') ||
        contains_char(url, len, '\\')) {
        return false;
    }
    if (!authority_valid(a, jev_str_starts_with(a, "[::1]"))) return false;
    if (jev_str_starts_with(u, "https://")) return true;
    return allow_local && jev_str_starts_with(u, "http://") && local_authority(a);
}

bool jev_dec_http_auth_valid(const char *key, size_t key_len, bool local, const char *auth) {
    if (!auth) return false;
    if (strcmp(auth, "bearer") == 0) {
        return jev_dec_http_key_valid(key, key_len) || (local && key_len == 0u);
    }
    if (strcmp(auth, "anthropic") == 0 || strcmp(auth, "google") == 0) {
        return jev_dec_http_key_valid(key, key_len);
    }
    if (strcmp(auth, "none") == 0) {
        return local && key_len == 0u;
    }
    return false;
}

void jev_dec_http_auth_headers(const char *key, size_t key_len, const char *auth,
                               jev_strvec_t *out_names, jev_strvec_t *out_values) {
    jev_strvec_init(out_names);
    jev_strvec_init(out_values);
    if (!auth) return;
    if (strcmp(auth, "bearer") == 0) {
        if (key_len > 0u) {
            jev_buf_t val;
            jev_buf_init_cap(&val, 7u + key_len);
            jev_buf_append_c(&val, "Bearer ");
            jev_buf_append(&val, key, key_len);
            size_t vlen = 0u;
            char *v = jev_buf_take(&val, &vlen);
            jev_strvec_push(out_names, "Authorization");
            jev_strvec_push_take(out_values, v, vlen);
        }
    } else if (strcmp(auth, "anthropic") == 0) {
        jev_strvec_push(out_names, "x-api-key");
        jev_strvec_push_n(out_values, key, key_len);
        jev_strvec_push(out_names, "anthropic-version");
        jev_strvec_push(out_values, "2023-06-01");
    } else if (strcmp(auth, "google") == 0) {
        jev_strvec_push(out_names, "x-goog-api-key");
        jev_strvec_push_n(out_values, key, key_len);
    }
}

void jev_dec_http_headers_config(const char *key, size_t key_len, const char *auth,
                                 jev_buf_t *out) {
    jev_strvec_t names, values;
    jev_dec_http_auth_headers(key, key_len, auth, &names, &values);
    jev_buf_t line;
    jev_buf_init(&line);
    for (size_t i = 0u; i < names.len; i++) {
        if (strcmp(names.items[i], "anthropic-version") == 0) {
            jev_buf_append_c(out, "header = \"");
            jev_buf_append(out, names.items[i], names.lens[i]);
            jev_buf_append_c(out, ": ");
            jev_buf_append(out, values.items[i], values.lens[i]);
            jev_buf_append_c(out, "\"\n");
        } else {
            jev_buf_clear(&line);
            jev_buf_append(&line, names.items[i], names.lens[i]);
            jev_buf_append_c(&line, ": ");
            jev_buf_append(&line, values.items[i], values.lens[i]);
            jev_buf_append_c(out, "header = ");
            jev_dec_http_quote_curl_into(out, jev_buf_cstr(&line), line.len);
            jev_buf_push(out, '\n');
        }
    }
    jev_buf_free(&line);
    jev_strvec_free(&names);
    jev_strvec_free(&values);
}

void jev_dec_http_safe_chunk(const char *s, size_t len, jev_buf_t *out) {
    if (len > 0u && s[0] == '@') {
        jev_buf_append_c(out, "\\u0040");
        jev_buf_append(out, s + 1, len - 1u);
    } else {
        jev_buf_append(out, s, len);
    }
}

bool jev_dec_http_body_config(const char *body, size_t len, size_t budget,
                              jev_buf_t *out, jev_err_t *err) {
    jev_buf_t safe;
    jev_buf_init(&safe);
    size_t offset = 0u;
    for (;;) {
        size_t take = jev_text_cp_take_bytes(body + offset, len - offset, 16384u);
        size_t extra = (take > 0u && body[offset] == '@') ? 5u : 0u;
        if (budget < extra) {
            jev_buf_free(&safe);
            jev_err_set(err, 22, "Decision encoded request exceeds 16 MiB");
            return false;
        }
        budget -= extra;
        jev_buf_clear(&safe);
        jev_dec_http_safe_chunk(body + offset, take, &safe);
        jev_buf_append_c(out, "json = ");
        jev_dec_http_quote_curl_into(out, jev_buf_cstr(&safe), safe.len);
        jev_buf_push(out, '\n');
        offset += take;
        if (offset >= len) break;
    }
    jev_buf_free(&safe);
    return true;
}

bool jev_dec_http_extra_valid(const jev_strvec_t *extra) {
    if (!extra) return true;
    for (size_t i = 0u; i < extra->len; i++) {
        bool ok = false;
        for (size_t j = 0u; j < JEV_DEC_HTTP_EXTRA_HEADERS_COUNT; j++) {
            const char *h = JEV_DEC_HTTP_EXTRA_HEADERS[j];
            size_t hlen = strlen(h);
            if (extra->lens[i] == hlen && memcmp(extra->items[i], h, hlen) == 0) {
                ok = true;
                break;
            }
        }
        if (!ok) return false;
    }
    return true;
}

void jev_dec_http_config(const char *url, size_t url_len,
                         const char *key, size_t key_len,
                         const char *data, size_t data_len,
                         uint64_t ms, const char *auth,
                         const jev_strvec_t *extra, jev_buf_t *out) {
    jev_buf_append_c(out, "url = ");
    jev_dec_http_quote_curl_into(out, url, url_len);
    jev_buf_append_c(out, "\nrequest = \"POST\"\nheader = \"Content-Type: application/json\"\n");
    jev_dec_http_headers_config(key, key_len, auth, out);
    if (extra) {
        for (size_t i = 0u; i < extra->len; i++) {
            jev_buf_append_c(out, "header = ");
            jev_dec_http_quote_curl_into(out, extra->items[i], extra->lens[i]);
            jev_buf_push(out, '\n');
        }
    }
    jev_buf_append(out, data, data_len);
    jev_buf_append_c(out, "max-time = ");
    uint64_t secs = (ms / UINT64_C(1000)) + ((ms % UINT64_C(1000)) != 0u ? UINT64_C(1) : UINT64_C(0));
    jev_buf_append_u64(out, secs);
    jev_buf_push(out, '\n');
}

bool jev_dec_http_request_with(const char *url, size_t url_len,
                               const char *key, size_t key_len,
                               const char *body, size_t body_len,
                               uint64_t timeout, bool allow_local,
                               const char *auth, const jev_strvec_t *extra,
                               jev_dec_http_req_t *out, jev_err_t *err) {
    if (!jev_dec_http_extra_valid(extra)) {
        jev_err_set(err, 22, "Invalid decision header");
        return false;
    }
    if (!jev_dec_http_url_valid(url, url_len, allow_local)) {
        jev_err_set(err, 22, "Invalid decision endpoint");
        return false;
    }
    if (!jev_dec_http_auth_valid(key, key_len, allow_local && jev_dec_http_is_local(url, url_len), auth)) {
        jev_err_set(err, 22, "Invalid decision authentication");
        return false;
    }
    if (timeout < UINT64_C(1) || timeout > UINT64_C(3600000)) {
        jev_err_set(err, 22, "Invalid decision timeout");
        return false;
    }
    jev_json_t *checked = NULL;
    if (!jev_codec_read_with_limit(body, body_len, JEV_DEC_HTTP_BYTES_MAX, &checked, err)) {
        return false;
    }
    bool is_obj = (checked->kind == JEV_JSON_OBJ);
    jev_json_free(checked);
    if (!is_obj) {
        jev_err_set(err, 22, "Decision request body must be a JSON object");
        return false;
    }
    if (body_len > JEV_DEC_HTTP_BYTES_MAX) {
        jev_err_set(err, 22, "JSON string/byte limit");
        return false;
    }
    size_t left = JEV_DEC_HTTP_BYTES_MAX - body_len;
    jev_buf_t data;
    jev_buf_init(&data);
    if (!jev_dec_http_body_config(body, body_len, left, &data, err)) {
        jev_buf_free(&data);
        return false;
    }
    jev_buf_t cfg;
    jev_buf_init(&cfg);
    jev_dec_http_config(url, url_len, key, key_len, jev_buf_cstr(&data), data.len,
                        timeout, auth, extra, &cfg);
    jev_buf_free(&data);

    jev_dec_http_req_init(out);
    out->url = jev_xstrndup(url, url_len);
    out->key = jev_xstrndup(key, key_len);
    out->body = jev_xstrndup(body, body_len);
    out->body_len = body_len;
    out->timeout = timeout;
    out->auth = jev_xstrdup(auth ? auth : "");
    if (extra) {
        jev_strvec_clone(extra, &out->extra);
    }
    out->config = jev_buf_take(&cfg, &out->config_len);
    return true;
}

bool jev_dec_http_exchange_of(uint16_t status, const uint8_t *bytes, size_t len,
                              jev_dec_http_exchange_t *out, jev_err_t *err) {
    if (status < 100u || status > 599u) {
        jev_err_set(err, 22, "Invalid decision HTTP status");
        return false;
    }
    if (len > JEV_DEC_HTTP_BYTES_MAX) {
        jev_err_set(err, 22, "Decision response exceeds 16 MiB");
        return false;
    }
    jev_dec_http_exchange_init(out);
    out->status = status;
    out->len = len;
    if (len > 0u) {
        out->bytes = (uint8_t *)jev_xmalloc(len);
        memcpy(out->bytes, bytes, len);
    }
    return true;
}

bool jev_dec_http_exchange_status(const uint8_t *bytes, size_t len,
                                  jev_dec_http_exchange_t *out, jev_err_t *err) {
    if (len < 4u) {
        jev_err_set(err, 1, "Missing decision HTTP status");
        return false;
    }
    uint8_t nl = bytes[len - 4u];
    uint8_t a = bytes[len - 3u];
    uint8_t b = bytes[len - 2u];
    uint8_t c = bytes[len - 1u];
    if (nl != '\n' ||
        a < '0' || a > '9' ||
        b < '0' || b > '9' ||
        c < '0' || c > '9') {
        jev_err_set(err, 1, "Invalid decision HTTP status");
        return false;
    }
    uint16_t code = (uint16_t)(((uint16_t)(a - '0') * 100u) +
                               ((uint16_t)(b - '0') * 10u) +
                               ((uint16_t)(c - '0')));
    return jev_dec_http_exchange_of(code, bytes, len - 4u, out, err);
}

bool jev_dec_http_captured_exchange(bool started_ok, int32_t code, uint32_t flags,
                                    const uint8_t *stdout_bytes, size_t stdout_len,
                                    jev_dec_http_exchange_t *out, jev_err_t *err) {
    if (!started_ok) {
        jev_err_set(err, 1, "Decision transport could not start");
        return false;
    }
    if (code != 0 || flags != 0u) {
        jev_err_set(err, 1, JEV_DEC_HTTP_TRANSPORT_FAILED);
        return false;
    }
    return jev_dec_http_exchange_status(stdout_bytes, stdout_len, out, err);
}

bool jev_dec_http_accept_exchange(const jev_dec_http_exchange_t *ex,
                                  uint8_t **out_bytes, size_t *out_len, jev_err_t *err) {
    if (ex->status >= 200u && ex->status < 300u) {
        if (out_bytes) {
            if (ex->len > 0u) {
                uint8_t *copy = (uint8_t *)jev_xmalloc(ex->len);
                memcpy(copy, ex->bytes, ex->len);
                *out_bytes = copy;
            } else {
                *out_bytes = NULL;
            }
        }
        if (out_len) *out_len = ex->len;
        return true;
    }
    jev_err_setf(err, (int32_t)ex->status, "Decision HTTP %u; no automatic retry",
                 (unsigned)ex->status);
    return false;
}
