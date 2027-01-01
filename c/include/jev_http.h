#ifndef JEV_HTTP_H
#define JEV_HTTP_H

#include "jev_base.h"

/* =========================================================================
 * Pooled HTTP/1.1 + HTTPS (TLS 1.2 & TLS 1.3) Client Driver (ISO C23)
 *
 * Policy parity with crates/jev-fabric/src/http.rs:
 *   - No proxy, no redirects (returns 3xx directly), no automatic retries
 *   - Embedded Mozilla CA bundle when ca_bundle is NULL or empty
 *   - Explicit CURL_CA_BUNDLE PEM file loading & validation
 *   - Global request deadline enforced across connect, TLS, write, and read
 *   - Strict bounded streaming response body read
 *   - Thread-safe keep-alive connection pool
 * ========================================================================= */

typedef struct jev_http_client jev_http_client_t;

typedef struct jev_http_header {
    const char *name;
    const char *value;
} jev_http_header_t;

bool jev_http_client_new(const char *ca_bundle,
                         jev_http_client_t **out,
                         jev_err_t *err);

bool jev_http_client_new_with_pool(const char *ca_bundle,
                                   size_t max_idle_per_host,
                                   jev_http_client_t **out,
                                   jev_err_t *err);

bool jev_http_client_matches_ca_bundle(const jev_http_client_t *c,
                                       const char *ca_bundle);

void jev_http_client_free(jev_http_client_t *c);

bool jev_http_client_request_bounded(jev_http_client_t *c,
                                     const char *method,
                                     const char *url,
                                     const jev_http_header_t *headers,
                                     size_t n_headers,
                                     const char *body,
                                     size_t body_len,
                                     uint64_t timeout_ms,
                                     size_t limit,
                                     uint16_t *out_status,
                                     jev_buf_t *out_body,
                                     jev_err_t *err);

bool jev_http_client_post_bounded(jev_http_client_t *c,
                                  const char *url,
                                  const jev_http_header_t *headers,
                                  size_t n_headers,
                                  const char *body,
                                  size_t body_len,
                                  uint64_t timeout_ms,
                                  size_t limit,
                                  uint16_t *out_status,
                                  jev_buf_t *out_body,
                                  jev_err_t *err);

#endif /* JEV_HTTP_H */
