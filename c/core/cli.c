#include "jev_cli_core.h"
#include "jev_codec.h"
#include "jev_jobs_core.h"
#include "jev_print.h"
#include "jev_text.h"
#include "jev_time_core.h"

#include <stdlib.h>
#include <string.h>

const char *const JEV_CLI_FEATURES[JEV_CLI_FEATURE_COUNT] = {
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

const char *const JEV_CLI_USAGE =
    "jev-fabric native (C23/FTLC)\n"
    "usage: jev-fabric -- <command>\n"
    "  exec [--timeout-ms N] [--stdin] [--cwd DIR] [--] <command> [args...]\n"
    "  validate <request.json>\n"
    "  jev [--timeout-ms N] <request.json> [max-tokens]\n"
    "  decide [--timeout-ms N] [target flags] <request.json> [max-tokens]\n"
    "  validate-decision <request.json>\n"
    "  resolve-decision [target flags] <request.json> (offline preflight)\n"
    "  target flags: --provider --model --profile --api --endpoint (each takes a value)\n"
    "  decision-providers (registered endpoints and capabilities, without credentials)\n"
    "  start [--timeout-ms N] [--label TEXT] [--cwd DIR] [--] <command> [args...]\n"
    "  status <id> | list | events [--timeout-ms N] <id> [after-sequence]\n"
    "  follow [--timeout-ms N] <id> [after-sequence] (live JSONL events)\n"
    "  watch [--timeout-ms N] <id> <literal>\n"
    "  wait [--timeout-ms N] <id> | stop <id>\n"
    "  serve [--timeout-ms N] [--decision-concurrency N] [max-evaluations [max-tokens]] (JSONL session on stdin/stdout)\n"
    "  capabilities (version, protocol, store format, platform and features, as JSON)\n"
    "  update (reinstall the latest release via curl | sh)\n"
    "Defaults: work 1h, Jev 30s, wait 30s, follow 30s, watch 5s; start and serve allow up to 24h.\n"
    "Timers are ceilings, not delays.\n"
    "Configure JEV_FABRIC_TIMEOUT_MS, JEV_FABRIC_JEV_TIMEOUT_MS, JEV_FABRIC_WAIT_MS, JEV_FABRIC_WATCH_MS.\n"
    "Legacy positional milliseconds remain supported. Prefix options stop at the command/file; -- escapes numeric command names.\n"
    "Native trusted code, not a sandbox. Shell interpretation is explicit.\n"
    "Jev uses provider environment credentials or JEV_CREDENTIAL_COMMAND, HTTPS (JEV_FABRIC_HTTP=exec: one curl per request), and no automatic retries.";

static const char *const TIMED_COMMANDS[] = {
    "exec", "start", "jev", "decide", "wait", "watch", "follow", "events", "serve",
};

void jev_cli_launch_init(jev_cli_launch_t *l) {
    memset(l, 0, sizeof(*l));
}

void jev_cli_launch_free(jev_cli_launch_t *l) {
    if (!l) return;
    free(l->label);
    free(l->cwd);
    memset(l, 0, sizeof(*l));
}

void jev_cli_plan_init(jev_cli_plan_t *p) {
    memset(p, 0, sizeof(*p));
    jev_strvec_init(&p->args);
    jev_cli_launch_init(&p->launch);
    p->kind = JEV_CLI_PLAN_PASS;
}

void jev_cli_plan_free(jev_cli_plan_t *p) {
    if (!p) return;
    free(p->command);
    jev_strvec_free(&p->args);
    jev_cli_launch_free(&p->launch);
    memset(p, 0, sizeof(*p));
}

void jev_cli_platform_of_into(jev_buf_t *out, const char *os, size_t os_len,
                              const char *arch, size_t arch_len) {
    jev_str_t ov = jev_str_make(os ? os : "", os ? os_len : 0u);
    jev_str_t av = jev_str_make(arch ? arch : "", arch ? arch_len : 0u);

    const char *o = "unknown";
    if (jev_str_eq_c(ov, "macos") || jev_str_eq_c(ov, "darwin")) {
        o = "darwin";
    } else if (jev_str_eq_c(ov, "linux")) {
        o = "linux";
    } else if (jev_str_eq_c(ov, "windows") || jev_str_eq_c(ov, "win32")) {
        o = "win32";
    }

    const char *c = "unknown";
    if (jev_str_eq_c(av, "aarch64") || jev_str_eq_c(av, "arm64")) {
        c = "arm64";
    } else if (jev_str_eq_c(av, "x86_64") || jev_str_eq_c(av, "x64")) {
        c = "x64";
    }

    jev_buf_append_c(out, o);
    jev_buf_push(out, '-');
    jev_buf_append_c(out, c);
}

char *jev_cli_platform_of(const char *os, size_t os_len,
                          const char *arch, size_t arch_len, size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_cli_platform_of_into(&b, os, os_len, arch, arch_len);
    return jev_buf_take(&b, out_len);
}

void jev_cli_version_line_into(jev_buf_t *out, const char *runtime, size_t runtime_len,
                               const char *platform, size_t platform_len) {
    jev_buf_append_c(out, JEV_CLI_VERSION);
    jev_buf_append_c(out, " (");
    if (runtime && runtime_len > 0u) jev_buf_append(out, runtime, runtime_len);
    jev_buf_append_c(out, "; ");
    if (platform && platform_len > 0u) jev_buf_append(out, platform, platform_len);
    jev_buf_push(out, ')');
}

char *jev_cli_version_line(const char *runtime, size_t runtime_len,
                           const char *platform, size_t platform_len, size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_cli_version_line_into(&b, runtime, runtime_len, platform, platform_len);
    return jev_buf_take(&b, out_len);
}

void jev_cli_features_json_into(jev_buf_t *out) {
    jev_buf_push(out, '[');
    for (size_t i = 0u; i < JEV_CLI_FEATURE_COUNT; i++) {
        if (i > 0u) jev_buf_push(out, ',');
        const char *f = JEV_CLI_FEATURES[i];
        jev_print_quote_into(out, f, strlen(f));
    }
    jev_buf_push(out, ']');
}

char *jev_cli_features_json(size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_cli_features_json_into(&b);
    return jev_buf_take(&b, out_len);
}

void jev_cli_capability_fields_into(jev_buf_t *out, const char *version, size_t version_len,
                                    const char *platform, size_t platform_len) {
    jev_buf_append_c(out, "\"version\":");
    jev_print_quote_into(out, version ? version : "", version ? version_len : 0u);
    jev_buf_append_c(out, ",\"protocol\":");
    jev_buf_append_u64(out, (uint64_t)JEV_CLI_PROTOCOL);
    jev_buf_append_c(out, ",\"store\":");
    jev_buf_append_u64(out, (uint64_t)JEV_CLI_STORE);
    jev_buf_append_c(out, ",\"platform\":");
    jev_print_quote_into(out, platform ? platform : "", platform ? platform_len : 0u);
    jev_buf_append_c(out, ",\"features\":");
    jev_cli_features_json_into(out);
}

void jev_cli_capabilities_into(jev_buf_t *out, const char *version, size_t version_len,
                               const char *platform, size_t platform_len) {
    jev_buf_push(out, '{');
    jev_cli_capability_fields_into(out, version, version_len, platform, platform_len);
    jev_buf_push(out, '}');
}

char *jev_cli_capabilities(const char *version, size_t version_len,
                           const char *platform, size_t platform_len, size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_cli_capabilities_into(&b, version, version_len, platform, platform_len);
    return jev_buf_take(&b, out_len);
}

uint64_t jev_cli_max_timeout(const char *command, size_t len) {
    jev_str_t c = jev_str_make(command ? command : "", command ? len : 0u);
    if (jev_str_eq_c(c, "watch") || jev_str_eq_c(c, "events")) {
        return UINT64_C(300000);
    }
    if (jev_str_eq_c(c, "start") || jev_str_eq_c(c, "serve")) {
        return JEV_TIME_JOB_MAX;
    }
    return UINT64_C(3600000);
}

bool jev_cli_is_absolute_cwd(const char *path, size_t len) {
    if (!path || len == 0u) return false;
    if (path[0] == '/') return true;
#if defined(_WIN32)
    if (len >= 3u) {
        char c0 = path[0];
        bool alpha = (c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z');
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

bool jev_cli_cwd_checked(const char *path, size_t len,
                         char **out, size_t *out_len, jev_err_t *err) {
    if (jev_cli_is_absolute_cwd(path, len) && jev_text_cp_length(path, len) <= JEV_CLI_CWD_MAX) {
        if (out) *out = jev_xstrndup(path, len);
        if (out_len) *out_len = len;
        return true;
    }
    jev_err_set(err, 2, "cwd must be an absolute path");
    return false;
}

static bool unique_timeout(bool has_prev, uint64_t value, uint64_t *out, jev_err_t *err) {
    if (has_prev) {
        jev_err_set(err, 2, "specify the timeout only once");
        return false;
    }
    *out = value;
    return true;
}

static bool input_allowed(bool allowed, bool duplicate, jev_err_t *err) {
    if (!allowed || duplicate) {
        jev_err_set(err, 2, "--stdin is supported once, for exec only");
        return false;
    }
    return true;
}

static bool label_once(bool allowed, bool has_prev, const char *val, size_t len,
                       char **out, size_t *out_len, jev_err_t *err) {
    if (!allowed) {
        jev_err_set(err, 2, "--label is supported for start only");
        return false;
    }
    if (has_prev) {
        jev_err_set(err, 2, "specify the label only once");
        return false;
    }
    return jev_jobs_label_checked(val, len, out, out_len, err);
}

static bool cwd_once(bool allowed, bool has_prev, const char *val, size_t len,
                     char **out, size_t *out_len, jev_err_t *err) {
    if (!allowed) {
        jev_err_set(err, 2, "--cwd is supported for exec and start only");
        return false;
    }
    if (has_prev) {
        jev_err_set(err, 2, "specify the cwd only once");
        return false;
    }
    return jev_cli_cwd_checked(val, len, out, out_len, err);
}

static bool pipe_once(bool allowed, bool has_prev, const char *val, size_t len, jev_err_t *err) {
    if (!allowed) {
        jev_err_set(err, 2, "--input is supported for start only");
        return false;
    }
    if (has_prev) {
        jev_err_set(err, 2, "specify the input only once");
        return false;
    }
    if (jev_str_eq_c(jev_str_make(val, len), "pipe")) {
        return true;
    }
    jev_err_set(err, 2, "--input takes pipe");
    return false;
}

bool jev_cli_decision_concurrency_checked(const char *raw, size_t len,
                                          uint32_t *out, jev_err_t *err) {
    if (!raw || len == 0u || !jev_text_is_ascii_digits(raw, len)) {
        jev_err_set(err, 2, JEV_CLI_DECISION_CONCURRENCY_ERROR);
        return false;
    }
    uint32_t n = 0u;
    if (!jev_time_read_u32(raw, len, &n) || n < 1u || n > JEV_CLI_DECISION_CONCURRENCY_MAX) {
        jev_err_set(err, 2, JEV_CLI_DECISION_CONCURRENCY_ERROR);
        return false;
    }
    if (out) *out = n;
    return true;
}

static bool decision_concurrency_once(bool allowed, bool has_prev, const char *val, size_t len,
                                      uint32_t *out, jev_err_t *err) {
    if (!allowed) {
        jev_err_set(err, 2, "--decision-concurrency is supported for serve only");
        return false;
    }
    if (has_prev) {
        jev_err_set(err, 2, "specify --decision-concurrency only once");
        return false;
    }
    return jev_cli_decision_concurrency_checked(val, len, out, err);
}

bool jev_cli_accepts_timeout(const char *command, size_t len) {
    jev_str_t c = jev_str_make(command ? command : "", command ? len : 0u);
    size_t n = sizeof(TIMED_COMMANDS) / sizeof(TIMED_COMMANDS[0]);
    for (size_t i = 0u; i < n; i++) {
        if (jev_str_eq_c(c, TIMED_COMMANDS[i])) return true;
    }
    return false;
}

static jev_str_t raw_arg_at(const char *const *args, const size_t *lens, size_t i) {
    const char *s = args[i] ? args[i] : "";
    size_t n = lens ? lens[i] : strlen(s);
    return jev_str_make(s, n);
}

/* ---- Decision CLI parser (port of crates/jev-core/src/decision/cli_core.rs::parse) ---- */

static const char *decision_flag_key(jev_str_t text) {
    if (jev_str_eq_c(text, "--provider")) return "provider";
    if (jev_str_eq_c(text, "--model")) return "model";
    if (jev_str_eq_c(text, "--profile")) return "profile";
    if (jev_str_eq_c(text, "--api")) return "api";
    if (jev_str_eq_c(text, "--endpoint")) return "endpoint";
    if (jev_str_eq_c(text, "--timeout-ms")) return "timeout";
    return "";
}

typedef struct dec_field {
    const char *key;
    const char *val;
    size_t val_len;
} dec_field_t;

static bool dec_fields_has(const dec_field_t *fields, size_t count, const char *key) {
    for (size_t i = 0u; i < count; i++) {
        if (strcmp(fields[i].key, key) == 0) return true;
    }
    return false;
}

static bool parse_decision_args(const char *const *args, const size_t *lens,
                                size_t start, size_t argc, bool offline,
                                jev_str_t command, jev_cli_plan_t *out, jev_err_t *err) {
    dec_field_t fields[8];
    size_t field_count = 0u;
    uint64_t timeout = UINT64_C(0);
    bool has_timeout = false;
    const char *pending = "";
    jev_strvec_t positional;
    jev_strvec_init(&positional);
    bool literal = false;

    for (size_t i = start; i < argc; i++) {
        jev_str_t text = raw_arg_at(args, lens, i);
        if (pending[0] != '\0') {
            if (strcmp(pending, "timeout") == 0) {
                uint64_t ms = 0u;
                if (!jev_time_parse(text.ptr, text.len, UINT64_C(3600000), &ms, err)) {
                    jev_strvec_free(&positional);
                    return false;
                }
                if (!unique_timeout(has_timeout, ms, &timeout, err)) {
                    jev_strvec_free(&positional);
                    return false;
                }
                has_timeout = true;
            } else {
                if (text.len == 0u) {
                    jev_strvec_free(&positional);
                    jev_err_set(err, 22, "Decision flag requires a nonempty value");
                    return false;
                }
                if (field_count < 8u) {
                    fields[field_count].key = pending;
                    fields[field_count].val = text.ptr;
                    fields[field_count].val_len = text.len;
                    field_count++;
                }
            }
            pending = "";
            jev_strvec_free(&positional);
            jev_strvec_init(&positional);
            literal = false;
            continue;
        }
        if (literal || text.len == 0u || text.ptr[0] != '-') {
            jev_strvec_push_n(&positional, text.ptr, text.len);
            continue;
        }
        if (positional.len > 0u) {
            jev_strvec_free(&positional);
            jev_err_set(err, 22, "Decision flags must precede the request file");
            return false;
        }
        const char *key = decision_flag_key(text);
        bool is_dashdash = jev_str_eq_c(text, "--");
        if (key[0] == '\0' && !is_dashdash) {
            jev_strvec_free(&positional);
            jev_err_set(err, 22, "Unknown decision flag");
            return false;
        }
        if (key[0] != '\0' && dec_fields_has(fields, field_count, key)) {
            jev_strvec_free(&positional);
            jev_err_set(err, 22, "Duplicate decision flag");
            return false;
        }
        pending = key;
        literal = is_dashdash;
    }

    if (pending[0] != '\0') {
        jev_strvec_free(&positional);
        jev_err_set(err, 22, "Decision flag requires a value");
        return false;
    }

    /* Rust inserts each flag at index 0, so reverse-iterate to match exact key order. */
    jev_json_t *obj = jev_json_obj();
    for (size_t i = field_count; i > 0u; i--) {
        const dec_field_t *f = &fields[i - 1u];
        jev_json_obj_push_c(obj, f->key, jev_json_str(f->val, f->val_len));
    }
    jev_buf_t overrides_buf;
    jev_buf_init(&overrides_buf);
    if (!jev_codec_encode(obj, &overrides_buf, err)) {
        jev_json_free(obj);
        jev_buf_free(&overrides_buf);
        jev_strvec_free(&positional);
        return false;
    }
    jev_json_free(obj);

    const char *path_ptr = NULL;
    size_t path_len = 0u;
    const char *tok_ptr = "100000";
    size_t tok_len = 6u;

    if (positional.len == 1u) {
        path_ptr = positional.items[0];
        path_len = positional.lens[0];
    } else if (positional.len == 2u) {
        if (offline) {
            jev_buf_free(&overrides_buf);
            jev_strvec_free(&positional);
            jev_err_set(err, 22, "resolve-decision requires one request file");
            return false;
        }
        const char *first = positional.items[0];
        size_t first_len = positional.lens[0];
        if (!literal && first_len > 0u && jev_text_is_ascii_digits(first, first_len)) {
            uint64_t ms = 0u;
            if (!jev_time_parse(first, first_len, UINT64_C(3600000), &ms, err) ||
                !unique_timeout(has_timeout, ms, &timeout, err)) {
                jev_buf_free(&overrides_buf);
                jev_strvec_free(&positional);
                return false;
            }
            has_timeout = true;
            path_ptr = positional.items[1];
            path_len = positional.lens[1];
        } else {
            path_ptr = positional.items[0];
            path_len = positional.lens[0];
            tok_ptr = positional.items[1];
            tok_len = positional.lens[1];
        }
    } else if (positional.len == 3u) {
        if (offline || literal) {
            jev_buf_free(&overrides_buf);
            jev_strvec_free(&positional);
            jev_err_set(err, 22, "Unexpected decision arguments");
            return false;
        }
        uint64_t ms = 0u;
        if (!jev_time_parse(positional.items[0], positional.lens[0], UINT64_C(3600000), &ms, err) ||
            !unique_timeout(has_timeout, ms, &timeout, err)) {
            jev_buf_free(&overrides_buf);
            jev_strvec_free(&positional);
            return false;
        }
        has_timeout = true;
        path_ptr = positional.items[1];
        path_len = positional.lens[1];
        tok_ptr = positional.items[2];
        tok_len = positional.lens[2];
    } else {
        jev_buf_free(&overrides_buf);
        jev_strvec_free(&positional);
        jev_err_set(err, 2, "Decision command requires a request file");
        return false;
    }

    jev_cli_plan_init(out);
    out->kind = JEV_CLI_PLAN_TIMED;
    out->command = jev_str_dup(command);
    out->command_len = command.len;
    jev_strvec_push_n(&out->args, path_ptr, path_len);
    jev_strvec_push_n(&out->args, tok_ptr, tok_len);
    size_t ov_len = 0u;
    char *ov = jev_buf_take(&overrides_buf, &ov_len);
    jev_strvec_push_take(&out->args, ov, ov_len);
    out->timeout = timeout;
    out->has_timeout = has_timeout;
    out->input = false;

    jev_strvec_free(&positional);
    return true;
}

/* ---- Main CLI option & command parser ------------------------------------ */

typedef struct parsed_options {
    jev_strvec_t args;
    char *label;
    size_t label_len;
    char *cwd;
    size_t cwd_len;
    uint64_t timeout;
    uint32_t decision_concurrency;
    bool has_timeout;
    bool has_label;
    bool has_cwd;
    bool has_decision_concurrency;
    bool input;
    bool literal;
    bool pipe;
    uint8_t _pad[5];
} parsed_options_t;

static void parsed_options_init(parsed_options_t *o) {
    memset(o, 0, sizeof(*o));
    jev_strvec_init(&o->args);
}

static void parsed_options_free(parsed_options_t *o) {
    jev_strvec_free(&o->args);
    free(o->label);
    free(o->cwd);
    memset(o, 0, sizeof(*o));
}

static void push_remaining(jev_strvec_t *dst, const char *const *args, const size_t *lens,
                           size_t from, size_t argc) {
    for (size_t i = from; i < argc; i++) {
        jev_str_t a = raw_arg_at(args, lens, i);
        jev_strvec_push_n(dst, a.ptr, a.len);
    }
}

static bool parse_options(const char *const *args, const size_t *lens, size_t start, size_t argc,
                          bool allow_input, bool allow_label, bool allow_cwd,
                          bool allow_concurrency, uint64_t limit,
                          parsed_options_t *o, jev_err_t *err) {
    parsed_options_init(o);
    size_t i = start;
    for (;;) {
        if (i >= argc) {
            o->literal = false;
            return true;
        }
        jev_str_t first = raw_arg_at(args, lens, i);
        bool has_val = (i + 1u < argc);

        if (jev_str_eq_c(first, "--timeout-ms")) {
            if (!has_val) {
                parsed_options_free(o);
                jev_err_set(err, 2, "--timeout-ms requires milliseconds");
                return false;
            }
            jev_str_t v = raw_arg_at(args, lens, i + 1u);
            uint64_t ms = 0u;
            if (!jev_time_parse(v.ptr, v.len, limit, &ms, err) ||
                !unique_timeout(o->has_timeout, ms, &o->timeout, err)) {
                parsed_options_free(o);
                return false;
            }
            o->has_timeout = true;
            i += 2u;
        } else if (jev_str_eq_c(first, "--decision-concurrency")) {
            if (!has_val) {
                parsed_options_free(o);
                jev_err_set(err, 2, allow_concurrency
                    ? JEV_CLI_DECISION_CONCURRENCY_ERROR
                    : "--decision-concurrency is supported for serve only");
                return false;
            }
            jev_str_t v = raw_arg_at(args, lens, i + 1u);
            uint32_t dc = 0u;
            if (!decision_concurrency_once(allow_concurrency, o->has_decision_concurrency,
                                           v.ptr, v.len, &dc, err)) {
                parsed_options_free(o);
                return false;
            }
            o->decision_concurrency = dc;
            o->has_decision_concurrency = true;
            i += 2u;
        } else if (jev_str_eq_c(first, "--label")) {
            if (!has_val) {
                parsed_options_free(o);
                jev_err_set(err, 2, "--label requires text");
                return false;
            }
            jev_str_t v = raw_arg_at(args, lens, i + 1u);
            char *lbl = NULL;
            size_t lbl_len = 0u;
            if (!label_once(allow_label, o->has_label, v.ptr, v.len, &lbl, &lbl_len, err)) {
                parsed_options_free(o);
                return false;
            }
            o->label = lbl;
            o->label_len = lbl_len;
            o->has_label = true;
            i += 2u;
        } else if (jev_str_eq_c(first, "--cwd")) {
            if (!has_val) {
                parsed_options_free(o);
                jev_err_set(err, 2, "--cwd requires a directory");
                return false;
            }
            jev_str_t v = raw_arg_at(args, lens, i + 1u);
            char *cwd = NULL;
            size_t cwd_len = 0u;
            if (!cwd_once(allow_cwd, o->has_cwd, v.ptr, v.len, &cwd, &cwd_len, err)) {
                parsed_options_free(o);
                return false;
            }
            o->cwd = cwd;
            o->cwd_len = cwd_len;
            o->has_cwd = true;
            i += 2u;
        } else if (jev_str_eq_c(first, "--input")) {
            if (!has_val) {
                parsed_options_free(o);
                jev_err_set(err, 2, "--input takes pipe");
                return false;
            }
            jev_str_t v = raw_arg_at(args, lens, i + 1u);
            if (!pipe_once(allow_label, o->pipe, v.ptr, v.len, err)) {
                parsed_options_free(o);
                return false;
            }
            o->pipe = true;
            i += 2u;
        } else if (jev_str_eq_c(first, "--stdin")) {
            if (!input_allowed(allow_input, o->input, err)) {
                parsed_options_free(o);
                return false;
            }
            o->input = true;
            i += 1u;
        } else if (jev_str_eq_c(first, "--")) {
            i += 1u;
            push_remaining(&o->args, args, lens, i, argc);
            o->literal = true;
            return true;
        } else if (first.len > 0u && first.ptr[0] == '-') {
            parsed_options_free(o);
            jev_err_set(err, 2, "unknown option; use -- before a literal command");
            return false;
        } else {
            push_remaining(&o->args, args, lens, i, argc);
            o->literal = false;
            return true;
        }
    }
}

static bool plan_legacy(jev_str_t command,
                        const char *const *args, const size_t *lens, size_t argc,
                        bool has_timeout, uint64_t timeout,
                        bool input, jev_cli_launch_t *launch_move,
                        jev_str_t raw_ms,
                        jev_cli_plan_t *out, jev_err_t *err) {
    (void)timeout;
    uint64_t parsed = 0u;
    uint64_t ms = 0u;
    if (!jev_time_parse(raw_ms.ptr, raw_ms.len, jev_cli_max_timeout(command.ptr, command.len), &parsed, err) ||
        !unique_timeout(has_timeout, parsed, &ms, err)) {
        jev_cli_launch_free(launch_move);
        return false;
    }

    jev_cli_plan_init(out);
    out->kind = JEV_CLI_PLAN_TIMED;
    out->timeout = ms;
    out->has_timeout = true;

    if (!jev_str_eq_c(command, "exec")) {
        out->command = jev_str_dup(command);
        out->command_len = command.len;
        for (size_t i = 0u; i < argc; i++) {
            jev_str_t a = raw_arg_at(args, lens, i);
            jev_strvec_push_n(&out->args, a.ptr, a.len);
        }
        out->input = input;
        out->launch = *launch_move;
        jev_cli_launch_init(launch_move);
        return true;
    }

    jev_cli_launch_free(launch_move);
    out->command = jev_xstrdup("exec");
    out->command_len = 4u;

    if (argc > 0u && jev_str_eq_c(raw_arg_at(args, lens, 0u), "--stdin")) {
        if (!input_allowed(true, input, err)) {
            jev_cli_plan_free(out);
            return false;
        }
        for (size_t i = 1u; i < argc; i++) {
            jev_str_t a = raw_arg_at(args, lens, i);
            jev_strvec_push_n(&out->args, a.ptr, a.len);
        }
        out->input = true;
        return true;
    }

    for (size_t i = 0u; i < argc; i++) {
        jev_str_t a = raw_arg_at(args, lens, i);
        jev_strvec_push_n(&out->args, a.ptr, a.len);
    }
    out->input = input;
    return true;
}

static bool plan_launch(jev_str_t command, parsed_options_t *o, jev_cli_plan_t *out, jev_err_t *err) {
    if (o->args.len == 0u) {
        jev_err_set(err, 2, "command or file is required");
        return false;
    }

    jev_cli_launch_t launch;
    jev_cli_launch_init(&launch);
    launch.label = o->label;
    launch.label_len = o->label_len;
    o->label = NULL;
    o->label_len = 0u;
    launch.cwd = o->cwd;
    launch.cwd_len = o->cwd_len;
    o->cwd = NULL;
    o->cwd_len = 0u;
    launch.pipe = o->pipe;

    jev_str_t first = jev_str_make(o->args.items[0], o->args.lens[0]);
    if (!o->literal && first.len > 0u && jev_text_is_ascii_digits(first.ptr, first.len)) {
        const char *const *rest_items =
            o->args.len > 1u ? (const char *const *)(o->args.items + 1u) : NULL;
        const size_t *rest_lens = o->args.len > 1u ? (o->args.lens + 1u) : NULL;
        return plan_legacy(command, rest_items, rest_lens, o->args.len - 1u,
                           o->has_timeout, o->timeout, o->input, &launch, first, out, err);
    }

    jev_cli_plan_init(out);
    out->kind = JEV_CLI_PLAN_TIMED;
    out->command = jev_str_dup(command);
    out->command_len = command.len;
    out->args = o->args;
    jev_strvec_init(&o->args);
    out->timeout = o->timeout;
    out->has_timeout = o->has_timeout;
    out->input = o->input;
    out->launch = launch;
    return true;
}

static bool plan_wait(parsed_options_t *o, jev_cli_plan_t *out, jev_err_t *err) {
    if (o->args.len == 1u) {
        jev_cli_plan_init(out);
        out->kind = JEV_CLI_PLAN_TIMED;
        out->command = jev_xstrdup("wait");
        out->command_len = 4u;
        jev_strvec_push_n(&out->args, o->args.items[0], o->args.lens[0]);
        out->timeout = o->timeout;
        out->has_timeout = o->has_timeout;
        return true;
    }
    if (o->args.len == 2u) {
        jev_cli_launch_t empty;
        jev_cli_launch_init(&empty);
        const char *id_arr[1] = { o->args.items[0] };
        const size_t id_len[1] = { o->args.lens[0] };
        jev_str_t raw_ms = jev_str_make(o->args.items[1], o->args.lens[1]);
        return plan_legacy(jev_str_c("wait"), id_arr, id_len, 1u,
                           o->has_timeout, o->timeout, false, &empty, raw_ms, out, err);
    }
    jev_err_set(err, 2, "usage: wait [--timeout-ms N] <id> [legacy-ms]");
    return false;
}

static bool plan_watch(parsed_options_t *o, jev_cli_plan_t *out, jev_err_t *err) {
    if (o->args.len == 2u) {
        jev_cli_plan_init(out);
        out->kind = JEV_CLI_PLAN_TIMED;
        out->command = jev_xstrdup("watch");
        out->command_len = 5u;
        jev_strvec_push_n(&out->args, o->args.items[0], o->args.lens[0]);
        jev_strvec_push_n(&out->args, o->args.items[1], o->args.lens[1]);
        out->timeout = o->timeout;
        out->has_timeout = o->has_timeout;
        return true;
    }
    if (o->args.len == 3u) {
        jev_cli_launch_t empty;
        jev_cli_launch_init(&empty);
        const char *w_arr[2] = { o->args.items[0], o->args.items[2] };
        const size_t w_len[2] = { o->args.lens[0], o->args.lens[2] };
        jev_str_t raw_ms = jev_str_make(o->args.items[1], o->args.lens[1]);
        return plan_legacy(jev_str_c("watch"), w_arr, w_len, 2u,
                           o->has_timeout, o->timeout, false, &empty, raw_ms, out, err);
    }
    jev_err_set(err, 2, "usage: watch [--timeout-ms N] <id> <literal>");
    return false;
}

static bool plan_follow(parsed_options_t *o, jev_cli_plan_t *out, jev_err_t *err) {
    if (o->args.len == 1u || o->args.len == 2u) {
        jev_cli_plan_init(out);
        out->kind = JEV_CLI_PLAN_TIMED;
        out->command = jev_xstrdup("follow");
        out->command_len = 6u;
        out->args = o->args;
        jev_strvec_init(&o->args);
        out->timeout = o->timeout;
        out->has_timeout = o->has_timeout;
        return true;
    }
    jev_err_set(err, 2, "usage: follow [--timeout-ms N] <id> [after-sequence]");
    return false;
}

static bool plan_events(parsed_options_t *o, jev_cli_plan_t *out, jev_err_t *err) {
    if (o->args.len == 1u || o->args.len == 2u) {
        jev_cli_plan_init(out);
        if (!o->has_timeout) {
            out->kind = JEV_CLI_PLAN_PASS;
            jev_strvec_push(&out->args, "events");
            for (size_t i = 0u; i < o->args.len; i++) {
                jev_strvec_push_n(&out->args, o->args.items[i], o->args.lens[i]);
            }
            return true;
        }
        out->kind = JEV_CLI_PLAN_TIMED;
        out->command = jev_xstrdup("events");
        out->command_len = 6u;
        jev_strvec_push_n(&out->args, o->args.items[0], o->args.lens[0]);
        if (o->args.len == 2u) {
            jev_strvec_push_n(&out->args, o->args.items[1], o->args.lens[1]);
        } else {
            jev_strvec_push(&out->args, "0");
        }
        out->timeout = o->timeout;
        out->has_timeout = true;
        return true;
    }
    jev_err_set(err, 2, "usage: events [--timeout-ms N] <id> [after-sequence]");
    return false;
}

bool jev_cli_parse(const char *const *raw_args, const size_t *raw_lens, size_t raw_argc,
                   jev_cli_plan_t *out, jev_err_t *err) {
    size_t start = 0u;
    if (raw_argc > 0u && jev_str_eq_c(raw_arg_at(raw_args, raw_lens, 0u), "--")) {
        start = 1u;
    }
    if (start >= raw_argc) {
        jev_cli_plan_init(out);
        out->kind = JEV_CLI_PLAN_PASS;
        return true;
    }

    jev_str_t command = raw_arg_at(raw_args, raw_lens, start);
    if (jev_str_eq_c(command, "run")) {
        jev_err_set(err, 2,
            "run has been removed in the native binary; use clients/typescript/jev-fabric.ts with `jev-fabric -- serve`");
        return false;
    }

    if (jev_str_eq_c(command, "decide") || jev_str_eq_c(command, "resolve-decision")) {
        bool offline = jev_str_eq_c(command, "resolve-decision");
        return parse_decision_args(raw_args, raw_lens, start + 1u, raw_argc, offline, command, out, err);
    }

    if (!jev_cli_accepts_timeout(command.ptr, command.len)) {
        jev_cli_plan_init(out);
        out->kind = JEV_CLI_PLAN_PASS;
        push_remaining(&out->args, raw_args, raw_lens, start, raw_argc);
        return true;
    }

    bool is_exec = jev_str_eq_c(command, "exec");
    bool is_start = jev_str_eq_c(command, "start");
    bool is_serve = jev_str_eq_c(command, "serve");

    parsed_options_t o;
    if (!parse_options(raw_args, raw_lens, start + 1u, raw_argc,
                       is_exec, is_start, is_exec || is_start, is_serve,
                       jev_cli_max_timeout(command.ptr, command.len), &o, err)) {
        return false;
    }

    bool ok = false;
    if (jev_str_eq_c(command, "wait")) {
        ok = plan_wait(&o, out, err);
    } else if (jev_str_eq_c(command, "watch")) {
        ok = plan_watch(&o, out, err);
    } else if (jev_str_eq_c(command, "follow")) {
        ok = plan_follow(&o, out, err);
    } else if (jev_str_eq_c(command, "events")) {
        ok = plan_events(&o, out, err);
    } else if (is_serve) {
        jev_cli_plan_init(out);
        out->kind = JEV_CLI_PLAN_TIMED;
        out->command = jev_xstrdup("serve");
        out->command_len = 5u;
        out->args = o.args;
        jev_strvec_init(&o.args);
        out->timeout = o.timeout;
        out->has_timeout = o.has_timeout;
        out->launch.decision_concurrency = o.decision_concurrency;
        out->launch.has_decision_concurrency = o.has_decision_concurrency;
        ok = true;
    } else {
        ok = plan_launch(command, &o, out, err);
    }

    parsed_options_free(&o);
    return ok;
}

const char *jev_cli_launch_mode(const jev_cli_launch_t *l) {
    return (l && l->pipe) ? "pipe" : "batch";
}

void jev_cli_canonical(const char *command, size_t command_len,
                       const char *const *args, const size_t *arg_lens, size_t argc,
                       uint64_t ms, bool input, const jev_cli_launch_t *l,
                       jev_strvec_t *out) {
    jev_strvec_init(out);

    jev_buf_t tbuf;
    jev_buf_init(&tbuf);
    jev_buf_append_u64(&tbuf, ms);
    jev_str_t t = jev_buf_view(&tbuf);

    jev_str_t cmd = jev_str_make(command ? command : "", command ? command_len : 0u);

    if (jev_str_eq_c(cmd, "exec")) {
        jev_strvec_push(out, "exec");
        jev_strvec_push_n(out, t.ptr, t.len);
        if (input) jev_strvec_push(out, "--stdin");
        for (size_t i = 0u; i < argc; i++) {
            jev_str_t a = raw_arg_at(args, arg_lens, i);
            jev_strvec_push_n(out, a.ptr, a.len);
        }
    } else if (jev_str_eq_c(cmd, "start")) {
        jev_strvec_push(out, "__start");
        jev_strvec_push_n(out, t.ptr, t.len);
        jev_strvec_push_n(out, (l && l->label) ? l->label : "", (l && l->label) ? l->label_len : 0u);
        jev_strvec_push_n(out, (l && l->cwd) ? l->cwd : "", (l && l->cwd) ? l->cwd_len : 0u);
        jev_strvec_push(out, jev_cli_launch_mode(l));
        for (size_t i = 0u; i < argc; i++) {
            jev_str_t a = raw_arg_at(args, arg_lens, i);
            jev_strvec_push_n(out, a.ptr, a.len);
        }
    } else if (jev_str_eq_c(cmd, "wait")) {
        jev_strvec_push(out, "wait");
        if (argc > 0u) {
            jev_str_t first = raw_arg_at(args, arg_lens, 0u);
            jev_strvec_push_n(out, first.ptr, first.len);
            jev_strvec_push_n(out, t.ptr, t.len);
        }
    } else if (jev_str_eq_c(cmd, "watch")) {
        jev_strvec_push(out, "watch");
        if (argc > 0u) {
            jev_str_t first = raw_arg_at(args, arg_lens, 0u);
            jev_strvec_push_n(out, first.ptr, first.len);
            jev_strvec_push_n(out, t.ptr, t.len);
            for (size_t i = 1u; i < argc; i++) {
                jev_str_t a = raw_arg_at(args, arg_lens, i);
                jev_strvec_push_n(out, a.ptr, a.len);
            }
        }
    } else if (jev_str_eq_c(cmd, "events")) {
        jev_strvec_push(out, "events");
        if (argc >= 2u) {
            jev_str_t a0 = raw_arg_at(args, arg_lens, 0u);
            jev_str_t a1 = raw_arg_at(args, arg_lens, 1u);
            jev_strvec_push_n(out, a0.ptr, a0.len);
            jev_strvec_push_n(out, a1.ptr, a1.len);
            jev_strvec_push_n(out, t.ptr, t.len);
        }
    } else if (jev_str_eq_c(cmd, "serve")) {
        jev_strvec_push(out, "serve");
        jev_strvec_push_n(out, t.ptr, t.len);
        if (l && l->has_decision_concurrency) {
            jev_buf_t dc;
            jev_buf_init(&dc);
            jev_buf_append_u64(&dc, (uint64_t)l->decision_concurrency);
            jev_strvec_push(out, "--decision-concurrency");
            jev_strvec_push_n(out, jev_buf_cstr(&dc), dc.len);
            jev_buf_free(&dc);
        }
        for (size_t i = 0u; i < argc; i++) {
            jev_str_t a = raw_arg_at(args, arg_lens, i);
            jev_strvec_push_n(out, a.ptr, a.len);
        }
    } else {
        jev_strvec_push_n(out, cmd.ptr, cmd.len);
        jev_strvec_push_n(out, t.ptr, t.len);
        for (size_t i = 0u; i < argc; i++) {
            jev_str_t a = raw_arg_at(args, arg_lens, i);
            jev_strvec_push_n(out, a.ptr, a.len);
        }
    }

    jev_buf_free(&tbuf);
}

jev_cli_default_limit_t jev_cli_default_timeout(const char *command, size_t len) {
    jev_str_t cmd = jev_str_make(command ? command : "", command ? len : 0u);
    if (jev_str_eq_c(cmd, "jev") || jev_str_eq_c(cmd, "decide")) {
        return JEV_CLI_LIMIT_JEV;
    }
    if (jev_str_eq_c(cmd, "wait") || jev_str_eq_c(cmd, "follow")) {
        return JEV_CLI_LIMIT_WAIT;
    }
    if (jev_str_eq_c(cmd, "watch")) {
        return JEV_CLI_LIMIT_WATCH;
    }
    return JEV_CLI_LIMIT_WORK;
}
