#include "jev_decision.h"

#include <stdlib.h>
#include <string.h>

static bool send_pooled(const jev_dec_http_req_t *req,
                        jev_http_client_t *cached,
                        jev_dec_http_exchange_t *out,
                        jev_err_t *err) {
    const char *ca = getenv("CURL_CA_BUNDLE");
    jev_http_client_t *owned = NULL;
    jev_http_client_t *client = NULL;

    if (cached && jev_http_client_matches_ca_bundle(cached, ca)) {
        client = cached;
    } else {
        jev_err_t tmp_err;
        jev_err_init(&tmp_err);
        bool ok = jev_http_client_new(ca, &owned, &tmp_err);
        jev_err_free(&tmp_err);
        if (!ok || !owned) {
            jev_err_set(err, 1, JEV_DEC_HTTP_TRANSPORT_FAILED);
            return false;
        }
        client = owned;
    }

    jev_strvec_t names;
    jev_strvec_t values;
    jev_strvec_init(&names);
    jev_strvec_init(&values);

    jev_strvec_push(&names, "Content-Type");
    jev_strvec_push(&values, "application/json");
    jev_strvec_push(&names, "Accept");
    jev_strvec_push(&values, "application/json");
    jev_strvec_push(&names, "Accept-Encoding");
    jev_strvec_push(&values, "identity");

    jev_strvec_t auth_names;
    jev_strvec_t auth_values;
    const char *key = req->key ? req->key : "";
    jev_dec_http_auth_headers(key, strlen(key), req->auth, &auth_names, &auth_values);
    for (size_t i = 0u; i < auth_names.len; i++) {
        jev_strvec_push_n(&names, auth_names.items[i], auth_names.lens[i]);
        jev_strvec_push_n(&values, auth_values.items[i], auth_values.lens[i]);
    }
    jev_strvec_free(&auth_names);
    jev_strvec_free(&auth_values);

    for (size_t i = 0u; i < req->extra.len; i++) {
        const char *line = req->extra.items[i];
        size_t llen = req->extra.lens[i];
        const char *sep = strstr(line, ": ");
        if (sep && (size_t)(sep - line) <= llen) {
            size_t klen = (size_t)(sep - line);
            const char *val = sep + 2;
            size_t vlen = llen - klen - 2u;
            jev_strvec_push_n(&names, line, klen);
            jev_strvec_push_n(&values, val, vlen);
        }
    }

    jev_http_header_t *hdrs = (jev_http_header_t *)jev_xcalloc(
        names.len > 0u ? names.len : 1u, sizeof(jev_http_header_t));
    for (size_t i = 0u; i < names.len; i++) {
        hdrs[i].name = names.items[i];
        hdrs[i].value = values.items[i];
    }

    uint16_t status = 0u;
    jev_buf_t resp_body;
    jev_buf_init(&resp_body);
    jev_err_t post_err;
    jev_err_init(&post_err);
    bool post_ok = jev_http_client_post_bounded(
        client,
        req->url ? req->url : "",
        hdrs, names.len,
        req->body ? req->body : "", req->body_len,
        req->timeout,
        JEV_DEC_HTTP_BYTES_MAX,
        &status, &resp_body, &post_err);
    jev_err_free(&post_err);

    free(hdrs);
    jev_strvec_free(&names);
    jev_strvec_free(&values);
    if (owned) jev_http_client_free(owned);

    if (!post_ok) {
        jev_buf_free(&resp_body);
        jev_err_set(err, 1, JEV_DEC_HTTP_TRANSPORT_FAILED);
        return false;
    }

    bool ok = jev_dec_http_exchange_of(status,
                                       (const uint8_t *)resp_body.data,
                                       resp_body.len, out, err);
    jev_buf_free(&resp_body);
    return ok;
}

bool jev_dec_http_exchange_with(const char *url, size_t url_len,
                                const char *key, size_t key_len,
                                const char *body, size_t body_len,
                                uint64_t timeout, bool allow_local,
                                const char *auth,
                                const jev_strvec_t *headers,
                                jev_http_client_t *cached,
                                jev_dec_http_exchange_t *out,
                                jev_err_t *err) {
    jev_dec_http_req_t plan;
    jev_dec_http_req_init(&plan);
    if (!jev_dec_http_request_with(url ? url : "", url ? url_len : 0u,
                                   key ? key : "", key ? key_len : 0u,
                                   body ? body : "", body ? body_len : 0u,
                                   timeout, allow_local, auth, headers,
                                   &plan, err)) {
        jev_dec_http_req_free(&plan);
        return false;
    }
    bool ok = send_pooled(&plan, cached, out, err);
    jev_dec_http_req_free(&plan);
    return ok;
}

bool jev_dec_http_exchange(const char *url, size_t url_len,
                           const char *key, size_t key_len,
                           const char *body, size_t body_len,
                           uint64_t timeout, bool allow_local,
                           const char *auth,
                           jev_http_client_t *cached,
                           jev_dec_http_exchange_t *out,
                           jev_err_t *err) {
    return jev_dec_http_exchange_with(url, url_len, key, key_len,
                                      body, body_len, timeout, allow_local,
                                      auth, NULL, cached, out, err);
}

bool jev_dec_http_post(const char *url, size_t url_len,
                       const char *key, size_t key_len,
                       const char *body, size_t body_len,
                       uint64_t timeout, bool allow_local,
                       const char *auth,
                       jev_http_client_t *cached,
                       uint8_t **out_bytes, size_t *out_len,
                       jev_err_t *err) {
    jev_dec_http_exchange_t ex;
    jev_dec_http_exchange_init(&ex);
    if (!jev_dec_http_exchange(url, url_len, key, key_len,
                               body, body_len, timeout, allow_local,
                               auth, cached, &ex, err)) {
        jev_dec_http_exchange_free(&ex);
        return false;
    }
    bool ok = jev_dec_http_accept_exchange(&ex, out_bytes, out_len, err);
    jev_dec_http_exchange_free(&ex);
    return ok;
}
