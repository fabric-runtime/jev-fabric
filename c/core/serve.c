#include "jev_serve_core.h"
#include "jev_print.h"
#include "jev_text.h"
#include "jev_time_core.h"
#include "jev_wire.h"

#include <stdlib.h>
#include <string.h>

/* ---- Inlined constants/helpers from cli.rs, jobs.rs, spool.rs, streams.rs */

#define SERVE_CWD_MAX            ((size_t)4096u)
#define SERVE_LABEL_MAX          ((size_t)120u)
#define SERVE_SPOOL_RING         UINT64_C(1048576)
#define SERVE_SPOOL_RING_MAX     UINT64_C(16777216)
#define SERVE_SPOOL_READ_DEFAULT UINT64_C(65536)
#define SERVE_SPOOL_READ_MAX     UINT64_C(4194304)
#define SERVE_SPOOL_WRITE_MAX    ((size_t)1048576u)

static const char *const SERVE_CONCURRENCY_ERROR =
    "--decision-concurrency must be an integer from 1 to 32";
static const char *const SERVE_LABEL_ERROR =
    "label must be 1..120 printable characters on one line";
static const char *const SERVE_BUDGETS_ERROR =
    "serve budgets must be integers: [max-evaluations [max-tokens]]";
static const char *const SERVE_ARGV_ERROR =
    "argv must be an array of 1 to 57 strings";

const char *const JEV_SERVE_FEATURES[JEV_SERVE_FEATURES_COUNT] = {
    "follow",
    "list",
    "label",
    "start-24h",
    "serve-24h",
    "serve-concurrent",
    "sessions",
    "cwd",
    "durable-input",
    "read",
    "jev-request-credential",
    "decisions",
    "decision-targets",
    "gemini-decisions",
    "decision-media",
    "decision-concurrency",
    "decision-cancel",
    "wide-io",
};

void jev_serve_features_json_into(jev_buf_t *out) {
    if (!out) return;
    jev_buf_push(out, '[');
    for (size_t i = 0u; i < JEV_SERVE_FEATURES_COUNT; i++) {
        if (i > 0u) jev_buf_push(out, ',');
        const char *f = JEV_SERVE_FEATURES[i];
        jev_print_quote_into(out, f, strlen(f));
    }
    jev_buf_push(out, ']');
}

/* ---- Minimal standalone helpers matching Rust core modules -------------- */

static bool serve_printable(uint32_t code) {
    return code >= 32u
        && code != 127u
        && (code < 128u || code > 159u)
        && code != 8232u
        && code != 8233u;
}

static bool serve_label_checked(const char *s, size_t len, char **out, jev_err_t *err) {
    const uint8_t *p = (const uint8_t *)(s ? s : "");
    size_t i = 0u;
    size_t count = 0u;
    while (i < len) {
        uint32_t cp = 0u;
        size_t adv = jev_text_utf8_next(p + i, len - i, &cp);
        if (adv == 0u || !serve_printable(cp)) {
            jev_err_set(err, 2, SERVE_LABEL_ERROR);
            return false;
        }
        i += adv;
        count++;
    }
    if (count < 1u || count > SERVE_LABEL_MAX) {
        jev_err_set(err, 2, SERVE_LABEL_ERROR);
        return false;
    }
    if (out) *out = jev_xstrndup(s, len);
    return true;
}

static bool serve_is_absolute_cwd(const char *path, size_t len) {
    if (len > 0u && path[0] == '/') {
        return true;
    }
#ifdef _WIN32
    if (len >= 3u) {
        unsigned char c = (unsigned char)path[0];
        bool alpha = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        if (alpha && path[1] == ':' && (path[2] == '\\' || path[2] == '/')) {
            return true;
        }
    }
    if (len >= 2u && path[0] == '\\' && path[1] == '\\') {
        return true;
    }
#endif
    return false;
}

static bool serve_cwd_checked(const char *path, size_t len, char **out, jev_err_t *err) {
    if (path && serve_is_absolute_cwd(path, len) && jev_text_cp_length(path, len) <= SERVE_CWD_MAX) {
        if (out) *out = jev_xstrndup(path, len);
        return true;
    }
    jev_err_set(err, 2, "cwd must be an absolute path");
    return false;
}

static bool serve_decision_concurrency_checked(const char *raw, size_t len,
                                               uint32_t *out, jev_err_t *err) {
    if (!raw || !jev_text_is_ascii_digits(raw, len)) {
        jev_err_set(err, 2, SERVE_CONCURRENCY_ERROR);
        return false;
    }
    uint32_t n = 0u;
    if (!jev_time_read_u32(raw, len, &n) || n < 1u || n > JEV_SERVE_CONCURRENCY_MAX) {
        jev_err_set(err, 2, SERVE_CONCURRENCY_ERROR);
        return false;
    }
    if (out) *out = n;
    return true;
}

static void serve_push_utf8(jev_buf_t *out, uint32_t cp) {
    char tmp[4];
    if (cp < 0x80u) {
        jev_buf_push(out, (char)cp);
    } else if (cp < 0x800u) {
        tmp[0] = (char)(0xC0u | (cp >> 6u));
        tmp[1] = (char)(0x80u | (cp & 0x3Fu));
        jev_buf_append(out, tmp, 2u);
    } else if (cp < 0x10000u) {
        tmp[0] = (char)(0xE0u | (cp >> 12u));
        tmp[1] = (char)(0x80u | ((cp >> 6u) & 0x3Fu));
        tmp[2] = (char)(0x80u | (cp & 0x3Fu));
        jev_buf_append(out, tmp, 3u);
    } else {
        tmp[0] = (char)(0xF0u | (cp >> 18u));
        tmp[1] = (char)(0x80u | ((cp >> 12u) & 0x3Fu));
        tmp[2] = (char)(0x80u | ((cp >> 6u) & 0x3Fu));
        tmp[3] = (char)(0x80u | (cp & 0x3Fu));
        jev_buf_append(out, tmp, 4u);
    }
}

static void serve_push_replacement(jev_buf_t *out) {
    static const char repl[3] = { (char)0xEFu, (char)0xBFu, (char)0xBDu };
    jev_buf_append(out, repl, 3u);
}

static void serve_streams_begin(uint8_t b, uint8_t *need, uint32_t *code,
                                uint32_t *minimum, jev_buf_t *out) {
    if (b < 128u) {
        jev_buf_push(out, (char)b);
    } else if (b >= 194u && b <= 244u) {
        if (b < 224u) {
            *need = 1u;
            *code = (uint32_t)(b % 32u);
            *minimum = 128u;
        } else if (b < 240u) {
            *need = 2u;
            *code = (uint32_t)(b % 16u);
            *minimum = 2048u;
        } else {
            *need = 3u;
            *code = (uint32_t)(b % 8u);
            *minimum = 65536u;
        }
    } else {
        serve_push_replacement(out);
    }
}

static void serve_streams_text_into(const uint8_t *bytes, size_t len, jev_buf_t *out) {
    uint8_t need = 0u;
    uint32_t code = 0u;
    uint32_t minimum = 0u;
    for (size_t i = 0u; i < len; i++) {
        uint8_t b = bytes[i];
        if (need == 0u) {
            serve_streams_begin(b, &need, &code, &minimum, out);
        } else if (b < 128u || b > 191u) {
            need = 0u;
            code = 0u;
            minimum = 0u;
            serve_push_replacement(out);
            serve_streams_begin(b, &need, &code, &minimum, out);
        } else {
            code = code * 64u + (uint32_t)(b - 128u);
            need--;
            if (need == 0u) {
                if (code >= minimum && jev_text_is_scalar(code)) {
                    serve_push_utf8(out, code);
                } else {
                    serve_push_replacement(out);
                }
                code = 0u;
                minimum = 0u;
            }
        }
    }
    if (need != 0u) {
        serve_push_replacement(out);
    }
}

/* ---- Line framing ------------------------------------------------------- */

void jev_lines_init(jev_lines_t *l) {
    if (!l) return;
    l->items = NULL;
    l->len = 0u;
    l->cap = 0u;
}

void jev_lines_free(jev_lines_t *l) {
    if (!l) return;
    for (size_t i = 0u; i < l->len; i++) {
        free(l->items[i].data);
    }
    free(l->items);
    l->items = NULL;
    l->len = 0u;
    l->cap = 0u;
}

static void lines_push_joined_strip_cr(jev_lines_t *l,
                                       const uint8_t *prefix, size_t prefix_len,
                                       const uint8_t *tail, size_t tail_len) {
    size_t total = prefix_len + tail_len;
    if (total > 0u) {
        uint8_t last_byte = (tail_len > 0u) ? tail[tail_len - 1u] : prefix[prefix_len - 1u];
        if (last_byte == (uint8_t)'\r') {
            total--;
        }
    }
    uint8_t *buf = (uint8_t *)jev_xmalloc(total + 1u);
    size_t copied_prefix = (prefix_len <= total) ? prefix_len : total;
    if (copied_prefix > 0u && prefix) {
        memcpy(buf, prefix, copied_prefix);
    }
    size_t rem = total - copied_prefix;
    if (rem > 0u && tail) {
        memcpy(buf + copied_prefix, tail, rem);
    }
    buf[total] = 0u;

    if (l->len == l->cap) {
        size_t next = (l->cap > 0u) ? (l->cap * 2u) : 8u;
        l->items = (jev_bytes_t *)jev_xrealloc(l->items, next * sizeof(jev_bytes_t));
        l->cap = next;
    }
    l->items[l->len].data = buf;
    l->items[l->len].len = total;
    l->len++;
}

void jev_framer_init(jev_framer_t *f) {
    if (!f) return;
    jev_buf_init(&f->pending);
    f->size = 0u;
}

void jev_framer_free(jev_framer_t *f) {
    if (!f) return;
    jev_buf_free(&f->pending);
    f->size = 0u;
}

void jev_framer_frame(jev_framer_t *f, const uint8_t *bytes, size_t len, jev_lines_t *out_lines) {
    if (!f || !out_lines) return;
    size_t from = 0u;
    while (from < len) {
        const uint8_t *found = (const uint8_t *)memchr(bytes + from, '\n', len - from);
        if (!found) break;
        size_t nl = (size_t)(found - bytes);
        lines_push_joined_strip_cr(out_lines,
                                   (const uint8_t *)f->pending.data, f->pending.len,
                                   bytes + from, nl - from);
        jev_buf_clear(&f->pending);
        f->size = 0u;
        from = nl + 1u;
    }
    if (from < len) {
        jev_buf_append(&f->pending, bytes + from, len - from);
        f->size += len - from;
    }
}

bool jev_framer_overflowed(const jev_framer_t *f) {
    return f && f->size > JEV_SERVE_LINE_MAX;
}

void jev_framer_last(const jev_framer_t *f, jev_lines_t *out_lines) {
    if (!f || !out_lines || f->size == 0u) return;
    lines_push_joined_strip_cr(out_lines,
                               (const uint8_t *)f->pending.data, f->pending.len,
                               NULL, 0u);
}

/* ---- Session options & banner ------------------------------------------- */

bool jev_serve_deadline(bool has_raw, const char *raw, size_t len,
                        uint64_t *out_ms, jev_err_t *err) {
    uint32_t ms = 0u;
    if (has_raw && raw && jev_time_read_u32(raw, len, &ms)) {
        if (out_ms) *out_ms = (uint64_t)ms;
        return true;
    }
    jev_err_set(err, 2, "serve timeout must be 1..86400000 milliseconds");
    return false;
}

static bool serve_count(const char *raw, uint32_t *out, jev_err_t *err) {
    size_t len = raw ? strlen(raw) : 0u;
    if (!raw || !jev_time_read_u32(raw, len, out)) {
        jev_err_set(err, 2, SERVE_BUDGETS_ERROR);
        return false;
    }
    return true;
}

bool jev_serve_budget(const char *const *args, size_t argc,
                      uint32_t *out_calls, uint32_t *out_tokens, jev_err_t *err) {
    if (argc == 0u) {
        if (out_calls) *out_calls = 1u;
        if (out_tokens) *out_tokens = 100000u;
        return true;
    }
    if (argc == 1u) {
        uint32_t calls = 0u;
        if (!serve_count(args[0], &calls, err)) return false;
        if (out_calls) *out_calls = calls;
        if (out_tokens) *out_tokens = 100000u;
        return true;
    }
    if (argc == 2u) {
        uint32_t calls = 0u;
        uint32_t tokens = 0u;
        if (!serve_count(args[0], &calls, err)) return false;
        if (!serve_count(args[1], &tokens, err)) return false;
        if (out_calls) *out_calls = calls;
        if (out_tokens) *out_tokens = tokens;
        return true;
    }
    jev_err_set(err, 2, "usage: serve [--timeout-ms N] [max-evaluations [max-tokens]]");
    return false;
}

bool jev_serve_options(const char *const *args, size_t argc,
                       uint32_t *out_concurrency, uint32_t *out_calls, uint32_t *out_tokens,
                       jev_err_t *err) {
    uint32_t concurrency = JEV_SERVE_CONCURRENCY_DEFAULT;
    const char *const *rest = args;
    size_t rest_len = argc;
    if (argc >= 1u && args[0] && strcmp(args[0], "--decision-concurrency") == 0) {
        if (argc < 2u || !args[1]) {
            jev_err_set(err, 2, SERVE_CONCURRENCY_ERROR);
            return false;
        }
        if (!serve_decision_concurrency_checked(args[1], strlen(args[1]), &concurrency, err)) {
            return false;
        }
        rest = args + 2u;
        rest_len = argc - 2u;
    }
    uint32_t calls = 0u;
    uint32_t tokens = 0u;
    if (!jev_serve_budget(rest, rest_len, &calls, &tokens, err)) {
        return false;
    }
    if (out_concurrency) *out_concurrency = concurrency;
    if (out_calls) *out_calls = calls;
    if (out_tokens) *out_tokens = tokens;
    return true;
}

void jev_serve_banner_with_concurrency_into(jev_buf_t *out, jev_str_t version, jev_str_t platform,
                                            uint64_t timeout, uint32_t calls, uint32_t tokens,
                                            uint32_t decision_concurrency) {
    if (!out) return;
    jev_buf_append_c(out, "{\"ready\":{\"protocol\":");
    jev_buf_append_u64(out, JEV_SERVE_PROTOCOL);
    jev_buf_append_c(out, ",\"version\":");
    jev_print_quote_into(out, version.ptr, version.len);
    jev_buf_append_c(out, ",\"timeoutMs\":");
    jev_buf_append_u64(out, timeout);
    jev_buf_append_c(out, ",\"maxEvaluations\":");
    jev_buf_append_u64(out, calls);
    jev_buf_append_c(out, ",\"maxTokens\":");
    jev_buf_append_u64(out, tokens);
    if (decision_concurrency > JEV_SERVE_CONCURRENCY_DEFAULT) {
        jev_buf_append_c(out, ",\"decisionConcurrency\":");
        jev_buf_append_u64(out, decision_concurrency);
    }
    jev_buf_append_c(out, ",\"store\":");
    jev_buf_append_u64(out, JEV_SERVE_STORE_VERSION);
    jev_buf_append_c(out, ",\"platform\":");
    jev_print_quote_into(out, platform.ptr, platform.len);
    jev_buf_append_c(out, ",\"features\":");
    jev_serve_features_json_into(out);
    jev_buf_append_c(out, "}}");
}

void jev_serve_banner_into(jev_buf_t *out, jev_str_t version, jev_str_t platform,
                           uint64_t timeout, uint32_t calls, uint32_t tokens) {
    jev_serve_banner_with_concurrency_into(out, version, platform, timeout, calls, tokens,
                                           JEV_SERVE_CONCURRENCY_DEFAULT);
}

/* ---- Request parsing & validation --------------------------------------- */

void jev_serve_op_free(jev_serve_op_t *op) {
    if (!op) return;
    switch (op->kind) {
    case JEV_OP_EXEC:
        jev_strvec_free(&op->u.exec.argv);
        free(op->u.exec.input);
        free(op->u.exec.cwd);
        break;
    case JEV_OP_START:
        jev_strvec_free(&op->u.start.argv);
        free(op->u.start.label);
        free(op->u.start.cwd);
        break;
    case JEV_OP_SPAWN:
        jev_strvec_free(&op->u.spawn.argv);
        free(op->u.spawn.label);
        free(op->u.spawn.cwd);
        break;
    case JEV_OP_STATUS:
        free(op->u.status.job);
        break;
    case JEV_OP_EVENTS:
        free(op->u.events.job);
        break;
    case JEV_OP_WAIT:
        free(op->u.wait.job);
        break;
    case JEV_OP_STOP:
        free(op->u.stop.job);
        break;
    case JEV_OP_WATCH:
        free(op->u.watch.job);
        free(op->u.watch.literal);
        break;
    case JEV_OP_WRITE:
        free(op->u.write.job);
        free(op->u.write.text);
        break;
    case JEV_OP_CLOSE_INPUT:
        free(op->u.close_input.job);
        break;
    case JEV_OP_READ:
        free(op->u.read.job);
        free(op->u.read.stream);
        break;
    case JEV_OP_LIST:
    case JEV_OP_CAPABILITIES:
    case JEV_OP_DECISION_PROVIDERS:
        break;
    case JEV_OP_VALIDATE:
    case JEV_OP_RESOLVE_DECISION:
    case JEV_OP_VALIDATE_DECISION:
        jev_json_free(op->u.json_req.request);
        break;
    case JEV_OP_DECIDE:
        jev_json_free(op->u.decide.request);
        free(op->u.decide.credential);
        break;
    case JEV_OP_CANCEL:
        jev_json_free(op->u.cancel.target_id);
        break;
    case JEV_OP_JEV:
        jev_json_free(op->u.jev.request);
        free(op->u.jev.provider);
        free(op->u.jev.credential);
        break;
    }
    memset(op, 0, sizeof(*op));
    op->kind = JEV_OP_CAPABILITIES;
}

jev_json_t *jev_serve_id(const jev_json_t *value) {
    const jev_json_t *f = jev_json_field(value, "id");
    if (f && (f->kind == JEV_JSON_STR || f->kind == JEV_JSON_NUM)) {
        return jev_json_clone(f);
    }
    return jev_json_null();
}

static bool serve_id_valid(const jev_json_t *found, jev_err_t *err) {
    if (!found || found->kind == JEV_JSON_NUM) {
        return true;
    }
    if (found->kind == JEV_JSON_STR) {
        if (jev_text_cp_length(found->u.s.ptr, found->u.s.len) <= 128u) {
            return true;
        }
        jev_err_set(err, 22, "id must be at most 128 characters");
        return false;
    }
    jev_err_set(err, 2, "id must be a string or number");
    return false;
}

static const jev_json_t *serve_find(const jev_json_member_t *fields, size_t n, const char *key) {
    return jev_json_find_field(fields, n, key);
}

static const jev_json_t *serve_need(const jev_json_member_t *fields, size_t n,
                                    const char *key, jev_err_t *err) {
    const jev_json_t *v = serve_find(fields, n, key);
    if (!v) {
        jev_err_setf(err, 2, "missing field: %s", key);
        return NULL;
    }
    return v;
}

static bool serve_as_str(const jev_json_t *value, const char *key, jev_str_t *out, jev_err_t *err) {
    if (value && value->kind == JEV_JSON_STR) {
        *out = jev_str_make(value->u.s.ptr, value->u.s.len);
        return true;
    }
    jev_err_setf(err, 2, "%s must be a string", key);
    return false;
}

static bool serve_text_field(const jev_json_member_t *fields, size_t n,
                             const char *key, jev_str_t *out, jev_err_t *err) {
    const jev_json_t *v = serve_need(fields, n, key, err);
    if (!v) return false;
    return serve_as_str(v, key, out, err);
}

static bool serve_optional_text(const jev_json_t *found, const char *key,
                                char **out, size_t *out_len, jev_err_t *err) {
    if (!found) {
        *out = jev_xstrdup("");
        if (out_len) *out_len = 0u;
        return true;
    }
    jev_str_t s;
    if (!serve_as_str(found, key, &s, err)) return false;
    *out = jev_str_dup(s);
    if (out_len) *out_len = s.len;
    return true;
}

static bool serve_job_field(const jev_json_member_t *fields, size_t n,
                            char **out, jev_err_t *err) {
    jev_str_t raw;
    if (!serve_text_field(fields, n, "job", &raw, err)) return false;
    if (raw.len == 0u || raw.ptr[0] == '-') {
        jev_err_set(err, 2, "job must be an id returned by start");
        return false;
    }
    *out = jev_str_dup(raw);
    return true;
}

static bool serve_within(const jev_json_t *value, uint64_t max_val,
                         const char *message, uint64_t *out, jev_err_t *err) {
    if (value && value->kind == JEV_JSON_NUM) {
        jev_err_t tmp;
        jev_err_init(&tmp);
        uint64_t ms = 0u;
        bool ok = jev_time_parse(value->u.s.ptr, value->u.s.len, max_val, &ms, &tmp);
        jev_err_free(&tmp);
        if (ok) {
            *out = ms;
            return true;
        }
    }
    jev_err_set(err, 2, message);
    return false;
}

static bool serve_timeout_field(const jev_json_member_t *fields, size_t n, uint64_t max_val,
                                bool *has_out, uint64_t *out, jev_err_t *err) {
    const jev_json_t *v = serve_find(fields, n, "timeoutMs");
    if (!v) {
        *has_out = false;
        *out = 0u;
        return true;
    }
    jev_buf_t msg;
    jev_buf_init(&msg);
    jev_buf_append_c(&msg, "timeoutMs must be an integer from 1 to ");
    jev_buf_append_u64(&msg, max_val);
    bool ok = serve_within(v, max_val, jev_buf_cstr(&msg), out, err);
    jev_buf_free(&msg);
    *has_out = ok;
    return ok;
}

static bool serve_wait_ms_field(const jev_json_member_t *fields, size_t n,
                                bool *has_out, uint64_t *out, jev_err_t *err) {
    const jev_json_t *v = serve_find(fields, n, "waitMs");
    if (!v) {
        *has_out = false;
        *out = 0u;
        return true;
    }
    bool ok = serve_within(v, UINT64_C(300000),
                           "waitMs must be an integer from 1 to 300000", out, err);
    *has_out = ok;
    return ok;
}

static bool serve_label_field(const jev_json_t *found, char **out, jev_err_t *err) {
    if (!found) {
        *out = jev_xstrdup("");
        return true;
    }
    if (found->kind == JEV_JSON_STR) {
        return serve_label_checked(found->u.s.ptr, found->u.s.len, out, err);
    }
    jev_err_set(err, 2, "label must be a string");
    return false;
}

static bool serve_cwd_field(const jev_json_member_t *fields, size_t n,
                            char **out, jev_err_t *err) {
    const jev_json_t *v = serve_find(fields, n, "cwd");
    if (!v) {
        *out = jev_xstrdup("");
        return true;
    }
    if (v->kind == JEV_JSON_STR) {
        return serve_cwd_checked(v->u.s.ptr, v->u.s.len, out, err);
    }
    jev_err_set(err, 2, "cwd must be a string");
    return false;
}

static bool serve_choice(const jev_json_t *found, const char *fallback,
                         const char *const *choices, size_t choice_count,
                         const char *message, const char **out, jev_err_t *err) {
    if (!found) {
        *out = fallback;
        return true;
    }
    if (found->kind == JEV_JSON_STR) {
        jev_str_t s = jev_str_make(found->u.s.ptr, found->u.s.len);
        for (size_t i = 0u; i < choice_count; i++) {
            if (jev_str_eq_c(s, choices[i])) {
                *out = choices[i];
                return true;
            }
        }
    }
    jev_err_set(err, 2, message);
    return false;
}

static bool serve_cursor_field(const jev_json_member_t *fields, size_t n,
                               uint32_t *out, jev_err_t *err) {
    const jev_json_t *v = serve_find(fields, n, "after");
    if (!v) {
        *out = 0u;
        return true;
    }
    if (v->kind == JEV_JSON_NUM && jev_time_read_u32(v->u.s.ptr, v->u.s.len, out)) {
        return true;
    }
    jev_err_set(err, 2, "after must be an event sequence number");
    return false;
}

static bool serve_offset_field(const jev_json_t *found, uint64_t *out, jev_err_t *err) {
    if (!found) {
        *out = 0u;
        return true;
    }
    if (found->kind == JEV_JSON_NUM && jev_time_read_nat(found->u.s.ptr, found->u.s.len, out)) {
        return true;
    }
    jev_err_set(err, 2, "offset must be a byte offset (a non-negative integer)");
    return false;
}

static bool serve_max_field(const jev_json_t *found, uint64_t *out, jev_err_t *err) {
    if (!found) {
        *out = SERVE_SPOOL_READ_DEFAULT;
        return true;
    }
    return serve_within(found, SERVE_SPOOL_READ_MAX,
                        "max must be an integer from 1 to 4194304", out, err);
}

static bool serve_spool_bytes_field(const jev_json_t *found, uint64_t *out, jev_err_t *err) {
    static const char *const MSG = "spoolBytes must be an integer from 1048576 to 16777216";
    if (!found) {
        *out = SERVE_SPOOL_RING;
        return true;
    }
    uint64_t n = 0u;
    if (!serve_within(found, SERVE_SPOOL_RING_MAX, MSG, &n, err)) {
        return false;
    }
    if (n < SERVE_SPOOL_RING) {
        jev_err_set(err, 2, MSG);
        return false;
    }
    *out = n;
    return true;
}

static bool serve_optional_bool(const jev_json_t *found, const char *key,
                                bool *out, jev_err_t *err) {
    if (!found) {
        *out = false;
        return true;
    }
    if (found->kind == JEV_JSON_BOOL) {
        *out = found->u.b;
        return true;
    }
    jev_err_setf(err, 2, "%s must be a boolean", key);
    return false;
}

static bool serve_target_id_field(const jev_json_member_t *fields, size_t n,
                                  jev_json_t **out, jev_err_t *err) {
    const jev_json_t *v = serve_need(fields, n, "targetId", err);
    if (!v) return false;
    if (v->kind == JEV_JSON_NUM) {
        *out = jev_json_clone(v);
        return true;
    }
    if (v->kind == JEV_JSON_STR) {
        if (jev_text_cp_length(v->u.s.ptr, v->u.s.len) <= 128u) {
            *out = jev_json_clone(v);
            return true;
        }
        jev_err_set(err, 22, "targetId must be at most 128 characters");
        return false;
    }
    jev_err_set(err, 2, "targetId must be a string or number");
    return false;
}

static bool serve_write_text_field(const jev_json_member_t *fields, size_t n,
                                   char **out, size_t *out_len, jev_err_t *err) {
    jev_str_t raw;
    if (!serve_text_field(fields, n, "text", &raw, err)) return false;
    if (jev_text_cp_length(raw.ptr, raw.len) > SERVE_SPOOL_WRITE_MAX) {
        jev_err_set(err, 2, "text must be at most 1048576 characters");
        return false;
    }
    *out = jev_str_dup(raw);
    *out_len = raw.len;
    return true;
}

static bool serve_credential_field(const jev_json_t *found, char **out, jev_err_t *err) {
    if (!found) {
        *out = jev_xstrdup("");
        return true;
    }
    if (found->kind == JEV_JSON_STR && found->u.s.len > 0u) {
        *out = jev_xstrndup(found->u.s.ptr, found->u.s.len);
        return true;
    }
    jev_err_set(err, 2, "credential must be a non-empty string");
    return false;
}

static bool serve_argv_field(const jev_json_member_t *fields, size_t n,
                             jev_strvec_t *out, jev_err_t *err) {
    const jev_json_t *v = serve_need(fields, n, "argv", err);
    if (!v) return false;
    if (v->kind != JEV_JSON_ARR) {
        jev_err_set(err, 2, SERVE_ARGV_ERROR);
        return false;
    }
    jev_strvec_t list;
    jev_strvec_init(&list);
    for (size_t i = 0u; i < v->u.arr.len; i++) {
        jev_str_t entry;
        if (!serve_as_str(v->u.arr.items[i], "argv entries", &entry, err)) {
            jev_strvec_free(&list);
            return false;
        }
        jev_strvec_push_n(&list, entry.ptr, entry.len);
    }
    if (list.len == 0u || list.len > JEV_SERVE_ARGV_MAX) {
        jev_strvec_free(&list);
        jev_err_set(err, 2, SERVE_ARGV_ERROR);
        return false;
    }
    if (list.lens[0] == 0u) {
        jev_strvec_free(&list);
        jev_err_set(err, 2, "argv[0] must name a command");
        return false;
    }
    *out = list;
    return true;
}

static bool serve_allowed(const jev_json_member_t *fields, size_t n,
                          const char *const *keys, size_t key_count, jev_err_t *err) {
    for (size_t i = 0u; i < n; i++) {
        jev_str_t k = jev_str_make(fields[i].key, fields[i].key_len);
        if (jev_str_eq_c(k, "id") || jev_str_eq_c(k, "op")) {
            continue;
        }
        bool ok = false;
        for (size_t j = 0u; j < key_count; j++) {
            if (jev_str_eq_c(k, keys[j])) {
                ok = true;
                break;
            }
        }
        if (!ok) {
            jev_buf_t msg;
            jev_buf_init(&msg);
            jev_buf_append_c(&msg, "unknown request field: ");
            jev_buf_append(&msg, k.ptr, k.len);
            jev_err_set_take(err, 2, jev_buf_take(&msg, NULL));
            return false;
        }
    }
    return true;
}

static bool serve_is_wide(jev_str_t name) {
    return jev_str_eq_c(name, "decide")
        || jev_str_eq_c(name, "validateDecision")
        || jev_str_eq_c(name, "resolveDecision")
        || jev_str_eq_c(name, "write");
}

static bool serve_op_of(jev_str_t name, const jev_json_member_t *f, size_t n,
                        jev_serve_op_t *out, jev_err_t *err) {
    memset(out, 0, sizeof(*out));
    out->kind = JEV_OP_CAPABILITIES;

    if (jev_str_eq_c(name, "exec")) {
        static const char *const keys[] = { "argv", "stdin", "timeoutMs", "cwd" };
        if (!serve_allowed(f, n, keys, 4u, err)) return false;
        jev_strvec_t argv;
        jev_strvec_init(&argv);
        char *input = NULL;
        size_t input_len = 0u;
        bool has_timeout = false;
        uint64_t timeout = 0u;
        char *cwd = NULL;
        if (!serve_argv_field(f, n, &argv, err)
            || !serve_optional_text(serve_find(f, n, "stdin"), "stdin", &input, &input_len, err)
            || !serve_timeout_field(f, n, JEV_SERVE_MAX_TIMEOUT, &has_timeout, &timeout, err)
            || !serve_cwd_field(f, n, &cwd, err)) {
            jev_strvec_free(&argv);
            free(input);
            free(cwd);
            return false;
        }
        out->kind = JEV_OP_EXEC;
        out->u.exec.argv = argv;
        out->u.exec.input = input;
        out->u.exec.input_len = input_len;
        out->u.exec.timeout = timeout;
        out->u.exec.has_timeout = has_timeout;
        out->u.exec.cwd = cwd;
        return true;
    }

    if (jev_str_eq_c(name, "start")) {
        static const char *const keys[] = { "argv", "timeoutMs", "label", "cwd", "input" };
        static const char *const inputs[] = { "pipe", "null" };
        if (!serve_allowed(f, n, keys, 5u, err)) return false;
        jev_strvec_t argv;
        jev_strvec_init(&argv);
        bool has_timeout = false;
        uint64_t timeout = 0u;
        char *label = NULL;
        char *cwd = NULL;
        const char *input_mode = NULL;
        if (!serve_argv_field(f, n, &argv, err)
            || !serve_timeout_field(f, n, JEV_TIME_JOB_MAX, &has_timeout, &timeout, err)
            || !serve_label_field(serve_find(f, n, "label"), &label, err)
            || !serve_cwd_field(f, n, &cwd, err)
            || !serve_choice(serve_find(f, n, "input"), "null", inputs, 2u,
                             "input must be \"pipe\" or \"null\"", &input_mode, err)) {
            jev_strvec_free(&argv);
            free(label);
            free(cwd);
            return false;
        }
        out->kind = JEV_OP_START;
        out->u.start.argv = argv;
        out->u.start.timeout = timeout;
        out->u.start.has_timeout = has_timeout;
        out->u.start.label = label;
        out->u.start.cwd = cwd;
        out->u.start.pipe = (strcmp(input_mode, "pipe") == 0);
        return true;
    }

    if (jev_str_eq_c(name, "spawn")) {
        static const char *const keys[] = { "argv", "stdin", "timeoutMs", "label", "cwd", "spoolBytes" };
        static const char *const inputs[] = { "pipe", "null" };
        if (!serve_allowed(f, n, keys, 6u, err)) return false;
        jev_strvec_t argv;
        jev_strvec_init(&argv);
        const char *input_mode = NULL;
        bool has_timeout = false;
        uint64_t timeout = 0u;
        char *label = NULL;
        char *cwd = NULL;
        uint64_t spool_bytes = 0u;
        if (!serve_argv_field(f, n, &argv, err)
            || !serve_choice(serve_find(f, n, "stdin"), "pipe", inputs, 2u,
                             "stdin must be \"pipe\" or \"null\"", &input_mode, err)
            || !serve_timeout_field(f, n, JEV_TIME_JOB_MAX, &has_timeout, &timeout, err)
            || !serve_label_field(serve_find(f, n, "label"), &label, err)
            || !serve_cwd_field(f, n, &cwd, err)
            || !serve_spool_bytes_field(serve_find(f, n, "spoolBytes"), &spool_bytes, err)) {
            jev_strvec_free(&argv);
            free(label);
            free(cwd);
            return false;
        }
        out->kind = JEV_OP_SPAWN;
        out->u.spawn.argv = argv;
        out->u.spawn.pipe = (strcmp(input_mode, "pipe") == 0);
        out->u.spawn.timeout = timeout;
        out->u.spawn.has_timeout = has_timeout;
        out->u.spawn.label = label;
        out->u.spawn.cwd = cwd;
        out->u.spawn.spool_bytes = spool_bytes;
        return true;
    }

    if (jev_str_eq_c(name, "write")) {
        static const char *const keys[] = { "job", "text" };
        if (!serve_allowed(f, n, keys, 2u, err)) return false;
        char *job = NULL;
        char *text = NULL;
        size_t text_len = 0u;
        if (!serve_job_field(f, n, &job, err)
            || !serve_write_text_field(f, n, &text, &text_len, err)) {
            free(job);
            free(text);
            return false;
        }
        out->kind = JEV_OP_WRITE;
        out->u.write.job = job;
        out->u.write.text = text;
        out->u.write.text_len = text_len;
        return true;
    }

    if (jev_str_eq_c(name, "closeInput")) {
        static const char *const keys[] = { "job" };
        if (!serve_allowed(f, n, keys, 1u, err)) return false;
        char *job = NULL;
        if (!serve_job_field(f, n, &job, err)) return false;
        out->kind = JEV_OP_CLOSE_INPUT;
        out->u.close_input.job = job;
        return true;
    }

    if (jev_str_eq_c(name, "read")) {
        static const char *const keys[] = { "job", "stream", "offset", "max", "waitMs", "encoding" };
        static const char *const streams[] = { "stdout", "stderr" };
        static const char *const encodings[] = { "text", "base64" };
        if (!serve_allowed(f, n, keys, 6u, err)) return false;
        char *job = NULL;
        const char *stream = NULL;
        uint64_t offset = 0u;
        uint64_t max_bytes = 0u;
        bool has_wait = false;
        uint64_t wait_ms = 0u;
        const char *encoding = NULL;
        if (!serve_job_field(f, n, &job, err)
            || !serve_choice(serve_find(f, n, "stream"), "", streams, 2u,
                             "stream must be \"stdout\" or \"stderr\"", &stream, err)) {
            free(job);
            return false;
        }
        if (stream[0] == '\0') {
            free(job);
            jev_err_set(err, 2, "missing field: stream");
            return false;
        }
        if (!serve_offset_field(serve_find(f, n, "offset"), &offset, err)
            || !serve_max_field(serve_find(f, n, "max"), &max_bytes, err)
            || !serve_wait_ms_field(f, n, &has_wait, &wait_ms, err)
            || !serve_choice(serve_find(f, n, "encoding"), "text", encodings, 2u,
                             "encoding must be \"text\" or \"base64\"", &encoding, err)) {
            free(job);
            return false;
        }
        out->kind = JEV_OP_READ;
        out->u.read.job = job;
        out->u.read.stream = jev_xstrdup(stream);
        out->u.read.offset = offset;
        out->u.read.max = max_bytes;
        out->u.read.wait = wait_ms;
        out->u.read.has_wait = has_wait;
        out->u.read.base64 = (strcmp(encoding, "base64") == 0);
        return true;
    }

    if (jev_str_eq_c(name, "capabilities")) {
        if (!serve_allowed(f, n, NULL, 0u, err)) return false;
        out->kind = JEV_OP_CAPABILITIES;
        return true;
    }

    if (jev_str_eq_c(name, "status")) {
        static const char *const keys[] = { "job" };
        if (!serve_allowed(f, n, keys, 1u, err)) return false;
        char *job = NULL;
        if (!serve_job_field(f, n, &job, err)) return false;
        out->kind = JEV_OP_STATUS;
        out->u.status.job = job;
        return true;
    }

    if (jev_str_eq_c(name, "events")) {
        static const char *const keys[] = { "job", "after", "waitMs" };
        if (!serve_allowed(f, n, keys, 3u, err)) return false;
        char *job = NULL;
        uint32_t after = 0u;
        bool has_wait = false;
        uint64_t wait_ms = 0u;
        if (!serve_job_field(f, n, &job, err)
            || !serve_cursor_field(f, n, &after, err)
            || !serve_wait_ms_field(f, n, &has_wait, &wait_ms, err)) {
            free(job);
            return false;
        }
        out->kind = JEV_OP_EVENTS;
        out->u.events.job = job;
        out->u.events.after = after;
        out->u.events.wait = wait_ms;
        out->u.events.has_wait = has_wait;
        return true;
    }

    if (jev_str_eq_c(name, "wait")) {
        static const char *const keys[] = { "job", "timeoutMs" };
        if (!serve_allowed(f, n, keys, 2u, err)) return false;
        char *job = NULL;
        bool has_timeout = false;
        uint64_t timeout = 0u;
        if (!serve_job_field(f, n, &job, err)
            || !serve_timeout_field(f, n, JEV_SERVE_MAX_TIMEOUT, &has_timeout, &timeout, err)) {
            free(job);
            return false;
        }
        out->kind = JEV_OP_WAIT;
        out->u.wait.job = job;
        out->u.wait.timeout = timeout;
        out->u.wait.has_timeout = has_timeout;
        return true;
    }

    if (jev_str_eq_c(name, "stop")) {
        static const char *const keys[] = { "job" };
        if (!serve_allowed(f, n, keys, 1u, err)) return false;
        char *job = NULL;
        if (!serve_job_field(f, n, &job, err)) return false;
        out->kind = JEV_OP_STOP;
        out->u.stop.job = job;
        return true;
    }

    if (jev_str_eq_c(name, "watch")) {
        static const char *const keys[] = { "job", "literal", "timeoutMs" };
        if (!serve_allowed(f, n, keys, 3u, err)) return false;
        char *job = NULL;
        jev_str_t literal;
        bool has_timeout = false;
        uint64_t timeout = 0u;
        if (!serve_job_field(f, n, &job, err)
            || !serve_text_field(f, n, "literal", &literal, err)
            || !serve_timeout_field(f, n, UINT64_C(300000), &has_timeout, &timeout, err)) {
            free(job);
            return false;
        }
        out->kind = JEV_OP_WATCH;
        out->u.watch.job = job;
        out->u.watch.literal = jev_str_dup(literal);
        out->u.watch.literal_len = literal.len;
        out->u.watch.timeout = timeout;
        out->u.watch.has_timeout = has_timeout;
        return true;
    }

    if (jev_str_eq_c(name, "list")) {
        static const char *const keys[] = { "scope" };
        static const char *const scopes[] = { "store", "session" };
        if (!serve_allowed(f, n, keys, 1u, err)) return false;
        const char *scope = NULL;
        if (!serve_choice(serve_find(f, n, "scope"), "store", scopes, 2u,
                          "scope must be \"store\" or \"session\"", &scope, err)) {
            return false;
        }
        out->kind = JEV_OP_LIST;
        out->u.list.sessions = (strcmp(scope, "session") == 0);
        return true;
    }

    if (jev_str_eq_c(name, "validate")) {
        static const char *const keys[] = { "request" };
        if (!serve_allowed(f, n, keys, 1u, err)) return false;
        const jev_json_t *req = serve_need(f, n, "request", err);
        if (!req) return false;
        out->kind = JEV_OP_VALIDATE;
        out->u.json_req.request = jev_json_clone(req);
        return true;
    }

    if (jev_str_eq_c(name, "jev")) {
        static const char *const keys[] = { "request", "timeoutMs", "provider", "credential" };
        static const char *const providers[] = { "typesafe", "openrouter", "vercel", "subq" };
        if (!serve_allowed(f, n, keys, 4u, err)) return false;
        const jev_json_t *req = serve_need(f, n, "request", err);
        if (!req) return false;
        bool has_timeout = false;
        uint64_t timeout = 0u;
        const char *provider = NULL;
        char *credential = NULL;
        if (!serve_timeout_field(f, n, JEV_SERVE_MAX_TIMEOUT, &has_timeout, &timeout, err)
            || !serve_choice(serve_find(f, n, "provider"), "", providers, 4u,
                             "provider must be typesafe, openrouter, vercel or subq",
                             &provider, err)
            || !serve_credential_field(serve_find(f, n, "credential"), &credential, err)) {
            free(credential);
            return false;
        }
        out->kind = JEV_OP_JEV;
        out->u.jev.request = jev_json_clone(req);
        out->u.jev.timeout = timeout;
        out->u.jev.has_timeout = has_timeout;
        out->u.jev.provider = jev_xstrdup(provider);
        out->u.jev.credential = credential;
        return true;
    }

    if (jev_str_eq_c(name, "decide")) {
        static const char *const keys[] = { "request", "timeoutMs", "credential", "speculative" };
        if (!serve_allowed(f, n, keys, 4u, err)) return false;
        const jev_json_t *req = serve_need(f, n, "request", err);
        if (!req) return false;
        bool has_timeout = false;
        uint64_t timeout = 0u;
        char *credential = NULL;
        bool speculative = false;
        if (!serve_timeout_field(f, n, JEV_SERVE_MAX_TIMEOUT, &has_timeout, &timeout, err)
            || !serve_credential_field(serve_find(f, n, "credential"), &credential, err)
            || !serve_optional_bool(serve_find(f, n, "speculative"), "speculative",
                                    &speculative, err)) {
            free(credential);
            return false;
        }
        out->kind = JEV_OP_DECIDE;
        out->u.decide.request = jev_json_clone(req);
        out->u.decide.timeout = timeout;
        out->u.decide.has_timeout = has_timeout;
        out->u.decide.credential = credential;
        out->u.decide.speculative = speculative;
        return true;
    }

    if (jev_str_eq_c(name, "cancel")) {
        static const char *const keys[] = { "targetId" };
        if (!serve_allowed(f, n, keys, 1u, err)) return false;
        jev_json_t *target_id = NULL;
        if (!serve_target_id_field(f, n, &target_id, err)) return false;
        out->kind = JEV_OP_CANCEL;
        out->u.cancel.target_id = target_id;
        return true;
    }

    if (jev_str_eq_c(name, "validateDecision")) {
        static const char *const keys[] = { "request" };
        if (!serve_allowed(f, n, keys, 1u, err)) return false;
        const jev_json_t *req = serve_need(f, n, "request", err);
        if (!req) return false;
        out->kind = JEV_OP_VALIDATE_DECISION;
        out->u.json_req.request = jev_json_clone(req);
        return true;
    }

    if (jev_str_eq_c(name, "decisionProviders")) {
        if (!serve_allowed(f, n, NULL, 0u, err)) return false;
        out->kind = JEV_OP_DECISION_PROVIDERS;
        return true;
    }

    if (jev_str_eq_c(name, "resolveDecision")) {
        static const char *const keys[] = { "request" };
        if (!serve_allowed(f, n, keys, 1u, err)) return false;
        const jev_json_t *req = serve_need(f, n, "request", err);
        if (!req) return false;
        out->kind = JEV_OP_RESOLVE_DECISION;
        out->u.json_req.request = jev_json_clone(req);
        return true;
    }

    jev_err_set(err, 2, JEV_SERVE_UNKNOWN_OP);
    return false;
}

bool jev_serve_request(const jev_json_t *value, jev_serve_op_t *out, jev_err_t *err) {
    if (!value || value->kind != JEV_JSON_OBJ) {
        jev_err_set(err, 2, "request must be a JSON object");
        return false;
    }
    const jev_json_member_t *fields = value->u.obj.fields;
    size_t n = value->u.obj.len;
    if (!serve_id_valid(serve_find(fields, n, "id"), err)) {
        return false;
    }
    jev_str_t name;
    if (!serve_text_field(fields, n, "op", &name, err)) {
        return false;
    }
    if (serve_is_wide(name)) {
        if (!jev_codec_validate_with_limit(value, JEV_SERVE_LINE_MAX, err)) {
            return false;
        }
    } else {
        jev_buf_t enc;
        jev_buf_init(&enc);
        bool ok = jev_codec_encode(value, &enc, err);
        jev_buf_free(&enc);
        if (!ok) return false;
    }
    return serve_op_of(name, fields, n, out, err);
}

bool jev_serve_read_line(const uint8_t *bytes, size_t len, jev_json_t **out, jev_err_t *err) {
    jev_err_t tmp;
    jev_err_init(&tmp);
    if (!jev_codec_read_bytes_with_limit(bytes, len, JEV_SERVE_LINE_MAX, out, &tmp)) {
        jev_err_setf(err, tmp.code, "request line is not strict JSON: %s", jev_err_msg(&tmp));
        jev_err_free(&tmp);
        return false;
    }
    jev_err_free(&tmp);
    return true;
}

/* ---- CLI child plans ---------------------------------------------------- */

void jev_serve_call_free(jev_serve_call_t *c) {
    if (!c) return;
    jev_strvec_free(&c->argv);
    free(c->input);
    c->input = NULL;
    c->input_len = 0u;
    c->timeout = 0u;
    c->many = false;
}

void jev_serve_expired(jev_err_t *err) {
    jev_err_set(err, JEV_SERVE_EXPIRED_CODE, JEV_SERVE_EXPIRED_MSG);
}

uint64_t jev_serve_left(uint64_t remaining) {
    return (remaining > JEV_SERVE_GRACE) ? (remaining - JEV_SERVE_GRACE) : 0u;
}

uint64_t jev_serve_inner(bool has_requested, uint64_t requested,
                         uint64_t fallback, uint64_t remaining) {
    uint64_t target = has_requested ? requested : fallback;
    uint64_t cap = jev_serve_left(remaining);
    return (target < cap) ? target : cap;
}

bool jev_serve_timed(const jev_strvec_t *argv, const char *input, size_t input_len,
                     uint64_t ms, bool many, jev_serve_call_t *out, jev_err_t *err) {
    if (ms == 0u) {
        jev_serve_expired(err);
        return false;
    }
    if (out) {
        jev_strvec_clone(argv, &out->argv);
        out->input = jev_xstrndup(input ? input : "", input ? input_len : 0u);
        out->input_len = input ? input_len : 0u;
        out->timeout = ms + JEV_SERVE_GRACE;
        out->many = many;
        memset(out->_pad, 0, sizeof(out->_pad));
    }
    return true;
}

bool jev_serve_control(const jev_strvec_t *argv, uint64_t remaining, bool many,
                       jev_serve_call_t *out, jev_err_t *err) {
    if (remaining > JEV_SERVE_GRACE) {
        if (out) {
            jev_strvec_clone(argv, &out->argv);
            out->input = jev_xstrdup("");
            out->input_len = 0u;
            out->timeout = (remaining < JEV_SERVE_CONTROL_MAX) ? remaining : JEV_SERVE_CONTROL_MAX;
            out->many = many;
            memset(out->_pad, 0, sizeof(out->_pad));
        }
        return true;
    }
    jev_serve_expired(err);
    return false;
}

void jev_serve_cli_argv(const jev_strvec_t *self_argv, const jev_strvec_t *args,
                        jev_strvec_t *out) {
    jev_strvec_init(out);
    if (self_argv) {
        for (size_t i = 0u; i < self_argv->len; i++) {
            jev_strvec_push_n(out, self_argv->items[i], self_argv->lens[i]);
        }
    }
    jev_strvec_push(out, "--RTS");
    if (args) {
        for (size_t i = 0u; i < args->len; i++) {
            jev_strvec_push_n(out, args->items[i], args->lens[i]);
        }
    }
}

static void strvec_push_u64(jev_strvec_t *v, uint64_t val) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_buf_append_u64(&b, val);
    size_t len = 0u;
    char *s = jev_buf_take(&b, &len);
    jev_strvec_push_take(v, s, len);
}

bool jev_serve_plan(const jev_strvec_t *self_argv, const jev_serve_op_t *op,
                    jev_serve_defaults_t defaults, uint64_t remaining,
                    jev_serve_call_t *out, jev_err_t *err) {
    if (!op) {
        jev_err_set(err, 2, "this request runs in process");
        return false;
    }
    jev_strvec_t args;
    jev_strvec_init(&args);
    jev_strvec_t full;
    jev_strvec_init(&full);
    bool ok = false;

    switch (op->kind) {
    case JEV_OP_EXEC: {
        uint64_t ms = jev_serve_inner(op->u.exec.has_timeout, op->u.exec.timeout,
                                      JEV_SERVE_MAX_TIMEOUT, remaining);
        jev_strvec_push(&args, "exec");
        jev_strvec_push(&args, "--timeout-ms");
        strvec_push_u64(&args, ms);
        jev_strvec_push(&args, "--stdin");
        if (op->u.exec.cwd && op->u.exec.cwd[0] != '\0') {
            jev_strvec_push(&args, "--cwd");
            jev_strvec_push(&args, op->u.exec.cwd);
        }
        jev_strvec_push(&args, "--");
        for (size_t i = 0u; i < op->u.exec.argv.len; i++) {
            jev_strvec_push_n(&args, op->u.exec.argv.items[i], op->u.exec.argv.lens[i]);
        }
        jev_serve_cli_argv(self_argv, &args, &full);
        ok = jev_serve_timed(&full, op->u.exec.input, op->u.exec.input_len, ms, false, out, err);
        break;
    }
    case JEV_OP_START: {
        uint64_t lifetime = op->u.start.has_timeout ? op->u.start.timeout : defaults.work;
        jev_strvec_push(&args, "start");
        jev_strvec_push(&args, "--timeout-ms");
        strvec_push_u64(&args, lifetime);
        if (op->u.start.label && op->u.start.label[0] != '\0') {
            jev_strvec_push(&args, "--label");
            jev_strvec_push(&args, op->u.start.label);
        }
        if (op->u.start.cwd && op->u.start.cwd[0] != '\0') {
            jev_strvec_push(&args, "--cwd");
            jev_strvec_push(&args, op->u.start.cwd);
        }
        if (op->u.start.pipe) {
            jev_strvec_push(&args, "--input");
            jev_strvec_push(&args, "pipe");
        }
        jev_strvec_push(&args, "--");
        for (size_t i = 0u; i < op->u.start.argv.len; i++) {
            jev_strvec_push_n(&args, op->u.start.argv.items[i], op->u.start.argv.lens[i]);
        }
        jev_serve_cli_argv(self_argv, &args, &full);
        ok = jev_serve_control(&full, remaining, false, out, err);
        break;
    }
    case JEV_OP_STATUS:
        jev_strvec_push(&args, "status");
        jev_strvec_push(&args, op->u.status.job);
        jev_serve_cli_argv(self_argv, &args, &full);
        ok = jev_serve_control(&full, remaining, false, out, err);
        break;
    case JEV_OP_EVENTS:
        if (!op->u.events.has_wait) {
            jev_strvec_push(&args, "events");
            jev_strvec_push(&args, op->u.events.job);
            strvec_push_u64(&args, op->u.events.after);
            jev_serve_cli_argv(self_argv, &args, &full);
            ok = jev_serve_control(&full, remaining, true, out, err);
        } else {
            uint64_t cap = jev_serve_left(remaining);
            uint64_t ms = (op->u.events.wait < cap) ? op->u.events.wait : cap;
            jev_strvec_push(&args, "events");
            jev_strvec_push(&args, "--timeout-ms");
            strvec_push_u64(&args, ms);
            jev_strvec_push(&args, op->u.events.job);
            strvec_push_u64(&args, op->u.events.after);
            jev_serve_cli_argv(self_argv, &args, &full);
            ok = jev_serve_timed(&full, "", 0u, ms, true, out, err);
        }
        break;
    case JEV_OP_WAIT: {
        uint64_t ms = jev_serve_inner(op->u.wait.has_timeout, op->u.wait.timeout,
                                      defaults.wait, remaining);
        jev_strvec_push(&args, "wait");
        jev_strvec_push(&args, "--timeout-ms");
        strvec_push_u64(&args, ms);
        jev_strvec_push(&args, op->u.wait.job);
        jev_serve_cli_argv(self_argv, &args, &full);
        ok = jev_serve_timed(&full, "", 0u, ms, false, out, err);
        break;
    }
    case JEV_OP_STOP:
        jev_strvec_push(&args, "stop");
        jev_strvec_push(&args, op->u.stop.job);
        jev_serve_cli_argv(self_argv, &args, &full);
        ok = jev_serve_control(&full, remaining, false, out, err);
        break;
    case JEV_OP_WATCH: {
        uint64_t ms = jev_serve_inner(op->u.watch.has_timeout, op->u.watch.timeout,
                                      defaults.watch, remaining);
        jev_strvec_push(&args, "watch");
        jev_strvec_push(&args, "--timeout-ms");
        strvec_push_u64(&args, ms);
        jev_strvec_push(&args, op->u.watch.job);
        jev_strvec_push_n(&args, op->u.watch.literal, op->u.watch.literal_len);
        jev_serve_cli_argv(self_argv, &args, &full);
        ok = jev_serve_timed(&full, "", 0u, ms, true, out, err);
        break;
    }
    case JEV_OP_LIST:
        jev_strvec_push(&args, "list");
        jev_serve_cli_argv(self_argv, &args, &full);
        ok = jev_serve_control(&full, remaining, false, out, err);
        break;
    default:
        jev_err_set(err, 2, "this request runs in process");
        ok = false;
        break;
    }

    jev_strvec_free(&args);
    jev_strvec_free(&full);
    return ok;
}

/* ---- CLI child output & response formatting ----------------------------- */

void jev_serve_message_into(const uint8_t *stderr_bytes, size_t stderr_len, jev_buf_t *out) {
    if (!out) return;
    jev_buf_t decoded;
    jev_buf_init(&decoded);
    if (stderr_bytes && stderr_len > 0u) {
        serve_streams_text_into(stderr_bytes, stderr_len, &decoded);
    }
    jev_str_t trimmed = jev_text_trim(jev_buf_cstr(&decoded), decoded.len);
    if (trimmed.len == 0u) {
        jev_buf_append_c(out, "jev-fabric command failed");
    } else {
        size_t take = jev_text_cp_take_bytes(trimmed.ptr, trimmed.len, 1024u);
        jev_buf_append(out, trimmed.ptr, take);
    }
    jev_buf_free(&decoded);
}

bool jev_serve_output(int32_t code,
                      const uint8_t *stdout_bytes, size_t stdout_len,
                      const uint8_t *stderr_bytes, size_t stderr_len,
                      bool many, jev_buf_t *out, jev_err_t *err) {
    jev_framer_t f;
    jev_framer_init(&f);
    jev_lines_t lines;
    jev_lines_init(&lines);
    if (stdout_bytes && stdout_len > 0u) {
        jev_framer_frame(&f, stdout_bytes, stdout_len, &lines);
    }
    jev_framer_last(&f, &lines);
    jev_framer_free(&f);

    jev_json_t *arr = jev_json_arr();
    for (size_t i = 0u; i < lines.len; i++) {
        if (lines.items[i].len == 0u) continue;
        jev_json_t *item = NULL;
        if (!jev_codec_read_bytes(lines.items[i].data, lines.items[i].len, &item, err)) {
            jev_json_free(arr);
            jev_lines_free(&lines);
            return false;
        }
        jev_json_arr_push(arr, item);
    }
    jev_lines_free(&lines);

    if (many) {
        bool ok = jev_codec_encode(arr, out, err);
        jev_json_free(arr);
        return ok;
    }
    if (arr->u.arr.len > 0u) {
        bool ok = jev_codec_encode(arr->u.arr.items[0], out, err);
        jev_json_free(arr);
        return ok;
    }
    jev_json_free(arr);
    jev_buf_t msg;
    jev_buf_init(&msg);
    jev_serve_message_into(stderr_bytes, stderr_len, &msg);
    jev_err_set_take(err, (code == 0) ? 1 : code, jev_buf_take(&msg, NULL));
    return false;
}

bool jev_serve_outcome(bool started_ok, const jev_err_t *start_err,
                       int32_t code, uint32_t flags,
                       const uint8_t *stdout_bytes, size_t stdout_len,
                       const uint8_t *stderr_bytes, size_t stderr_len,
                       bool many, jev_buf_t *out, jev_err_t *err) {
    if (!started_ok) {
        int32_t c = (start_err && start_err->has_err) ? start_err->code : 1;
        jev_err_setf(err, c, "jev-fabric could not run the request: %s", jev_err_msg(start_err));
        return false;
    }
    if (flags == 0u) {
        return jev_serve_output(code, stdout_bytes, stdout_len, stderr_bytes, stderr_len,
                                many, out, err);
    }
    if ((flags & 1u) != 0u) {
        jev_serve_expired(err);
        return false;
    }
    jev_err_set(err, 1, "jev-fabric command output exceeded 1 MiB");
    return false;
}

bool jev_serve_relayed(int32_t code, const jev_strvec_t *lines,
                       bool has_error, const char *error_msg, size_t error_len,
                       bool many, jev_buf_t *out, jev_err_t *err) {
    jev_buf_t stdout_buf;
    jev_buf_init(&stdout_buf);
    if (lines) {
        for (size_t i = 0u; i < lines->len; i++) {
            jev_buf_append(&stdout_buf, lines->items[i], lines->lens[i]);
            jev_buf_push(&stdout_buf, '\n');
        }
    }
    jev_buf_t stderr_buf;
    jev_buf_init(&stderr_buf);
    if (has_error) {
        if (error_msg && error_len > 0u) {
            jev_buf_append(&stderr_buf, error_msg, error_len);
        }
        jev_buf_push(&stderr_buf, '\n');
    }
    if (stdout_buf.len > JEV_SERVE_CAPTURE_MAX || stderr_buf.len > JEV_SERVE_CAPTURE_MAX) {
        jev_buf_free(&stdout_buf);
        jev_buf_free(&stderr_buf);
        jev_err_set(err, 1, "jev-fabric command output exceeded 1 MiB");
        return false;
    }
    bool ok = jev_serve_output(code,
                               (const uint8_t *)stdout_buf.data, stdout_buf.len,
                               (const uint8_t *)stderr_buf.data, stderr_buf.len,
                               many, out, err);
    jev_buf_free(&stdout_buf);
    jev_buf_free(&stderr_buf);
    return ok;
}

bool jev_serve_validated(const jev_json_t *req, jev_buf_t *out, jev_err_t *err) {
    if (!jev_wire_validate_request(req, err)) {
        return false;
    }
    return jev_codec_encode(req, out, err);
}

bool jev_serve_validated_decision_with(const jev_json_t *req,
                                       jev_decision_validate_fn validate_fn,
                                       jev_buf_t *out, jev_err_t *err) {
    if (!validate_fn) {
        jev_err_set(err, 2, "decision validator unavailable");
        return false;
    }
    jev_json_t *checked = NULL;
    if (!validate_fn(req, &checked, err)) {
        jev_json_free(checked);
        return false;
    }
    bool ok = jev_codec_encode_with_limit(checked, JEV_SERVE_LINE_MAX, out, err);
    jev_json_free(checked);
    return ok;
}

void jev_serve_encoded_id_into(const jev_json_t *value, jev_buf_t *out) {
    if (!out) return;
    jev_buf_t tmp;
    jev_buf_init(&tmp);
    jev_err_t err;
    jev_err_init(&err);
    if (value && jev_codec_encode(value, &tmp, &err)) {
        jev_buf_append(out, tmp.data, tmp.len);
    } else {
        jev_buf_append_c(out, "null");
    }
    jev_err_free(&err);
    jev_buf_free(&tmp);
}

void jev_serve_respond_into(const jev_json_t *id, bool ok,
                            const char *result_json, size_t result_len,
                            const jev_err_t *err_info, jev_buf_t *out) {
    if (!out) return;
    jev_buf_append_c(out, "{\"id\":");
    jev_serve_encoded_id_into(id, out);
    if (ok) {
        jev_buf_append_c(out, ",\"ok\":true,\"result\":");
        if (result_json && result_len > 0u) {
            jev_buf_append(out, result_json, result_len);
        }
        jev_buf_push(out, '}');
    } else {
        int32_t code = err_info ? err_info->code : 1;
        const char *msg = jev_err_msg(err_info);
        jev_buf_append_c(out, ",\"ok\":false,\"error\":{\"code\":");
        jev_buf_append_i64(out, (int64_t)code);
        jev_buf_append_c(out, ",\"message\":");
        jev_print_quote_into(out, msg, strlen(msg));
        jev_buf_append_c(out, "}}");
    }
}

/* ---- Session child helpers ---------------------------------------------- */

bool jev_serve_session_dir(const char *job, size_t len, jev_str_t *out) {
    if (!job || len < 2u || job[0] != 's' || job[1] != '-') {
        return false;
    }
    if (out) *out = jev_str_make(job + 2u, len - 2u);
    return true;
}

uint64_t jev_serve_child_lifetime(bool has_requested, uint64_t requested, uint64_t left_ms) {
    uint64_t v = has_requested ? requested : left_ms;
    return (v < left_ms) ? v : left_ms;
}

uint64_t jev_serve_worker_timeout(uint64_t lifetime) {
    uint64_t sum = (lifetime > UINT64_MAX - JEV_SERVE_WORKER_GRACE)
        ? UINT64_MAX
        : (lifetime + JEV_SERVE_WORKER_GRACE);
    return (sum < JEV_TIME_JOB_MAX) ? sum : JEV_TIME_JOB_MAX;
}

const char *jev_serve_job_of(const jev_serve_op_t *op) {
    if (!op) return NULL;
    switch (op->kind) {
    case JEV_OP_STATUS:      return op->u.status.job;
    case JEV_OP_EVENTS:      return op->u.events.job;
    case JEV_OP_WAIT:        return op->u.wait.job;
    case JEV_OP_STOP:        return op->u.stop.job;
    case JEV_OP_WATCH:       return op->u.watch.job;
    case JEV_OP_WRITE:       return op->u.write.job;
    case JEV_OP_CLOSE_INPUT: return op->u.close_input.job;
    case JEV_OP_READ:        return op->u.read.job;
    default:                 return NULL;
    }
}

const char *jev_serve_session_target(const jev_serve_op_t *op) {
    const char *j = jev_serve_job_of(op);
    if (j && j[0] == 's' && j[1] == '-') {
        return j;
    }
    return NULL;
}

void jev_serve_retarget(jev_serve_op_t *op, const char *dir, size_t dir_len) {
    if (!op) return;
    const char *d = dir ? dir : "";
    size_t n = dir ? dir_len : 0u;
    switch (op->kind) {
    case JEV_OP_STATUS: {
        char *copy = jev_xstrndup(d, n);
        free(op->u.status.job);
        op->u.status.job = copy;
        break;
    }
    case JEV_OP_EVENTS: {
        char *copy = jev_xstrndup(d, n);
        free(op->u.events.job);
        op->u.events.job = copy;
        break;
    }
    case JEV_OP_WAIT: {
        char *copy = jev_xstrndup(d, n);
        free(op->u.wait.job);
        op->u.wait.job = copy;
        break;
    }
    case JEV_OP_WATCH: {
        char *copy = jev_xstrndup(d, n);
        free(op->u.watch.job);
        op->u.watch.job = copy;
        break;
    }
    default:
        break;
    }
}

/* ---- Hub bookkeeping ---------------------------------------------------- */

void jev_hub_init(jev_hub_t *h) {
    if (!h) return;
    memset(h, 0, sizeof(*h));
}

void jev_hub_free(jev_hub_t *h) {
    if (!h) return;
    for (size_t i = 0u; i < h->children_len; i++) {
        free(h->children[i].dir);
    }
    free(h->children);
    free(h->ending.message);
    memset(h, 0, sizeof(*h));
}

const jev_hub_child_t *jev_hub_get(const jev_hub_t *h, const char *dir) {
    if (!h || !dir) return NULL;
    for (size_t i = 0u; i < h->children_len; i++) {
        if (strcmp(h->children[i].dir, dir) == 0) {
            return &h->children[i].child;
        }
    }
    return NULL;
}

jev_hub_child_t *jev_hub_get_mut(jev_hub_t *h, const char *dir) {
    if (!h || !dir) return NULL;
    for (size_t i = 0u; i < h->children_len; i++) {
        if (strcmp(h->children[i].dir, dir) == 0) {
            return &h->children[i].child;
        }
    }
    return NULL;
}

bool jev_hub_serving(const jev_hub_t *h) {
    return h && !h->ending.set;
}

const char *jev_hub_accept(jev_hub_t *h) {
    if (!jev_hub_serving(h)) {
        return "serve: a request accepted after the session began to end";
    }
    h->open++;
    h->accepted++;
    return NULL;
}

const char *jev_hub_answer(jev_hub_t *h) {
    if (!h || h->open == 0u) {
        return "serve: an answer without an open request";
    }
    h->open--;
    h->answered++;
    return NULL;
}

size_t jev_hub_running(const jev_hub_t *h) {
    if (!h) return 0u;
    size_t count = 0u;
    for (size_t i = 0u; i < h->children_len; i++) {
        const jev_hub_child_t *c = &h->children[i].child;
        if (c->live && !c->finished) {
            count++;
        }
    }
    return count;
}

bool jev_hub_room(const jev_hub_t *h) {
    return jev_hub_running(h) < JEV_SERVE_CHILDREN_MAX;
}

const char *jev_hub_starting(jev_hub_t *h, const char *dir) {
    if (!jev_hub_room(h)) {
        return "serve: a session child started past the bound";
    }
    if (!jev_hub_serving(h)) {
        return "serve: a session child started after the session began to end";
    }
    jev_hub_child_t child = {
        .pending = 0u,
        .group = JEV_GROUP_NONE,
        .live = true,
        .finished = false,
        .ready = false,
        ._pad = {0},
    };
    jev_hub_child_t *existing = jev_hub_get_mut(h, dir);
    if (existing) {
        *existing = child;
        return NULL;
    }
    if (h->children_len == h->children_cap) {
        size_t next = (h->children_cap > 0u) ? (h->children_cap * 2u) : 8u;
        h->children = (jev_hub_entry_t *)jev_xrealloc(h->children, next * sizeof(jev_hub_entry_t));
        h->children_cap = next;
    }
    h->children[h->children_len].dir = jev_xstrdup(dir ? dir : "");
    h->children[h->children_len].child = child;
    h->children_len++;
    return NULL;
}

void jev_hub_ready(jev_hub_t *h, const char *dir) {
    jev_hub_child_t *c = jev_hub_get_mut(h, dir);
    if (c) c->ready = true;
}

void jev_hub_finished(jev_hub_t *h, const char *dir) {
    jev_hub_child_t *c = jev_hub_get_mut(h, dir);
    if (c) c->finished = true;
}

const char *jev_hub_spawned(jev_hub_t *h, const char *dir) {
    jev_hub_child_t *c = jev_hub_get_mut(h, dir);
    if (!c || !c->live || c->group != JEV_GROUP_NONE) {
        return "serve: a session child started twice, or after its supervision ended";
    }
    c->group = JEV_GROUP_LISTED;
    return NULL;
}

const char *jev_hub_reaped(jev_hub_t *h, const char *dir) {
    jev_hub_child_t *c = jev_hub_get_mut(h, dir);
    if (!c || c->group != JEV_GROUP_LISTED) {
        return "serve: a session child reaped twice, or never started";
    }
    c->group = JEV_GROUP_REAPED;
    return NULL;
}

void jev_hub_listed(const jev_hub_t *h, jev_strvec_t *out) {
    if (!h || !out) return;
    for (size_t i = 0u; i < h->children_len; i++) {
        if (h->children[i].child.group == JEV_GROUP_LISTED) {
            jev_strvec_push(out, h->children[i].dir);
        }
    }
}

const char *jev_hub_exited(jev_hub_t *h, const char *dir) {
    jev_hub_child_t *c = jev_hub_get_mut(h, dir);
    if (c) {
        if (c->group == JEV_GROUP_LISTED) {
            return "serve: a session child left supervision with its group unreaped";
        }
        c->live = false;
        c->finished = true;
    }
    return NULL;
}

const jev_hub_child_t *jev_hub_addressed(const jev_hub_t *h, const char *dir) {
    const jev_hub_child_t *c = jev_hub_get(h, dir);
    return (c && c->ready) ? c : NULL;
}

bool jev_hub_queue(jev_hub_t *h, const char *dir) {
    jev_hub_child_t *c = jev_hub_get_mut(h, dir);
    if (!c || c->pending >= JEV_SERVE_PENDING_MAX) {
        return false;
    }
    c->pending++;
    return true;
}

void jev_hub_fed(jev_hub_t *h, const char *dir) {
    jev_hub_child_t *c = jev_hub_get_mut(h, dir);
    if (c && c->pending > 0u) {
        c->pending--;
    }
}

bool jev_hub_end(jev_hub_t *h, int32_t code, const char *message) {
    if (!h || h->ending.set) {
        return false;
    }
    h->ending.code = code;
    h->ending.message = jev_xstrdup(message ? message : "");
    h->ending.set = true;
    return true;
}

void jev_hub_dirs(const jev_hub_t *h, jev_strvec_t *out) {
    if (!h || !out) return;
    for (size_t i = 0u; i < h->children_len; i++) {
        jev_strvec_push(out, h->children[i].dir);
    }
}

void jev_hub_started(const jev_hub_t *h, jev_strvec_t *out) {
    if (!h || !out) return;
    for (size_t i = 0u; i < h->children_len; i++) {
        if (h->children[i].child.ready) {
            jev_strvec_push(out, h->children[i].dir);
        }
    }
}

bool jev_hub_settled(const jev_hub_t *h) {
    if (!h) return true;
    for (size_t i = 0u; i < h->children_len; i++) {
        const jev_hub_child_t *c = &h->children[i].child;
        if (c->live || c->pending != 0u) {
            return false;
        }
    }
    return true;
}

bool jev_hub_drained(const jev_hub_t *h) {
    return h && h->ending.set && h->open == 0u && jev_hub_settled(h);
}

bool jev_hub_conclude(jev_hub_t *h) {
    if (!jev_hub_drained(h)) {
        return false;
    }
    h->concluded = true;
    return true;
}

/* ---- Per-child stdin feeder --------------------------------------------- */

void jev_feeder_effects_init(jev_feeder_effects_t *e) {
    if (!e) return;
    e->items = NULL;
    e->len = 0u;
    e->cap = 0u;
}

void jev_feeder_effects_free(jev_feeder_effects_t *e) {
    if (!e) return;
    for (size_t i = 0u; i < e->len; i++) {
        free(e->items[i].text);
        jev_err_free(&e->items[i].error);
    }
    free(e->items);
    e->items = NULL;
    e->len = 0u;
    e->cap = 0u;
}

static void feeder_effects_push(jev_feeder_effects_t *out, jev_feeder_effect_t eff) {
    if (!out) {
        free(eff.text);
        jev_err_free(&eff.error);
        return;
    }
    if (out->len == out->cap) {
        size_t next = (out->cap > 0u) ? (out->cap * 2u) : 4u;
        out->items = (jev_feeder_effect_t *)jev_xrealloc(out->items, next * sizeof(jev_feeder_effect_t));
        out->cap = next;
    }
    out->items[out->len++] = eff;
}

static void feeder_push_close(jev_feeder_effects_t *out) {
    jev_feeder_effect_t eff;
    memset(&eff, 0, sizeof(eff));
    jev_err_init(&eff.error);
    eff.kind = JEV_FEEDER_EFFECT_CLOSE;
    feeder_effects_push(out, eff);
}

static void feeder_push_respond(jev_feeder_effects_t *out, void *id,
                                bool has_err, int32_t code, const char *msg,
                                bool closed, size_t bytes) {
    jev_feeder_effect_t eff;
    memset(&eff, 0, sizeof(eff));
    jev_err_init(&eff.error);
    eff.id = id;
    eff.bytes = bytes;
    eff.kind = JEV_FEEDER_EFFECT_RESPOND;
    eff.closed = closed;
    if (has_err) {
        jev_err_set(&eff.error, code, msg);
    }
    feeder_effects_push(out, eff);
}

static void feeder_push_write(jev_feeder_effects_t *out, void *id, char *owned_text, size_t len) {
    jev_feeder_effect_t eff;
    memset(&eff, 0, sizeof(eff));
    jev_err_init(&eff.error);
    eff.id = id;
    eff.text = owned_text;
    eff.text_len = len;
    eff.kind = JEV_FEEDER_EFFECT_WRITE;
    feeder_effects_push(out, eff);
}

static void feeder_apply(jev_feeder_t *f, jev_feeder_item_t item, jev_feeder_effects_t *out) {
    if (item.kind == JEV_FEEDER_ITEM_WRITE) {
        if (!f->input_open) {
            free(item.text);
            feeder_push_respond(out, item.id, true, 1, JEV_SERVE_CLOSED_MSG, false, 0u);
            return;
        }
        f->busy = true;
        feeder_push_write(out, item.id, item.text, item.text_len);
    } else {
        free(item.text);
        if (f->input_open) {
            feeder_push_close(out);
        }
        f->input_open = false;
        feeder_push_respond(out, item.id, false, 0, NULL, true, 0u);
    }
}

static void feeder_drain(jev_feeder_t *f, jev_feeder_effects_t *out) {
    while (!f->busy && f->queue_len > 0u) {
        jev_feeder_item_t item = f->queue[0];
        if (f->queue_len > 1u) {
            memmove(f->queue, f->queue + 1u, (f->queue_len - 1u) * sizeof(jev_feeder_item_t));
        }
        f->queue_len--;
        feeder_apply(f, item, out);
    }
    if (f->ending && !f->busy && f->queue_len == 0u && !f->released) {
        if (f->input_open) {
            feeder_push_close(out);
        }
        f->input_open = false;
        f->released = true;
    }
}

static void feeder_enqueue(jev_feeder_t *f, jev_feeder_item_t item) {
    if (f->queue_len == f->queue_cap) {
        size_t next = (f->queue_cap > 0u) ? (f->queue_cap * 2u) : 8u;
        f->queue = (jev_feeder_item_t *)jev_xrealloc(f->queue, next * sizeof(jev_feeder_item_t));
        f->queue_cap = next;
    }
    f->queue[f->queue_len++] = item;
}

void jev_feeder_init(jev_feeder_t *f, bool pipe) {
    if (!f) return;
    memset(f, 0, sizeof(*f));
    f->input_open = pipe;
}

void jev_feeder_free(jev_feeder_t *f) {
    if (!f) return;
    for (size_t i = 0u; i < f->queue_len; i++) {
        free(f->queue[i].text);
    }
    free(f->queue);
    memset(f, 0, sizeof(*f));
}

void jev_feeder_arrive_write(jev_feeder_t *f, void *id, const char *text, size_t text_len,
                             jev_feeder_effects_t *out) {
    if (!f) return;
    jev_feeder_item_t item = {
        .id = id,
        .text = jev_xstrndup(text ? text : "", text ? text_len : 0u),
        .text_len = text ? text_len : 0u,
        .kind = JEV_FEEDER_ITEM_WRITE,
        ._pad = {0},
    };
    feeder_enqueue(f, item);
    feeder_drain(f, out);
}

void jev_feeder_arrive_close(jev_feeder_t *f, void *id, jev_feeder_effects_t *out) {
    if (!f) return;
    jev_feeder_item_t item = {
        .id = id,
        .text = NULL,
        .text_len = 0u,
        .kind = JEV_FEEDER_ITEM_CLOSE,
        ._pad = {0},
    };
    feeder_enqueue(f, item);
    feeder_drain(f, out);
}

void jev_feeder_wrote(jev_feeder_t *f, void *id, bool ok, size_t bytes,
                      jev_feeder_effects_t *out) {
    if (!f) return;
    f->busy = false;
    feeder_push_respond(out, id, !ok, 1, ok ? NULL : JEV_SERVE_GONE_MSG, false, bytes);
    feeder_drain(f, out);
}

void jev_feeder_end(jev_feeder_t *f, jev_feeder_effects_t *out) {
    if (!f) return;
    f->ending = true;
    feeder_drain(f, out);
}
