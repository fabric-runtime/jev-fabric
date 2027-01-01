#if !defined(_WIN32)
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#endif

#include "jev_monitor.h"
#include "jev_store.h"
#include "jev_sys.h"

#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Bounded Watch / Monitor Driver (ISO C23)
 * Port of crates/jev-fabric/src/monitor.rs
 * ========================================================================= */

#define MONITOR_READ_LIMIT ((size_t)1048576u)
#define MONITOR_TICK_MS    UINT64_C(25)

/* Splits text on '\n' identically to Rust `str::split('\n')` (zero-copy). */
static void split_lines(const char *text, size_t len,
                        const char ***out_ptrs, size_t **out_lens, size_t *out_count) {
    size_t n = 1u;
    for (size_t i = 0u; i < len; i += 1u) {
        if (text[i] == '\n') {
            n += 1u;
        }
    }
    const char **ptrs = (const char **)jev_xmalloc(n * sizeof(const char *));
    size_t *lens = (size_t *)jev_xmalloc(n * sizeof(size_t));

    size_t idx = 0u;
    size_t start = 0u;
    for (size_t i = 0u; i < len; i += 1u) {
        if (text[i] == '\n') {
            ptrs[idx] = text + start;
            lens[idx] = i - start;
            idx += 1u;
            start = i + 1u;
        }
    }
    ptrs[idx] = text ? (text + start) : "";
    lens[idx] = len - start;
    idx += 1u;

    *out_ptrs = ptrs;
    *out_lens = lens;
    *out_count = idx;
}

static void emit_strvec(const jev_strvec_t *v, jev_monitor_out_cb out_cb, void *out_ctx) {
    if (!out_cb) return;
    for (size_t i = 0u; i < v->len; i += 1u) {
        out_cb(v->items[i], v->lens[i], out_ctx);
    }
}

bool jev_monitor_watch(const char *id, size_t id_len,
                       const char *ms, size_t ms_len,
                       const char *literal, size_t literal_len,
                       jev_monitor_out_cb out_cb, void *out_ctx,
                       const atomic_bool *cancel,
                       jev_err_t *err) {
    if (!jev_store_attempt(false, err)) {
        return false;
    }

    uint32_t duration = 0u;
    if (!jev_monitor_validate(ms, ms_len, literal, literal_len, &duration)) {
        jev_err_set(err, 2, JEV_MONITOR_USAGE);
        return false;
    }

    uint64_t started = jev_sys_now_ms();
    jev_monitor_model_t model;
    jev_monitor_model_init(&model);
    uint32_t remaining = jev_monitor_fuel(duration);

    const char *reason = "fuel";
    bool terminal = false;

    for (;;) {
        if (remaining == 0u) {
            reason = "fuel";
            terminal = false;
            break;
        }
        if (cancel && atomic_load_explicit(cancel, memory_order_seq_cst)) {
            reason = "cancelled";
            terminal = false;
            break;
        }
        remaining -= 1u;

        char *events = NULL;
        size_t events_len = 0u;
        if (!jev_store_read_job_file(id, id_len, "events.jsonl", 12u,
                                     MONITOR_READ_LIMIT, &events, &events_len, err)) {
            jev_monitor_model_free(&model);
            return false;
        }

        const char **line_ptrs = NULL;
        size_t *line_lens = NULL;
        size_t line_count = 0u;
        split_lines(events, events_len, &line_ptrs, &line_lens, &line_count);

        jev_strvec_t outs;
        jev_strvec_init(&outs);
        jev_monitor_consume(line_ptrs, line_lens, line_count, &model,
                            literal, literal_len, JEV_MONITOR_BATCH_MAX, &outs);
        free(line_ptrs);
        free(line_lens);
        free(events);

        emit_strvec(&outs, out_cb, out_ctx);
        jev_strvec_free(&outs);

        char *receipt = NULL;
        size_t receipt_len = 0u;
        if (!jev_store_read_job_file(id, id_len, "receipt.json", 12u,
                                     MONITOR_READ_LIMIT, &receipt, &receipt_len, err)) {
            jev_monitor_model_free(&model);
            return false;
        }

        jev_monitor_summary_t summary = jev_monitor_summarize(&model);
        uint64_t now = jev_sys_now_ms();
        uint64_t elapsed = now >= started ? (now - started) : UINT64_C(0);
        jev_monitor_decision_t dec = jev_monitor_decide(
            &summary, receipt, receipt_len, elapsed, (uint64_t)duration);
        free(receipt);

        if (dec.should_stop) {
            reason = jev_monitor_stop_reason_str(dec.reason);
            terminal = dec.terminal;
            break;
        }
        jev_sys_sleep_ms(MONITOR_TICK_MS);
    }

    jev_strvec_t drained_outs;
    jev_strvec_init(&drained_outs);
    jev_monitor_drain(&model, literal, literal_len, terminal, &drained_outs);
    emit_strvec(&drained_outs, out_cb, out_ctx);
    jev_strvec_free(&drained_outs);

    jev_monitor_summary_t summary = jev_monitor_summarize(&model);
    uint64_t now = jev_sys_now_ms();
    uint64_t elapsed = now >= started ? (now - started) : UINT64_C(0);
    size_t end_len = 0u;
    char *end_line = jev_monitor_end_json(reason, strlen(reason), terminal,
                                          summary.lines, summary.batches,
                                          model.losses, elapsed, &end_len);
    if (out_cb) {
        out_cb(end_line, end_len, out_ctx);
    }
    free(end_line);
    jev_monitor_model_free(&model);
    return true;
}

bool jev_monitor_command(const char *const *args, const size_t *arg_lens, size_t argc,
                         jev_monitor_out_cb out_cb, void *out_ctx,
                         const atomic_bool *cancel,
                         jev_err_t *err) {
    if (argc == 4u && args) {
        size_t l0 = arg_lens ? arg_lens[0] : strlen(args[0]);
        if (l0 == 5u && memcmp(args[0], "watch", 5u) == 0) {
            size_t l1 = arg_lens ? arg_lens[1] : strlen(args[1]);
            size_t l2 = arg_lens ? arg_lens[2] : strlen(args[2]);
            size_t l3 = arg_lens ? arg_lens[3] : strlen(args[3]);
            return jev_monitor_watch(args[1], l1, args[2], l2, args[3], l3,
                                     out_cb, out_ctx, cancel, err);
        }
    }
    jev_err_set(err, 2, "usage: watch <id> <duration-ms> <literal>");
    return false;
}
