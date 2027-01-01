#if !defined(_WIN32)
#  if defined(__APPLE__)
#    ifndef _DARWIN_C_SOURCE
#      define _DARWIN_C_SOURCE 1
#    endif
#  else
#    ifndef _POSIX_C_SOURCE
#      define _POSIX_C_SOURCE 200809L
#    endif
#  endif
#endif

#include "jev_http.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#else
#  include <errno.h>
#  include <fcntl.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <poll.h>
#  include <pthread.h>
#  include <sys/socket.h>
#  include <sys/types.h>
#  include <time.h>
#  include <unistd.h>
#endif

#include <psa/crypto.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>

#include "jev_cacert.h"

/* =========================================================================
 * Constants
 * ========================================================================= */

#define JEV_HTTP_IDLE_TTL_MS         UINT64_C(60000)
#define JEV_HTTP_MAX_CA_FILE_BYTES   ((size_t)(64u * 1024u * 1024u))
#define JEV_HTTP_MAX_HEADER_BYTES    ((size_t)65536u)
#define JEV_HTTP_MAX_TRAILER_BYTES   ((size_t)16384u)
#define JEV_HTTP_MAX_CHUNK_LINE      ((size_t)4096u)
#define JEV_HTTP_MAX_1XX_RESPONSES   8u
#define JEV_HTTP_INLINE_BODY_LIMIT   ((size_t)65536u)
#define JEV_HTTP_READ_BUF_SIZE       ((size_t)8192u)

/* =========================================================================
 * Platform Abstractions (Sockets, Poll, Clock, Mutex, Once)
 * ========================================================================= */

#if defined(_WIN32)
typedef SOCKET jev_sock_t;
#  define JEV_INVALID_SOCK INVALID_SOCKET
typedef CRITICAL_SECTION jev_mutex_t;

static void jev_mutex_init(jev_mutex_t *m) { InitializeCriticalSection(m); }
static void jev_mutex_destroy(jev_mutex_t *m) { DeleteCriticalSection(m); }
static void jev_mutex_lock(jev_mutex_t *m) { EnterCriticalSection(m); }
static void jev_mutex_unlock(jev_mutex_t *m) { LeaveCriticalSection(m); }

static uint64_t jev_now_ms(void) {
    return (uint64_t)GetTickCount64();
}

static void jev_sock_close(jev_sock_t s) {
    if (s != JEV_INVALID_SOCK) closesocket(s);
}

static bool jev_sock_set_nonblock(jev_sock_t s) {
    u_long mode = 1u;
    return ioctlsocket(s, FIONBIO, &mode) == 0;
}

static int jev_sock_last_err(void) {
    return WSAGetLastError();
}

static bool jev_sock_is_wouldblock(int e) {
    return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS;
}

static bool jev_sock_is_intr(int e) {
    return e == WSAEINTR;
}

static int jev_sock_poll(jev_sock_t s, short events, int timeout_ms) {
    WSAPOLLFD pfd;
    pfd.fd = s;
    pfd.events = events;
    pfd.revents = 0;
    int r = WSAPoll(&pfd, 1u, timeout_ms);
    if (r <= 0) return r;
    return (int)pfd.revents;
}

static INIT_ONCE g_jev_http_once = INIT_ONCE_STATIC_INIT;
static bool g_jev_http_global_ok = false;

static BOOL CALLBACK jev_http_global_init_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        g_jev_http_global_ok = false;
        return TRUE;
    }
    g_jev_http_global_ok = (psa_crypto_init() == PSA_SUCCESS);
    return TRUE;
}

static bool jev_http_ensure_global_init(void) {
    InitOnceExecuteOnce(&g_jev_http_once, jev_http_global_init_cb, NULL, NULL);
    return g_jev_http_global_ok;
}

#else /* POSIX (macOS / Linux / BSD) */

typedef int jev_sock_t;
#  define JEV_INVALID_SOCK (-1)
typedef pthread_mutex_t jev_mutex_t;

static void jev_mutex_init(jev_mutex_t *m) { (void)pthread_mutex_init(m, NULL); }
static void jev_mutex_destroy(jev_mutex_t *m) { (void)pthread_mutex_destroy(m); }
static void jev_mutex_lock(jev_mutex_t *m) { (void)pthread_mutex_lock(m); }
static void jev_mutex_unlock(jev_mutex_t *m) { (void)pthread_mutex_unlock(m); }

static uint64_t jev_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0u;
    return (uint64_t)ts.tv_sec * UINT64_C(1000) + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void jev_sock_close(jev_sock_t s) {
    if (s != JEV_INVALID_SOCK) (void)close(s);
}

static bool jev_sock_set_nonblock(jev_sock_t s) {
    int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0) return false;
    if (fcntl(s, F_SETFL, flags | O_NONBLOCK) < 0) return false;
    int fdflags = fcntl(s, F_GETFD, 0);
    if (fdflags >= 0) {
        (void)fcntl(s, F_SETFD, fdflags | FD_CLOEXEC);
    }
    return true;
}

static int jev_sock_last_err(void) {
    return errno;
}

static bool jev_sock_is_wouldblock(int e) {
    return e == EAGAIN || e == EWOULDBLOCK || e == EINPROGRESS;
}

static bool jev_sock_is_intr(int e) {
    return e == EINTR;
}

static int jev_sock_poll(jev_sock_t s, short events, int timeout_ms) {
    struct pollfd pfd;
    pfd.fd = s;
    pfd.events = events;
    pfd.revents = 0;
    int r = poll(&pfd, 1u, timeout_ms);
    if (r <= 0) return r;
    return (int)pfd.revents;
}

static pthread_once_t g_jev_http_once = PTHREAD_ONCE_INIT;
static bool g_jev_http_global_ok = false;

static void jev_http_global_init_fn(void) {
    g_jev_http_global_ok = (psa_crypto_init() == PSA_SUCCESS);
}

static bool jev_http_ensure_global_init(void) {
    (void)pthread_once(&g_jev_http_once, jev_http_global_init_fn);
    return g_jev_http_global_ok;
}
#endif

static uint64_t jev_deadline_from_ms(uint64_t timeout_ms) {
    uint64_t now = jev_now_ms();
    if (timeout_ms > UINT64_MAX - now) return UINT64_MAX;
    return now + timeout_ms;
}

/* Returns remaining milliseconds clamped to [0, INT_MAX], or -1 if expired. */
static int jev_remaining_poll_ms(uint64_t deadline_ms) {
    uint64_t now = jev_now_ms();
    if (now >= deadline_ms) return -1;
    uint64_t rem = deadline_ms - now;
    if (rem > (uint64_t)INT_MAX) return INT_MAX;
    return (int)rem;
}

/* Wait for socket readiness (POLLIN or POLLOUT) up to deadline_ms. */
static bool jev_sock_wait(jev_sock_t s, short events, uint64_t deadline_ms) {
    for (;;) {
        int rem = jev_remaining_poll_ms(deadline_ms);
        if (rem < 0) return false;
        int r = jev_sock_poll(s, events, rem);
        if (r > 0) return true;
        if (r == 0) return false;
        if (!jev_sock_is_intr(jev_sock_last_err())) return false;
    }
}

static int jev_sock_send_raw(jev_sock_t s, const void *buf, size_t len) {
    int flags = 0;
#if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#endif
#if defined(_WIN32)
    int n = (len > (size_t)INT_MAX) ? INT_MAX : (int)len;
    return send(s, (const char *)buf, n, flags);
#else
    ssize_t r = send(s, buf, len, flags);
    if (r > (ssize_t)INT_MAX) return INT_MAX;
    return (int)r;
#endif
}

static int jev_sock_recv_raw(jev_sock_t s, void *buf, size_t len, int flags) {
#if defined(_WIN32)
    int n = (len > (size_t)INT_MAX) ? INT_MAX : (int)len;
    return recv(s, (char *)buf, n, flags);
#else
    ssize_t r = recv(s, buf, len, flags);
    if (r > (ssize_t)INT_MAX) return INT_MAX;
    return (int)r;
#endif
}

/* =========================================================================
 * Internal Data Structures (Largest-Alignment-First)
 * ========================================================================= */

typedef struct jev_url {
    char *host;
    char *host_lower;
    char *host_header;
    char *target;
    uint16_t port;
    bool is_tls;
    bool is_ipv6;
    uint8_t _pad[4];
} jev_url_t;

typedef struct jev_http_conn {
    mbedtls_ssl_context ssl;
    char *host_key;
    uint64_t last_used_ms;
    uint64_t deadline_ms;
    jev_sock_t sock;
    uint16_t port;
    bool is_tls;
    bool ssl_inited;
#if defined(_WIN32)
    uint8_t _pad[4];
#endif
} jev_http_conn_t;

struct jev_http_client {
    mbedtls_ssl_config ssl_conf;
    mbedtls_x509_crt cacert;
    mbedtls_ctr_drbg_context ctr_drbg;
    mbedtls_entropy_context entropy;
    jev_mutex_t rng_mu;
    jev_mutex_t pool_mu;
    char *ca_bundle;
    jev_http_conn_t **pool;
    size_t pool_len;
    size_t pool_cap;
    size_t max_idle_per_host;
    size_t max_idle_total;
};

typedef struct jev_http_reader {
    jev_http_conn_t *conn;
    size_t pos;
    size_t len;
    size_t total_read;
    uint8_t buf[JEV_HTTP_READ_BUF_SIZE];
    bool eof;
    bool err;
    bool timed_out;
    uint8_t _pad[5];
} jev_http_reader_t;

typedef enum jev_resp_result {
    JEV_RESP_OK = 0,
    JEV_RESP_TRANSPORT_ERR = 1,
    JEV_RESP_LIMIT_EXCEEDED = 2,
    JEV_RESP_STALE_POOL = 3,
} jev_resp_result_t;

/* =========================================================================
 * String / ASCII Helpers
 * ========================================================================= */

static unsigned char jev_ascii_lower(unsigned char c) {
    if (c >= (unsigned char)'A' && c <= (unsigned char)'Z') {
        return (unsigned char)(c + ('a' - 'A'));
    }
    return c;
}

static bool jev_ascii_ieq_n(const char *a, size_t alen, const char *b) {
    size_t blen = strlen(b);
    if (alen != blen) return false;
    for (size_t i = 0u; i < alen; i++) {
        if (jev_ascii_lower((unsigned char)a[i]) != jev_ascii_lower((unsigned char)b[i])) {
            return false;
        }
    }
    return true;
}

static bool jev_ascii_ieq(const char *a, const char *b) {
    return jev_ascii_ieq_n(a, strlen(a), b);
}

static bool jev_has_ctl_or_crlf(const char *s, size_t n, bool allow_space) {
    for (size_t i = 0u; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\r' || c == '\n' || c == '\0' || c == 0x7fu) return true;
        if (allow_space) {
            if (c < 0x20u && c != '\t') return true;
        } else {
            if (c <= 0x20u) return true;
        }
    }
    return false;
}

static bool jev_is_http_token_char(unsigned char c) {
    if (c >= 'a' && c <= 'z') return true;
    if (c >= 'A' && c <= 'Z') return true;
    if (c >= '0' && c <= '9') return true;
    switch (c) {
        case '!': case '#': case '$': case '%': case '&': case '\'':
        case '*': case '+': case '-': case '.': case '^': case '_':
        case '`': case '|': case '~':
            return true;
        default:
            return false;
    }
}

static bool jev_valid_token(const char *s, size_t n) {
    if (n == 0u) return false;
    for (size_t i = 0u; i < n; i++) {
        if (!jev_is_http_token_char((unsigned char)s[i])) return false;
    }
    return true;
}

static bool jev_header_has_token(const char *val, size_t len, const char *token) {
    size_t i = 0u;
    while (i < len) {
        while (i < len && (val[i] == ',' || val[i] == ' ' || val[i] == '\t')) i++;
        size_t start = i;
        while (i < len && val[i] != ',') i++;
        size_t end = i;
        while (end > start && (val[end - 1u] == ' ' || val[end - 1u] == '\t')) end--;
        if (end > start && jev_ascii_ieq_n(val + start, end - start, token)) {
            return true;
        }
    }
    return false;
}

static bool jev_parse_u64_dec(const char *s, size_t len, uint64_t *out) {
    if (len == 0u) return false;
    uint64_t v = 0u;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < '0' || c > '9') return false;
        uint64_t d = (uint64_t)(c - '0');
        if (v > (UINT64_MAX - d) / 10u) return false;
        v = v * 10u + d;
    }
    *out = v;
    return true;
}

static bool jev_parse_u64_hex(const char *s, size_t len, uint64_t *out) {
    if (len == 0u) return false;
    uint64_t v = 0u;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        uint64_t d;
        if (c >= '0' && c <= '9') d = (uint64_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint64_t)(10 + (c - 'a'));
        else if (c >= 'A' && c <= 'F') d = (uint64_t)(10 + (c - 'A'));
        else return false;
        if (v > (UINT64_MAX - d) / 16u) return false;
        v = (v << 4u) | d;
    }
    *out = v;
    return true;
}

/* =========================================================================
 * URL Parser (http:// and https://, IPv4, hostname, [IPv6], :port, path+query)
 * ========================================================================= */

static void jev_url_free(jev_url_t *u) {
    free(u->host);
    free(u->host_lower);
    free(u->host_header);
    free(u->target);
    memset(u, 0, sizeof(*u));
}

static bool jev_url_parse(const char *raw, jev_url_t *out) {
    memset(out, 0, sizeof(*out));
    if (!raw || raw[0] == '\0') return false;

    size_t raw_len = strlen(raw);
    if (jev_has_ctl_or_crlf(raw, raw_len, false)) return false;

    const char *p = raw;
    bool is_tls = false;
    if (raw_len >= 8u && jev_ascii_ieq_n(p, 8u, "https://")) {
        is_tls = true;
        p += 8u;
    } else if (raw_len >= 7u && jev_ascii_ieq_n(p, 7u, "http://")) {
        is_tls = false;
        p += 7u;
    } else {
        return false;
    }

    const char *auth_start = p;
    while (*p != '\0' && *p != '/' && *p != '?' && *p != '#') {
        if (*p == '@') return false; /* userinfo unsupported */
        p++;
    }
    const char *auth_end = p;
    if (auth_end == auth_start) return false;

    const char *host_start = NULL;
    const char *host_end = NULL;
    const char *port_start = NULL;
    bool is_ipv6 = false;

    if (*auth_start == '[') {
        is_ipv6 = true;
        host_start = auth_start + 1u;
        const char *rb = host_start;
        while (rb < auth_end && *rb != ']') {
            unsigned char c = (unsigned char)*rb;
            bool ok = (c >= '0' && c <= '9') ||
                      (c >= 'a' && c <= 'f') ||
                      (c >= 'A' && c <= 'F') ||
                      c == ':' || c == '.';
            if (!ok) return false;
            rb++;
        }
        if (rb >= auth_end || *rb != ']' || rb == host_start) return false;
        host_end = rb;
        const char *after = rb + 1u;
        if (after < auth_end) {
            if (*after != ':') return false;
            port_start = after + 1u;
        }
    } else {
        host_start = auth_start;
        const char *colon = NULL;
        for (const char *q = auth_start; q < auth_end; q++) {
            if (*q == '[' || *q == ']') return false;
            if (*q == ':') {
                if (colon != NULL) return false; /* multiple colons outside [] */
                colon = q;
            }
        }
        if (colon != NULL) {
            host_end = colon;
            port_start = colon + 1u;
        } else {
            host_end = auth_end;
        }
        if (host_end == host_start) return false;
    }

    uint16_t default_port = is_tls ? 443u : 80u;
    uint16_t port = default_port;
    bool has_explicit_port = false;
    if (port_start != NULL) {
        size_t plen = (size_t)(auth_end - port_start);
        uint64_t parsed_port = 0u;
        if (!jev_parse_u64_dec(port_start, plen, &parsed_port) ||
            parsed_port == 0u || parsed_port > 65535u) {
            return false;
        }
        port = (uint16_t)parsed_port;
        has_explicit_port = true;
    }

    size_t host_len = (size_t)(host_end - host_start);
    if (host_len == 0u || host_len > 255u) return false;

    out->host = jev_xstrndup(host_start, host_len);
    out->host_lower = jev_xstrndup(host_start, host_len);
    for (size_t i = 0u; i < host_len; i++) {
        out->host_lower[i] = (char)jev_ascii_lower((unsigned char)out->host_lower[i]);
    }
    out->port = port;
    out->is_tls = is_tls;
    out->is_ipv6 = is_ipv6;

    /* Format Host header value (omit default port) */
    jev_buf_t hb;
    jev_buf_init(&hb);
    if (is_ipv6) jev_buf_push(&hb, '[');
    jev_buf_append(&hb, host_start, host_len);
    if (is_ipv6) jev_buf_push(&hb, ']');
    if (has_explicit_port && port != default_port) {
        jev_buf_push(&hb, ':');
        jev_buf_append_u64(&hb, (uint64_t)port);
    }
    out->host_header = jev_buf_take(&hb, NULL);

    /* Format request-target (origin-form, stripping #fragment) */
    const char *path_start = p;
    const char *path_end = path_start;
    while (*path_end != '\0' && *path_end != '#') path_end++;

    jev_buf_t tb;
    jev_buf_init(&tb);
    if (path_start == path_end) {
        jev_buf_push(&tb, '/');
    } else if (*path_start == '?') {
        jev_buf_push(&tb, '/');
        jev_buf_append(&tb, path_start, (size_t)(path_end - path_start));
    } else {
        jev_buf_append(&tb, path_start, (size_t)(path_end - path_start));
    }
    out->target = jev_buf_take(&tb, NULL);

    return true;
}

/* =========================================================================
 * mbedTLS Thread-Safe RNG & Non-Blocking BIO Callbacks
 * ========================================================================= */

static int jev_http_rng(void *ctx, unsigned char *out, size_t len) {
    jev_http_client_t *c = (jev_http_client_t *)ctx;
    jev_mutex_lock(&c->rng_mu);
    int ret = mbedtls_ctr_drbg_random(&c->ctr_drbg, out, len);
    jev_mutex_unlock(&c->rng_mu);
    return ret;
}

static int jev_bio_send(void *ctx, const unsigned char *buf, size_t len) {
    jev_http_conn_t *conn = (jev_http_conn_t *)ctx;
    for (;;) {
        int r = jev_sock_send_raw(conn->sock, buf, len);
        if (r > 0) return r;
        if (r == 0) return MBEDTLS_ERR_SSL_CONN_EOF;
        int e = jev_sock_last_err();
        if (jev_sock_is_intr(e)) continue;
        if (jev_sock_is_wouldblock(e)) return MBEDTLS_ERR_SSL_WANT_WRITE;
        return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    }
}

static int jev_bio_recv(void *ctx, unsigned char *buf, size_t len) {
    jev_http_conn_t *conn = (jev_http_conn_t *)ctx;
    for (;;) {
        int r = jev_sock_recv_raw(conn->sock, buf, len, 0);
        if (r > 0) return r;
        if (r == 0) return 0; /* peer EOF */
        int e = jev_sock_last_err();
        if (jev_sock_is_intr(e)) continue;
        if (jev_sock_is_wouldblock(e)) return MBEDTLS_ERR_SSL_WANT_READ;
        return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    }
}

/* =========================================================================
 * Connection Lifecycle, TCP Connect, TLS Handshake, Low-Level I/O
 * ========================================================================= */

static void jev_conn_close(jev_http_conn_t *conn) {
    if (!conn) return;
    if (conn->ssl_inited) {
        if (conn->sock != JEV_INVALID_SOCK) {
            /* Best-effort non-blocking close_notify */
            (void)mbedtls_ssl_close_notify(&conn->ssl);
        }
        mbedtls_ssl_free(&conn->ssl);
        conn->ssl_inited = false;
    }
    jev_sock_close(conn->sock);
    conn->sock = JEV_INVALID_SOCK;
    free(conn->host_key);
    free(conn);
}

static jev_sock_t jev_tcp_connect(const char *host, uint16_t port, uint64_t deadline_ms) {
    if (jev_remaining_poll_ms(deadline_ms) < 0) return JEV_INVALID_SOCK;

    char port_str[16];
    (void)snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
        return JEV_INVALID_SOCK;
    }

    jev_sock_t connected = JEV_INVALID_SOCK;
    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        if (jev_remaining_poll_ms(deadline_ms) < 0) break;

        jev_sock_t s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == JEV_INVALID_SOCK) continue;

        if (!jev_sock_set_nonblock(s)) {
            jev_sock_close(s);
            continue;
        }

#if defined(SO_NOSIGPIPE)
        {
            int one = 1;
            (void)setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, (socklen_t)sizeof(one));
        }
#endif
        {
            int one = 1;
#if defined(_WIN32)
            (void)setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, (int)sizeof(one));
#else
            (void)setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, (socklen_t)sizeof(one));
#endif
        }

#if defined(_WIN32)
        int cr = connect(s, ai->ai_addr, (int)ai->ai_addrlen);
#else
        int cr = connect(s, ai->ai_addr, ai->ai_addrlen);
#endif
        if (cr == 0) {
            connected = s;
            break;
        }

        int e = jev_sock_last_err();
        if (!jev_sock_is_wouldblock(e)) {
            jev_sock_close(s);
            continue;
        }

        if (!jev_sock_wait(s, POLLOUT, deadline_ms)) {
            jev_sock_close(s);
            if (jev_remaining_poll_ms(deadline_ms) < 0) break;
            continue;
        }

        int so_err = 0;
#if defined(_WIN32)
        int so_len = (int)sizeof(so_err);
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&so_err, &so_len) == 0 && so_err == 0) {
            connected = s;
            break;
        }
#else
        socklen_t so_len = (socklen_t)sizeof(so_err);
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, &so_err, &so_len) == 0 && so_err == 0) {
            connected = s;
            break;
        }
#endif
        jev_sock_close(s);
    }

    freeaddrinfo(res);
    return connected;
}

static jev_http_conn_t *jev_conn_open(jev_http_client_t *c,
                                      const jev_url_t *u,
                                      uint64_t deadline_ms) {
    jev_sock_t s = jev_tcp_connect(u->host, u->port, deadline_ms);
    if (s == JEV_INVALID_SOCK) return NULL;

    jev_http_conn_t *conn = (jev_http_conn_t *)jev_xcalloc(1u, sizeof(*conn));
    conn->sock = s;
    conn->host_key = jev_xstrdup(u->host_lower);
    conn->port = u->port;
    conn->is_tls = u->is_tls;
    conn->deadline_ms = deadline_ms;
    conn->last_used_ms = jev_now_ms();

    if (!u->is_tls) {
        return conn;
    }

    mbedtls_ssl_init(&conn->ssl);
    conn->ssl_inited = true;

    if (mbedtls_ssl_setup(&conn->ssl, &c->ssl_conf) != 0) {
        jev_conn_close(conn);
        return NULL;
    }
    if (mbedtls_ssl_set_hostname(&conn->ssl, u->host) != 0) {
        jev_conn_close(conn);
        return NULL;
    }
    mbedtls_ssl_set_bio(&conn->ssl, conn, jev_bio_send, jev_bio_recv, NULL);

    for (;;) {
        if (jev_remaining_poll_ms(deadline_ms) < 0) {
            jev_conn_close(conn);
            return NULL;
        }
        int ret = mbedtls_ssl_handshake(&conn->ssl);
        if (ret == 0) break;
        if (ret == MBEDTLS_ERR_SSL_WANT_READ) {
            if (!jev_sock_wait(conn->sock, POLLIN, deadline_ms)) {
                jev_conn_close(conn);
                return NULL;
            }
            continue;
        }
        if (ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (!jev_sock_wait(conn->sock, POLLOUT, deadline_ms)) {
                jev_conn_close(conn);
                return NULL;
            }
            continue;
        }
#if defined(MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET)
        if (ret == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) {
            continue;
        }
#endif
        jev_conn_close(conn);
        return NULL;
    }

    if (mbedtls_ssl_get_verify_result(&conn->ssl) != 0u) {
        jev_conn_close(conn);
        return NULL;
    }

    return conn;
}

/*
 * Probe whether an idle pooled socket is still clean & open before writing.
 * Discards sockets with POLLERR/POLLHUP/POLLNVAL or peer EOF.
 * For TLS 1.3, drains any post-handshake NewSessionTicket records non-blockingly.
 */
static bool jev_conn_is_alive(jev_http_conn_t *conn, uint64_t now_ms) {
    if (!conn || conn->sock == JEV_INVALID_SOCK) return false;
    if (now_ms >= conn->last_used_ms && (now_ms - conn->last_used_ms) > JEV_HTTP_IDLE_TTL_MS) {
        return false;
    }

    int rev = jev_sock_poll(conn->sock, (short)(POLLIN | POLLHUP | POLLERR), 0);
    if (rev < 0) return false;
    if (rev == 0) return true;
    if ((rev & (POLLERR | POLLHUP | POLLNVAL)) != 0) return false;

    if ((rev & POLLIN) != 0) {
        if (!conn->is_tls) {
            /* Plain HTTP idle socket should never have unread bytes or EOF */
            return false;
        }
        /* Check for raw TCP EOF first */
        unsigned char peek_byte = 0u;
        int pr = jev_sock_recv_raw(conn->sock, &peek_byte, 1u, MSG_PEEK);
        if (pr <= 0) return false;

        /*
         * On TLS 1.3, servers may send NewSessionTicket records while idle.
         * Attempt a non-blocking read of 1 byte: if mbedTLS consumes ticket
         * records and returns WANT_READ, the connection is healthy and clean.
         * Any app data, close_notify, EOF, or error means discard.
         */
        for (unsigned int tries = 0u; tries < 4u; tries++) {
            unsigned char b = 0u;
            int r = mbedtls_ssl_read(&conn->ssl, &b, 1u);
            if (r == MBEDTLS_ERR_SSL_WANT_READ) {
                return true;
            }
#if defined(MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET)
            if (r == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) {
                continue;
            }
#endif
            return false;
        }
        return false;
    }

    return true;
}

static bool jev_conn_write_all(jev_http_conn_t *conn,
                               const void *data,
                               size_t len,
                               uint64_t deadline_ms) {
    conn->deadline_ms = deadline_ms;
    const uint8_t *p = (const uint8_t *)data;
    size_t sent = 0u;

    while (sent < len) {
        if (jev_remaining_poll_ms(deadline_ms) < 0) return false;
        size_t chunk = len - sent;
        if (chunk > (size_t)16384u) chunk = (size_t)16384u;

        if (conn->is_tls) {
            int ret = mbedtls_ssl_write(&conn->ssl, p + sent, chunk);
            if (ret > 0) {
                sent += (size_t)ret;
                continue;
            }
            if (ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
                if (!jev_sock_wait(conn->sock, POLLOUT, deadline_ms)) return false;
                continue;
            }
            if (ret == MBEDTLS_ERR_SSL_WANT_READ) {
                if (!jev_sock_wait(conn->sock, POLLIN, deadline_ms)) return false;
                continue;
            }
            return false;
        } else {
            int ret = jev_sock_send_raw(conn->sock, p + sent, chunk);
            if (ret > 0) {
                sent += (size_t)ret;
                continue;
            }
            if (ret == 0) return false;
            int e = jev_sock_last_err();
            if (jev_sock_is_intr(e)) continue;
            if (jev_sock_is_wouldblock(e)) {
                if (!jev_sock_wait(conn->sock, POLLOUT, deadline_ms)) return false;
                continue;
            }
            return false;
        }
    }
    return true;
}

/*
 * Read > 0 bytes into dst, 0 on clean EOF, -1 on error (sets *timed_out on timeout).
 */
static int jev_conn_read_some(jev_http_conn_t *conn,
                              uint8_t *dst,
                              size_t cap,
                              uint64_t deadline_ms,
                              bool *timed_out) {
    conn->deadline_ms = deadline_ms;
    *timed_out = false;

    for (;;) {
        if (jev_remaining_poll_ms(deadline_ms) < 0) {
            *timed_out = true;
            return -1;
        }

        if (conn->is_tls) {
            int ret = mbedtls_ssl_read(&conn->ssl, dst, cap);
            if (ret > 0) return ret;
            if (ret == 0 || ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return 0;
            if (ret == MBEDTLS_ERR_SSL_WANT_READ) {
                if (!jev_sock_wait(conn->sock, POLLIN, deadline_ms)) {
                    if (jev_remaining_poll_ms(deadline_ms) < 0) *timed_out = true;
                    return -1;
                }
                continue;
            }
            if (ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
                if (!jev_sock_wait(conn->sock, POLLOUT, deadline_ms)) {
                    if (jev_remaining_poll_ms(deadline_ms) < 0) *timed_out = true;
                    return -1;
                }
                continue;
            }
#if defined(MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET)
            if (ret == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) {
                continue;
            }
#endif
            return -1;
        } else {
            int ret = jev_sock_recv_raw(conn->sock, dst, cap, 0);
            if (ret > 0) return ret;
            if (ret == 0) return 0;
            int e = jev_sock_last_err();
            if (jev_sock_is_intr(e)) continue;
            if (jev_sock_is_wouldblock(e)) {
                if (!jev_sock_wait(conn->sock, POLLIN, deadline_ms)) {
                    if (jev_remaining_poll_ms(deadline_ms) < 0) *timed_out = true;
                    return -1;
                }
                continue;
            }
            return -1;
        }
    }
}

/* =========================================================================
 * Thread-Safe Connection Pool
 * ========================================================================= */

static bool jev_conn_matches_key(const jev_http_conn_t *conn,
                                 bool is_tls,
                                 const char *host_lower,
                                 uint16_t port) {
    return conn->is_tls == is_tls &&
           conn->port == port &&
           strcmp(conn->host_key, host_lower) == 0;
}

static jev_http_conn_t *jev_pool_take(jev_http_client_t *c,
                                      bool is_tls,
                                      const char *host_lower,
                                      uint16_t port) {
    uint64_t now = jev_now_ms();
    for (;;) {
        jev_http_conn_t *candidate = NULL;
        jev_mutex_lock(&c->pool_mu);
        for (size_t i = c->pool_len; i > 0u; i--) {
            size_t idx = i - 1u;
            if (jev_conn_matches_key(c->pool[idx], is_tls, host_lower, port)) {
                candidate = c->pool[idx];
                if (idx + 1u < c->pool_len) {
                    memmove(&c->pool[idx], &c->pool[idx + 1u],
                            (c->pool_len - idx - 1u) * sizeof(jev_http_conn_t *));
                }
                c->pool_len--;
                break;
            }
        }
        jev_mutex_unlock(&c->pool_mu);

        if (!candidate) return NULL;
        if (jev_conn_is_alive(candidate, now)) {
            return candidate;
        }
        jev_conn_close(candidate);
    }
}

static void jev_pool_put(jev_http_client_t *c, jev_http_conn_t *conn) {
    if (!conn) return;
    conn->last_used_ms = jev_now_ms();

    jev_http_conn_t *evict1 = NULL;
    jev_http_conn_t *evict2 = NULL;

    jev_mutex_lock(&c->pool_mu);

    /* Enforce per-host idle limit by evicting the oldest matching connection */
    size_t host_count = 0u;
    size_t oldest_host_idx = SIZE_MAX;
    for (size_t i = 0u; i < c->pool_len; i++) {
        if (jev_conn_matches_key(c->pool[i], conn->is_tls, conn->host_key, conn->port)) {
            if (oldest_host_idx == SIZE_MAX) oldest_host_idx = i;
            host_count++;
        }
    }
    if (host_count >= c->max_idle_per_host && oldest_host_idx != SIZE_MAX) {
        evict1 = c->pool[oldest_host_idx];
        if (oldest_host_idx + 1u < c->pool_len) {
            memmove(&c->pool[oldest_host_idx], &c->pool[oldest_host_idx + 1u],
                    (c->pool_len - oldest_host_idx - 1u) * sizeof(jev_http_conn_t *));
        }
        c->pool_len--;
    }

    /* Enforce total idle limit by evicting globally oldest connection */
    if (c->pool_len >= c->max_idle_total && c->pool_len > 0u) {
        evict2 = c->pool[0];
        if (c->pool_len > 1u) {
            memmove(&c->pool[0], &c->pool[1],
                    (c->pool_len - 1u) * sizeof(jev_http_conn_t *));
        }
        c->pool_len--;
    }

    if (c->pool_len < c->max_idle_total) {
        if (c->pool_len == c->pool_cap) {
            size_t next = c->pool_cap > 0u ? c->pool_cap * 2u : 16u;
            if (next > c->max_idle_total) next = c->max_idle_total;
            c->pool = (jev_http_conn_t **)jev_xrealloc(
                c->pool, next * sizeof(jev_http_conn_t *));
            c->pool_cap = next;
        }
        c->pool[c->pool_len++] = conn;
        conn = NULL;
    }

    jev_mutex_unlock(&c->pool_mu);

    if (evict1) jev_conn_close(evict1);
    if (evict2) jev_conn_close(evict2);
    if (conn) jev_conn_close(conn);
}

/* =========================================================================
 * Buffered HTTP/1.1 Reader
 * ========================================================================= */

static void jev_reader_init(jev_http_reader_t *r, jev_http_conn_t *conn) {
    memset(r, 0, sizeof(*r));
    r->conn = conn;
}

static bool jev_reader_fill(jev_http_reader_t *r, uint64_t deadline_ms) {
    if (r->pos < r->len) return true;
    if (r->eof || r->err) return false;
    r->pos = 0u;
    r->len = 0u;
    bool to = false;
    int n = jev_conn_read_some(r->conn, r->buf, sizeof(r->buf), deadline_ms, &to);
    if (n > 0) {
        r->len = (size_t)n;
        r->total_read += (size_t)n;
        return true;
    }
    if (n == 0) {
        r->eof = true;
        return false;
    }
    r->err = true;
    r->timed_out = to;
    return false;
}

/*
 * Read one CRLF (or LF) terminated line into `line_out` (without trailing CR/LF).
 * Enforces `max_len` bytes on the line (including line ending).
 */
static bool jev_reader_read_line(jev_http_reader_t *r,
                                 jev_buf_t *line_out,
                                 size_t max_len,
                                 size_t *wire_bytes,
                                 uint64_t deadline_ms) {
    jev_buf_clear(line_out);
    size_t consumed = 0u;
    for (;;) {
        if (r->pos >= r->len) {
            if (!jev_reader_fill(r, deadline_ms)) return false;
        }
        size_t avail = r->len - r->pos;
        const uint8_t *nl = (const uint8_t *)memchr(r->buf + r->pos, '\n', avail);
        if (nl != NULL) {
            size_t chunk = (size_t)(nl - (r->buf + r->pos));
            if (consumed + chunk + 1u > max_len) return false;
            jev_buf_append(line_out, r->buf + r->pos, chunk);
            r->pos += chunk + 1u;
            consumed += chunk + 1u;
            if (line_out->len > 0u && line_out->data[line_out->len - 1u] == '\r') {
                line_out->len--;
                line_out->data[line_out->len] = '\0';
            }
            if (wire_bytes) *wire_bytes += consumed;
            return true;
        }
        if (consumed + avail > max_len) return false;
        jev_buf_append(line_out, r->buf + r->pos, avail);
        r->pos = r->len;
        consumed += avail;
    }
}

static bool jev_reader_read_exact_into_buf(jev_http_reader_t *r,
                                           jev_buf_t *dst,
                                           size_t n,
                                           uint64_t deadline_ms) {
    size_t rem = n;
    while (rem > 0u) {
        if (r->pos >= r->len) {
            if (!jev_reader_fill(r, deadline_ms)) return false;
        }
        size_t avail = r->len - r->pos;
        size_t take = avail < rem ? avail : rem;
        jev_buf_append(dst, r->buf + r->pos, take);
        r->pos += take;
        rem -= take;
    }
    return true;
}

static bool jev_reader_expect_crlf(jev_http_reader_t *r, uint64_t deadline_ms) {
    if (r->pos >= r->len && !jev_reader_fill(r, deadline_ms)) return false;
    uint8_t c1 = r->buf[r->pos++];
    if (c1 == '\n') return true;
    if (c1 != '\r') return false;
    if (r->pos >= r->len && !jev_reader_fill(r, deadline_ms)) return false;
    uint8_t c2 = r->buf[r->pos++];
    return c2 == '\n';
}

/* =========================================================================
 * HTTP/1.1 Response Parser & Bounded Body Reader
 * ========================================================================= */

static bool jev_parse_status_line(const char *line,
                                  size_t len,
                                  uint16_t *out_status,
                                  bool *out_http11) {
    /* Must start with "HTTP/1.0 " or "HTTP/1.1 " */
    if (len < 12u) return false;
    if (memcmp(line, "HTTP/1.", 7u) != 0) return false;
    if (line[7] == '1') {
        *out_http11 = true;
    } else if (line[7] == '0') {
        *out_http11 = false;
    } else {
        return false;
    }
    if (line[8] != ' ') return false;
    if (line[9] < '1' || line[9] > '9' ||
        line[10] < '0' || line[10] > '9' ||
        line[11] < '0' || line[11] > '9') {
        return false;
    }
    if (len > 12u && line[12] != ' ') return false;

    *out_status = (uint16_t)((line[9] - '0') * 100 +
                             (line[10] - '0') * 10 +
                             (line[11] - '0'));
    return true;
}

static jev_resp_result_t jev_http_read_response(jev_http_conn_t *conn,
                                                const char *method,
                                                bool reused_conn,
                                                uint64_t deadline_ms,
                                                size_t limit,
                                                uint16_t *out_status,
                                                jev_buf_t *out_body,
                                                bool *out_can_pool) {
    *out_can_pool = false;
    *out_status = 0u;
    jev_buf_clear(out_body);

    jev_http_reader_t reader;
    jev_reader_init(&reader, conn);

    jev_buf_t line;
    jev_buf_init(&line);

    uint16_t status = 0u;
    bool is_http11 = true;
    bool has_cl = false;
    uint64_t content_length = 0u;
    bool is_chunked = false;
    bool conn_close = false;
    bool conn_keep_alive = false;

    unsigned int info_count = 0u;
    for (;;) {
        size_t header_wire = 0u;
        if (!jev_reader_read_line(&reader, &line, JEV_HTTP_MAX_HEADER_BYTES,
                                  &header_wire, deadline_ms)) {
            jev_buf_free(&line);
            if (reused_conn && reader.total_read == 0u && !reader.timed_out) {
                return JEV_RESP_STALE_POOL;
            }
            return JEV_RESP_TRANSPORT_ERR;
        }

        if (!jev_parse_status_line(jev_buf_cstr(&line), line.len, &status, &is_http11)) {
            jev_buf_free(&line);
            return JEV_RESP_TRANSPORT_ERR;
        }

        has_cl = false;
        content_length = 0u;
        is_chunked = false;
        conn_close = false;
        conn_keep_alive = false;

        /* Parse headers until empty line */
        for (;;) {
            if (header_wire >= JEV_HTTP_MAX_HEADER_BYTES) {
                jev_buf_free(&line);
                return JEV_RESP_TRANSPORT_ERR;
            }
            size_t rem_hdr = JEV_HTTP_MAX_HEADER_BYTES - header_wire;
            if (!jev_reader_read_line(&reader, &line, rem_hdr, &header_wire, deadline_ms)) {
                jev_buf_free(&line);
                return JEV_RESP_TRANSPORT_ERR;
            }
            if (line.len == 0u) break;

            const char *s = jev_buf_cstr(&line);
            const char *colon = (const char *)memchr(s, ':', line.len);
            if (!colon || colon == s) {
                jev_buf_free(&line);
                return JEV_RESP_TRANSPORT_ERR;
            }

            size_t name_len = (size_t)(colon - s);
            const char *val = colon + 1u;
            size_t val_len = line.len - name_len - 1u;
            while (val_len > 0u && (*val == ' ' || *val == '\t')) {
                val++;
                val_len--;
            }
            while (val_len > 0u && (val[val_len - 1u] == ' ' || val[val_len - 1u] == '\t')) {
                val_len--;
            }

            if (jev_ascii_ieq_n(s, name_len, "Content-Length")) {
                uint64_t parsed_cl = 0u;
                if (!jev_parse_u64_dec(val, val_len, &parsed_cl)) {
                    jev_buf_free(&line);
                    return JEV_RESP_TRANSPORT_ERR;
                }
                if (has_cl && content_length != parsed_cl) {
                    jev_buf_free(&line);
                    return JEV_RESP_TRANSPORT_ERR;
                }
                has_cl = true;
                content_length = parsed_cl;
            } else if (jev_ascii_ieq_n(s, name_len, "Transfer-Encoding")) {
                if (jev_header_has_token(val, val_len, "chunked")) {
                    is_chunked = true;
                }
            } else if (jev_ascii_ieq_n(s, name_len, "Connection")) {
                if (jev_header_has_token(val, val_len, "close")) {
                    conn_close = true;
                }
                if (jev_header_has_token(val, val_len, "keep-alive")) {
                    conn_keep_alive = true;
                }
            }
        }

        /* Skip interim 1xx responses (except 101 Switching Protocols) */
        if (status >= 100u && status < 200u && status != 101u) {
            info_count++;
            if (info_count > JEV_HTTP_MAX_1XX_RESPONSES) {
                jev_buf_free(&line);
                return JEV_RESP_TRANSPORT_ERR;
            }
            continue;
        }
        break;
    }

    bool keep_alive = is_http11 ? !conn_close : (conn_keep_alive && !conn_close);
    if (is_chunked && has_cl) {
        /* RFC 9112 §6.3: chunked overrides Content-Length; do not reuse connection */
        keep_alive = false;
    }

    bool no_body = jev_ascii_ieq(method, "HEAD") ||
                   status == 204u ||
                   status == 304u ||
                   (status >= 100u && status < 200u);

    if (no_body) {
        jev_buf_free(&line);
        *out_status = status;
        *out_can_pool = keep_alive && (reader.pos == reader.len) && !reader.eof;
        return JEV_RESP_OK;
    }

    if (is_chunked) {
        for (;;) {
            size_t dummy_wire = 0u;
            if (!jev_reader_read_line(&reader, &line, JEV_HTTP_MAX_CHUNK_LINE,
                                      &dummy_wire, deadline_ms)) {
                jev_buf_free(&line);
                return JEV_RESP_TRANSPORT_ERR;
            }
            const char *s = jev_buf_cstr(&line);
            size_t slen = line.len;
            const char *semi = (const char *)memchr(s, ';', slen);
            if (semi != NULL) slen = (size_t)(semi - s);
            while (slen > 0u && (*s == ' ' || *s == '\t')) {
                s++;
                slen--;
            }
            while (slen > 0u && (s[slen - 1u] == ' ' || s[slen - 1u] == '\t')) {
                slen--;
            }

            uint64_t chunk_len = 0u;
            if (!jev_parse_u64_hex(s, slen, &chunk_len)) {
                jev_buf_free(&line);
                return JEV_RESP_TRANSPORT_ERR;
            }

            if (chunk_len == 0u) {
                /* Consume trailer headers until empty line */
                size_t trailer_wire = 0u;
                for (;;) {
                    if (trailer_wire >= JEV_HTTP_MAX_TRAILER_BYTES) {
                        jev_buf_free(&line);
                        return JEV_RESP_TRANSPORT_ERR;
                    }
                    if (!jev_reader_read_line(&reader, &line,
                                              JEV_HTTP_MAX_TRAILER_BYTES - trailer_wire,
                                              &trailer_wire, deadline_ms)) {
                        jev_buf_free(&line);
                        return JEV_RESP_TRANSPORT_ERR;
                    }
                    if (line.len == 0u) break;
                }
                break;
            }

            if (chunk_len > (uint64_t)(limit - out_body->len)) {
                jev_buf_free(&line);
                return JEV_RESP_LIMIT_EXCEEDED;
            }

            if (!jev_reader_read_exact_into_buf(&reader, out_body, (size_t)chunk_len, deadline_ms)) {
                jev_buf_free(&line);
                return JEV_RESP_TRANSPORT_ERR;
            }

            if (!jev_reader_expect_crlf(&reader, deadline_ms)) {
                jev_buf_free(&line);
                return JEV_RESP_TRANSPORT_ERR;
            }
        }

        jev_buf_free(&line);
        *out_status = status;
        *out_can_pool = keep_alive && (reader.pos == reader.len) && !reader.eof;
        return JEV_RESP_OK;
    }

    jev_buf_free(&line);

    if (has_cl) {
        if (content_length > (uint64_t)limit) {
            return JEV_RESP_LIMIT_EXCEEDED;
        }
        if (content_length > 0u) {
            if (!jev_reader_read_exact_into_buf(&reader, out_body,
                                                (size_t)content_length, deadline_ms)) {
                return JEV_RESP_TRANSPORT_ERR;
            }
        }
        *out_status = status;
        *out_can_pool = keep_alive && (reader.pos == reader.len) && !reader.eof;
        return JEV_RESP_OK;
    }

    /* Close-delimited body: read until clean EOF, strictly enforcing limit */
    for (;;) {
        if (reader.pos < reader.len) {
            size_t avail = reader.len - reader.pos;
            if (avail > limit - out_body->len) {
                return JEV_RESP_LIMIT_EXCEEDED;
            }
            jev_buf_append(out_body, reader.buf + reader.pos, avail);
            reader.pos = reader.len;
        }
        if (!jev_reader_fill(&reader, deadline_ms)) {
            if (reader.eof && !reader.err) break;
            return JEV_RESP_TRANSPORT_ERR;
        }
    }

    *out_status = status;
    *out_can_pool = false;
    return JEV_RESP_OK;
}

/* =========================================================================
 * File Reader for Explicit CURL_CA_BUNDLE
 * ========================================================================= */

static bool jev_read_file_bounded(const char *path, size_t max_bytes, jev_buf_t *out) {
    jev_buf_clear(out);
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;

    uint8_t tmp[4096];
    for (;;) {
        size_t n = fread(tmp, 1u, sizeof(tmp), fp);
        if (n > 0u) {
            if (n > max_bytes - out->len) {
                (void)fclose(fp);
                return false;
            }
            jev_buf_append(out, tmp, n);
        }
        if (n < sizeof(tmp)) {
            if (ferror(fp)) {
                (void)fclose(fp);
                return false;
            }
            break;
        }
    }

    (void)fclose(fp);
    return true;
}

/* =========================================================================
 * Public API Implementation
 * ========================================================================= */

bool jev_http_client_new(const char *ca_bundle,
                         jev_http_client_t **out,
                         jev_err_t *err) {
    return jev_http_client_new_with_pool(ca_bundle, 3u, out, err);
}

bool jev_http_client_new_with_pool(const char *ca_bundle,
                                   size_t max_idle_per_host,
                                   jev_http_client_t **out,
                                   jev_err_t *err) {
    if (!out) {
        jev_err_set(err, 1, "HTTP transport failed");
        return false;
    }
    *out = NULL;

    if (!jev_http_ensure_global_init()) {
        jev_err_set(err, 1, "HTTP transport failed");
        return false;
    }

    const char *norm_ca = (ca_bundle && ca_bundle[0] != '\0') ? ca_bundle : NULL;

    jev_http_client_t *c = (jev_http_client_t *)jev_xcalloc(1u, sizeof(*c));
    mbedtls_ssl_config_init(&c->ssl_conf);
    mbedtls_x509_crt_init(&c->cacert);
    mbedtls_ctr_drbg_init(&c->ctr_drbg);
    mbedtls_entropy_init(&c->entropy);
    jev_mutex_init(&c->rng_mu);
    jev_mutex_init(&c->pool_mu);

    if (norm_ca != NULL) {
        c->ca_bundle = jev_xstrdup(norm_ca);
        jev_buf_t pem;
        jev_buf_init(&pem);
        if (!jev_read_file_bounded(norm_ca, JEV_HTTP_MAX_CA_FILE_BYTES, &pem)) {
            jev_buf_free(&pem);
            jev_http_client_free(c);
            jev_err_set(err, 1, "failed to load CURL_CA_BUNDLE");
            return false;
        }

        /* Must be non-empty PEM with no embedded NULs and at least 1 valid cert */
        bool has_nul = (pem.len > 0u && memchr(pem.data, '\0', pem.len) != NULL);
        bool has_pem = (pem.len > 0u && strstr(jev_buf_cstr(&pem), "-----BEGIN ") != NULL);
        int parse_ret = -1;
        if (!has_nul && has_pem) {
            parse_ret = mbedtls_x509_crt_parse(
                &c->cacert, (const unsigned char *)jev_buf_cstr(&pem), pem.len + 1u);
        }
        jev_buf_free(&pem);

        if (parse_ret != 0 || c->cacert.raw.len == 0u) {
            jev_http_client_free(c);
            jev_err_set(err, 1, "invalid CURL_CA_BUNDLE");
            return false;
        }
    } else {
        int parse_ret = mbedtls_x509_crt_parse(&c->cacert, JEV_CACERT_PEM, JEV_CACERT_PEM_LEN);
        if (parse_ret < 0 || c->cacert.raw.len == 0u) {
            jev_http_client_free(c);
            jev_err_set(err, 1, "HTTP transport failed");
            return false;
        }
    }

    static const unsigned char k_pers[] = "jev-fabric-http";
    if (mbedtls_ctr_drbg_seed(&c->ctr_drbg, mbedtls_entropy_func, &c->entropy,
                              k_pers, sizeof(k_pers) - 1u) != 0) {
        jev_http_client_free(c);
        jev_err_set(err, 1, "HTTP transport failed");
        return false;
    }

    if (mbedtls_ssl_config_defaults(&c->ssl_conf,
                                    MBEDTLS_SSL_IS_CLIENT,
                                    MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        jev_http_client_free(c);
        jev_err_set(err, 1, "HTTP transport failed");
        return false;
    }

    mbedtls_ssl_conf_authmode(&c->ssl_conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&c->ssl_conf, &c->cacert, NULL);
    mbedtls_ssl_conf_rng(&c->ssl_conf, jev_http_rng, c);
    mbedtls_ssl_conf_min_tls_version(&c->ssl_conf, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_max_tls_version(&c->ssl_conf, MBEDTLS_SSL_VERSION_TLS1_3);

    static const char *k_alpn_protos[] = { "http/1.1", NULL };
    (void)mbedtls_ssl_conf_alpn_protocols(&c->ssl_conf, k_alpn_protos);

    size_t per_host = max_idle_per_host > 3u ? max_idle_per_host : 3u;
    size_t total = (per_host > SIZE_MAX / 2u) ? SIZE_MAX : (per_host * 2u);
    if (total < 10u) total = 10u;

    c->max_idle_per_host = per_host;
    c->max_idle_total = total;

    *out = c;
    return true;
}

bool jev_http_client_matches_ca_bundle(const jev_http_client_t *c,
                                       const char *ca_bundle) {
    if (!c) return false;
    const char *norm = (ca_bundle && ca_bundle[0] != '\0') ? ca_bundle : NULL;
    if (!c->ca_bundle && !norm) return true;
    if (!c->ca_bundle || !norm) return false;
    return strcmp(c->ca_bundle, norm) == 0;
}

void jev_http_client_free(jev_http_client_t *c) {
    if (!c) return;
    jev_mutex_lock(&c->pool_mu);
    for (size_t i = 0u; i < c->pool_len; i++) {
        jev_conn_close(c->pool[i]);
    }
    free(c->pool);
    c->pool = NULL;
    c->pool_len = 0u;
    c->pool_cap = 0u;
    jev_mutex_unlock(&c->pool_mu);

    jev_mutex_destroy(&c->pool_mu);
    jev_mutex_destroy(&c->rng_mu);
    mbedtls_ssl_config_free(&c->ssl_conf);
    mbedtls_x509_crt_free(&c->cacert);
    mbedtls_ctr_drbg_free(&c->ctr_drbg);
    mbedtls_entropy_free(&c->entropy);
    free(c->ca_bundle);
    free(c);
}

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
                                     jev_err_t *err) {
    if (out_status) *out_status = 0u;
    if (out_body) jev_buf_clear(out_body);

    if (!c || !method || !url || !out_status || !out_body ||
        (n_headers > 0u && !headers) || (body_len > 0u && !body)) {
        jev_err_set(err, 1, "HTTP transport failed");
        return false;
    }

    size_t method_len = strlen(method);
    if (!jev_valid_token(method, method_len)) {
        jev_err_set(err, 1, "HTTP transport failed");
        return false;
    }

    jev_url_t parsed;
    if (!jev_url_parse(url, &parsed)) {
        jev_err_set(err, 1, "HTTP transport failed");
        return false;
    }

    /* Validate user headers & detect overrides */
    bool has_host = false;
    bool has_cl = false;
    bool has_conn = false;
    bool has_ae = false;
    bool has_ua = false;

    for (size_t i = 0u; i < n_headers; i++) {
        const char *hn = headers[i].name;
        const char *hv = headers[i].value;
        if (!hn || !hv) {
            jev_url_free(&parsed);
            jev_err_set(err, 1, "HTTP transport failed");
            return false;
        }
        size_t hn_len = strlen(hn);
        size_t hv_len = strlen(hv);
        if (!jev_valid_token(hn, hn_len) || jev_has_ctl_or_crlf(hv, hv_len, true)) {
            jev_url_free(&parsed);
            jev_err_set(err, 1, "HTTP transport failed");
            return false;
        }
        if (jev_ascii_ieq_n(hn, hn_len, "Host")) has_host = true;
        else if (jev_ascii_ieq_n(hn, hn_len, "Content-Length")) has_cl = true;
        else if (jev_ascii_ieq_n(hn, hn_len, "Connection")) has_conn = true;
        else if (jev_ascii_ieq_n(hn, hn_len, "Accept-Encoding")) has_ae = true;
        else if (jev_ascii_ieq_n(hn, hn_len, "User-Agent")) has_ua = true;
    }

    /* Build HTTP/1.1 request head (and inline body if small) */
    jev_buf_t req;
    jev_buf_init_cap(&req, 512u + (body_len <= JEV_HTTP_INLINE_BODY_LIMIT ? body_len : 0u));
    jev_buf_append(&req, method, method_len);
    jev_buf_push(&req, ' ');
    jev_buf_append_c(&req, parsed.target);
    jev_buf_append_c(&req, " HTTP/1.1\r\n");

    if (!has_host) {
        jev_buf_append_c(&req, "Host: ");
        jev_buf_append_c(&req, parsed.host_header);
        jev_buf_append_c(&req, "\r\n");
    }
    if (!has_conn) {
        jev_buf_append_c(&req, "Connection: keep-alive\r\n");
    }
    if (!has_ae) {
        jev_buf_append_c(&req, "Accept-Encoding: identity\r\n");
    }
    if (!has_ua) {
        jev_buf_append_c(&req, "User-Agent: jev-fabric/1.0\r\n");
    }

    bool need_cl = body_len > 0u ||
                   jev_ascii_ieq(method, "POST") ||
                   jev_ascii_ieq(method, "PUT") ||
                   jev_ascii_ieq(method, "PATCH");
    if (!has_cl && need_cl) {
        jev_buf_append_c(&req, "Content-Length: ");
        jev_buf_append_u64(&req, (uint64_t)body_len);
        jev_buf_append_c(&req, "\r\n");
    }

    for (size_t i = 0u; i < n_headers; i++) {
        jev_buf_append_c(&req, headers[i].name);
        jev_buf_append_c(&req, ": ");
        jev_buf_append_c(&req, headers[i].value);
        jev_buf_append_c(&req, "\r\n");
    }
    jev_buf_append_c(&req, "\r\n");

    bool body_inlined = false;
    if (body_len > 0u && body_len <= JEV_HTTP_INLINE_BODY_LIMIT) {
        jev_buf_append(&req, body, body_len);
        body_inlined = true;
    }

    uint64_t deadline_ms = jev_deadline_from_ms(timeout_ms);

    /*
     * Attempt loop: at most 1 transparent reconnect if a pooled idle keep-alive
     * socket was closed by the peer before any response bytes arrived.
     * Fresh connections are NEVER retried.
     */
    bool allow_pool = true;
    for (unsigned int attempt = 0u; attempt < 2u; attempt++) {
        if (jev_remaining_poll_ms(deadline_ms) < 0) {
            jev_buf_free(&req);
            jev_url_free(&parsed);
            jev_buf_clear(out_body);
            *out_status = 0u;
            jev_err_set(err, 1, "HTTP transport failed");
            return false;
        }

        jev_http_conn_t *conn = NULL;
        bool reused = false;
        if (allow_pool) {
            conn = jev_pool_take(c, parsed.is_tls, parsed.host_lower, parsed.port);
            if (conn) reused = true;
        }
        if (!conn) {
            conn = jev_conn_open(c, &parsed, deadline_ms);
            if (!conn) {
                jev_buf_free(&req);
                jev_url_free(&parsed);
                jev_buf_clear(out_body);
                *out_status = 0u;
                jev_err_set(err, 1, "HTTP transport failed");
                return false;
            }
            reused = false;
        }

        bool wrote = jev_conn_write_all(conn, req.data, req.len, deadline_ms);
        if (wrote && body_len > 0u && !body_inlined) {
            wrote = jev_conn_write_all(conn, body, body_len, deadline_ms);
        }
        if (!wrote) {
            jev_conn_close(conn);
            if (reused && jev_remaining_poll_ms(deadline_ms) >= 0) {
                allow_pool = false;
                continue;
            }
            jev_buf_free(&req);
            jev_url_free(&parsed);
            jev_buf_clear(out_body);
            *out_status = 0u;
            jev_err_set(err, 1, "HTTP transport failed");
            return false;
        }

        bool can_pool = false;
        jev_resp_result_t rr = jev_http_read_response(conn, method, reused,
                                                      deadline_ms, limit,
                                                      out_status, out_body,
                                                      &can_pool);
        if (rr == JEV_RESP_OK) {
            if (can_pool) {
                jev_pool_put(c, conn);
            } else {
                jev_conn_close(conn);
            }
            jev_buf_free(&req);
            jev_url_free(&parsed);
            return true;
        }

        jev_conn_close(conn);
        jev_buf_clear(out_body);
        *out_status = 0u;

        if (rr == JEV_RESP_STALE_POOL && reused && jev_remaining_poll_ms(deadline_ms) >= 0) {
            allow_pool = false;
            continue;
        }

        jev_buf_free(&req);
        jev_url_free(&parsed);
        if (rr == JEV_RESP_LIMIT_EXCEEDED) {
            jev_err_set(err, 1, "HTTP response exceeded byte limit");
        } else {
            jev_err_set(err, 1, "HTTP transport failed");
        }
        return false;
    }

    jev_buf_free(&req);
    jev_url_free(&parsed);
    jev_buf_clear(out_body);
    *out_status = 0u;
    jev_err_set(err, 1, "HTTP transport failed");
    return false;
}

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
                                  jev_err_t *err) {
    return jev_http_client_request_bounded(c, "POST", url, headers, n_headers,
                                           body, body_len, timeout_ms, limit,
                                           out_status, out_body, err);
}
