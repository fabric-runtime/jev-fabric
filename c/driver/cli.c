#include "jev_cli.h"
#include "jev_cli_core.h"
#include "jev_decision.h"
#include "jev_http.h"
#include "jev_jev.h"
#include "jev_jobs.h"
#include "jev_monitor.h"
#include "jev_proc.h"
#include "jev_report.h"
#include "jev_serve.h"
#include "jev_store.h"
#include "jev_text.h"
#include "jev_time.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int32_t die_err(const jev_err_t *e) {
    jev_died_t d = jev_died_of(e);
    if (d.stderr_text && d.stderr_text[0] != '\0') {
        (void)fwrite(d.stderr_text, 1u, strlen(d.stderr_text), stderr);
        (void)fflush(stderr);
    }
    int32_t code = d.exit_code;
    jev_died_free(&d);
    return code;
}

static void print_out_n(const char *s, size_t len) {
    if (s && len > 0u) {
        (void)fwrite(s, 1u, len, stdout);
    }
}

static void print_out_line(const char *s, size_t len) {
    print_out_n(s, len);
    (void)fputc('\n', stdout);
    (void)fflush(stdout);
}

#if !defined(_WIN32)
static void print_err_line(const char *s, size_t len) {
    if (s && len > 0u) {
        (void)fwrite(s, 1u, len, stderr);
    }
    (void)fputc('\n', stderr);
    (void)fflush(stderr);
}
#endif

static int32_t finish_code(int32_t code) {
    if (code == 0) return 0;
    jev_err_t e;
    jev_err_init(&e);
    jev_err_set(&e, code, "subprocess did not complete successfully");
    int32_t rc = die_err(&e);
    jev_err_free(&e);
    return rc;
}

char *jev_cli_host_platform(size_t *out_len) {
#if defined(__APPLE__)
    const char *os = "macos";
#elif defined(_WIN32)
    const char *os = "windows";
#elif defined(__linux__)
    const char *os = "linux";
#else
    const char *os = "unix";
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
    const char *arch = "aarch64";
#elif defined(__x86_64__) || defined(_M_X64)
    const char *arch = "x86_64";
#else
    const char *arch = "unknown";
#endif
    return jev_cli_platform_of(os, strlen(os), arch, strlen(arch), out_len);
}

static const char *runtime_label(void) {
#if defined(JEV_COMPILER_LABEL)
    return JEV_COMPILER_LABEL;
#elif defined(__clang__)
    return "C23/Clang";
#elif defined(__GNUC__)
    return "C23/GCC";
#else
    return "C23/FTLC";
#endif
}

static bool configured_timeout(const char *cmd, size_t cmd_len, uint64_t *out, jev_err_t *err) {
    switch (jev_cli_default_timeout(cmd, cmd_len)) {
        case JEV_CLI_LIMIT_JEV:   return jev_time_jev(out, err);
        case JEV_CLI_LIMIT_WAIT:  return jev_time_wait(out, err);
        case JEV_CLI_LIMIT_WATCH: return jev_time_watch(out, err);
        case JEV_CLI_LIMIT_WORK:  return jev_time_work(out, err);
    }
    return jev_time_work(out, err);
}

static int32_t execute_cmd(const char *const *argv, const size_t *arg_lens, size_t argc,
                           uint64_t ms, bool inherit_stdin, const char *cwd, size_t cwd_len) {
    jev_err_t err;
    jev_err_init(&err);
    if (cwd && cwd_len > 0u) {
        if (!jev_store_directory(cwd, cwd_len, &err)) {
            jev_err_set(&err, 2, "cwd must be an existing directory");
            int32_t rc = die_err(&err);
            jev_err_free(&err);
            return rc;
        }
    }
    jev_report_t rep;
    memset(&rep, 0, sizeof(rep));
    if (!jev_proc_run_in(argv, arg_lens, argc, "", 0u, ms, inherit_stdin, cwd, cwd_len, &rep, &err)) {
        int32_t rc = die_err(&err);
        jev_err_free(&err);
        return rc;
    }
    size_t shown_len = 0u;
    char *shown = jev_report_show(&rep, &shown_len);
    print_out_line(shown, shown_len);
    free(shown);
    int32_t code = rep.code;
    jev_report_free(&rep);
    jev_err_free(&err);
    return finish_code(code);
}

static int32_t update_cmd(void) {
#if defined(_WIN32)
    jev_err_t err;
    jev_err_init(&err);
    jev_err_set(&err, 2,
                "update via install.sh is Unix-only; download the Windows release archive or upgrade via npm");
    int32_t rc = die_err(&err);
    jev_err_free(&err);
    return rc;
#else
    print_err_line(JEV_CLI_UPDATE_COMMAND, strlen(JEV_CLI_UPDATE_COMMAND));
    const char *argv[3] = { "/bin/sh", "-c", JEV_CLI_UPDATE_COMMAND };
    const size_t lens[3] = { 7u, 2u, strlen(JEV_CLI_UPDATE_COMMAND) };
    jev_err_t err;
    jev_err_init(&err);
    jev_report_t rep;
    memset(&rep, 0, sizeof(rep));
    if (!jev_proc_run_in(argv, lens, 3u, "", 0u, JEV_CLI_UPDATE_TIMEOUT, false, "", 0u, &rep, &err)) {
        int32_t rc = die_err(&err);
        jev_err_free(&err);
        return rc;
    }
    print_out_n(rep.stdout_text, rep.stdout_len);
    (void)fflush(stdout);
    if (rep.stderr_len > 0u) {
        jev_str_t trimmed = jev_text_trim_end(rep.stderr_text, rep.stderr_len);
        print_err_line(trimmed.ptr, trimmed.len);
    }
    int32_t code = rep.code;
    jev_report_free(&rep);
    jev_err_free(&err);
    return finish_code(code);
#endif
}

static void stdout_line_cb(const char *line, size_t len, void *ctx) {
    (void)ctx;
    print_out_line(line, len);
}

static bool arg_eq(const char *s, size_t len, const char *lit) {
    size_t lit_len = strlen(lit);
    return len == lit_len && (lit_len == 0u || memcmp(s, lit, lit_len) == 0);
}

static int32_t dispatch_args(const char *const *args, const size_t *arg_lens, size_t argc) {
    const char *verb = argc > 0u ? args[0] : "";
    size_t verb_len = argc > 0u ? (arg_lens ? arg_lens[0] : strlen(args[0])) : 0u;

    if (argc == 0u || (arg_eq(verb, verb_len, "--help") && argc == 1u)) {
        print_out_line(JEV_CLI_USAGE, strlen(JEV_CLI_USAGE));
        return 0;
    }
    if (arg_eq(verb, verb_len, "--version") && argc == 1u) {
        size_t plat_len = 0u;
        char *plat = jev_cli_host_platform(&plat_len);
        const char *rt = runtime_label();
        size_t line_len = 0u;
        char *line = jev_cli_version_line(rt, strlen(rt), plat, plat_len, &line_len);
        print_out_line(line, line_len);
        free(line);
        free(plat);
        return 0;
    }
    if (arg_eq(verb, verb_len, "capabilities") && argc == 1u) {
        size_t plat_len = 0u;
        char *plat = jev_cli_host_platform(&plat_len);
        size_t caps_len = 0u;
        char *caps = jev_cli_capabilities(JEV_CLI_VERSION, strlen(JEV_CLI_VERSION),
                                          plat, plat_len, &caps_len);
        print_out_line(caps, caps_len);
        free(caps);
        free(plat);
        return 0;
    }
    if (arg_eq(verb, verb_len, "update") && argc == 1u) {
        return update_cmd();
    }

    jev_err_t err;
    jev_err_init(&err);
    jev_buf_t out;
    jev_buf_init(&out);

    if (arg_eq(verb, verb_len, "validate") && argc == 2u) {
        bool ok = jev_validate_file(args[1], &out, &err);
        int32_t rc = ok ? 0 : die_err(&err);
        if (ok) print_out_line(jev_buf_cstr(&out), out.len);
        jev_buf_free(&out);
        jev_err_free(&err);
        return rc;
    }
    if (arg_eq(verb, verb_len, "jev") && (argc == 3u || argc == 4u)) {
        size_t a1_len = arg_lens ? arg_lens[1] : strlen(args[1]);
        const char *tok = argc == 4u ? args[3] : NULL;
        size_t tok_len = argc == 4u ? (arg_lens ? arg_lens[3] : strlen(args[3])) : 0u;
        bool ok = jev_jev_file(args[1], a1_len, args[2], tok, tok_len, argc == 4u, &out, &err);
        int32_t rc = ok ? 0 : die_err(&err);
        if (ok) print_out_line(jev_buf_cstr(&out), out.len);
        jev_buf_free(&out);
        jev_err_free(&err);
        return rc;
    }
    if (arg_eq(verb, verb_len, "decide") && argc == 5u) {
        size_t a1_len = arg_lens ? arg_lens[1] : strlen(args[1]);
        size_t a3_len = arg_lens ? arg_lens[3] : strlen(args[3]);
        size_t a4_len = arg_lens ? arg_lens[4] : strlen(args[4]);
        bool ok = jev_dec_cli_decide_flags_file(args[1], a1_len, args[2],
                                                args[3], a3_len, args[4], a4_len, &out, &err);
        int32_t rc = ok ? 0 : die_err(&err);
        if (ok) print_out_line(jev_buf_cstr(&out), out.len);
        jev_buf_free(&out);
        jev_err_free(&err);
        return rc;
    }
    if (arg_eq(verb, verb_len, "decide") && (argc == 3u || argc == 4u)) {
        size_t a1_len = arg_lens ? arg_lens[1] : strlen(args[1]);
        const char *tok = argc == 4u ? args[3] : NULL;
        size_t tok_len = argc == 4u ? (arg_lens ? arg_lens[3] : strlen(args[3])) : 0u;
        bool ok = jev_dec_cli_decide_file(args[1], a1_len, args[2],
                                          tok, tok_len, argc == 4u, &out, &err);
        int32_t rc = ok ? 0 : die_err(&err);
        if (ok) print_out_line(jev_buf_cstr(&out), out.len);
        jev_buf_free(&out);
        jev_err_free(&err);
        return rc;
    }
    if (arg_eq(verb, verb_len, "resolve-decision") && argc == 5u) {
        size_t a4_len = arg_lens ? arg_lens[4] : strlen(args[4]);
        bool ok = jev_dec_cli_resolve_decision_file(args[2], args[4], a4_len, &out, &err);
        int32_t rc = ok ? 0 : die_err(&err);
        if (ok) print_out_line(jev_buf_cstr(&out), out.len);
        jev_buf_free(&out);
        jev_err_free(&err);
        return rc;
    }
    if (arg_eq(verb, verb_len, "validate-decision") && argc == 2u) {
        bool ok = jev_dec_cli_validate_decision_file(args[1], &out, &err);
        int32_t rc = ok ? 0 : die_err(&err);
        if (ok) print_out_line(jev_buf_cstr(&out), out.len);
        jev_buf_free(&out);
        jev_err_free(&err);
        return rc;
    }
    if (arg_eq(verb, verb_len, "decision-providers") && argc == 1u) {
        bool ok = jev_dec_cli_decision_providers(&out, &err);
        int32_t rc = ok ? 0 : die_err(&err);
        if (ok) print_out_line(jev_buf_cstr(&out), out.len);
        jev_buf_free(&out);
        jev_err_free(&err);
        return rc;
    }
    if (arg_eq(verb, verb_len, "watch")) {
        bool ok = jev_monitor_command(args, arg_lens, argc, stdout_line_cb, NULL, NULL, &err);
        int32_t rc = ok ? 0 : die_err(&err);
        jev_buf_free(&out);
        jev_err_free(&err);
        return rc;
    }
    if (arg_eq(verb, verb_len, "serve")) {
        jev_buf_free(&out);
        jev_err_free(&err);
        return jev_serve_main(args + 1u, arg_lens ? (arg_lens + 1u) : NULL, argc - 1u);
    }
    if (arg_eq(verb, verb_len, "__probe-http-init") && argc == 1u) {
        const char *ca = getenv("CURL_CA_BUNDLE");
        jev_http_client_t *client = NULL;
        if (!jev_http_client_new(ca, &client, &err)) {
            int32_t rc = die_err(&err);
            jev_buf_free(&out);
            jev_err_free(&err);
            return rc;
        }
        if (getenv("JEV_FABRIC_HTTP_PROBE_URL") != NULL) {
            uint16_t status = 0u;
            jev_buf_t body;
            jev_buf_init(&body);
            jev_err_t probe_err;
            jev_err_init(&probe_err);
            (void)jev_http_client_post_bounded(client, "https://127.0.0.1:0/", NULL, 0u,
                                               "{}", 2u, 1u, 1u, &status, &body, &probe_err);
            jev_buf_free(&body);
            jev_err_free(&probe_err);
        }
        jev_http_client_free(client);
        jev_buf_free(&out);
        jev_err_free(&err);
        return 0;
    }

    bool ok = jev_jobs_command(args, arg_lens, argc, stdout_line_cb, NULL, &err);
    int32_t rc = ok ? 0 : die_err(&err);
    jev_buf_free(&out);
    jev_err_free(&err);
    return rc;
}

int32_t jev_cli_main_with(const char *const *args, const size_t *arg_lens, size_t argc) {
    jev_err_t err;
    jev_err_init(&err);
    jev_cli_plan_t plan;
    jev_cli_plan_init(&plan);

    if (!jev_cli_parse(args, arg_lens, argc, &plan, &err)) {
        int32_t rc = die_err(&err);
        jev_cli_plan_free(&plan);
        jev_err_free(&err);
        return rc;
    }

    int32_t rc = 0;
    if (plan.kind == JEV_CLI_PLAN_PASS) {
        rc = dispatch_args((const char *const *)plan.args.items, plan.args.lens, plan.args.len);
    } else {
        uint64_t ms = 0u;
        if (plan.has_timeout) {
            ms = plan.timeout;
        } else if (!configured_timeout(plan.command, plan.command_len, &ms, &err)) {
            rc = die_err(&err);
            jev_cli_plan_free(&plan);
            jev_err_free(&err);
            return rc;
        }
        if (arg_eq(plan.command, plan.command_len, "exec")) {
            rc = execute_cmd((const char *const *)plan.args.items, plan.args.lens, plan.args.len,
                             ms, plan.input, plan.launch.cwd, plan.launch.cwd_len);
        } else {
            jev_strvec_t canon;
            jev_strvec_init(&canon);
            jev_cli_canonical(plan.command, plan.command_len,
                              (const char *const *)plan.args.items, plan.args.lens, plan.args.len,
                              ms, plan.input, &plan.launch, &canon);
            rc = dispatch_args((const char *const *)canon.items, canon.lens, canon.len);
            jev_strvec_free(&canon);
        }
    }

    jev_cli_plan_free(&plan);
    jev_err_free(&err);
    return rc;
}
