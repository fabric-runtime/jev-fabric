#include "jev_report.h"
#include "jev_print.h"

#include <stdlib.h>

void jev_report_raw_free(jev_report_raw_t *raw) {
    if (!raw) return;
    free(raw->stdout_text);
    free(raw->stderr_text);
    raw->stdout_text = NULL;
    raw->stdout_len = 0u;
    raw->stderr_text = NULL;
    raw->stderr_len = 0u;
    raw->code = 0;
    raw->flags = 0u;
}

void jev_report_free(jev_report_t *r) {
    if (!r) return;
    free(r->stdout_text);
    free(r->stderr_text);
    r->stdout_text = NULL;
    r->stdout_len = 0u;
    r->stderr_text = NULL;
    r->stderr_len = 0u;
    r->code = 0;
    r->timed_out = false;
    r->cancelled = false;
    r->stdout_cut = false;
    r->stderr_cut = false;
}

jev_report_t jev_report_decode(jev_report_raw_t raw) {
    jev_report_t r;
    r.stdout_text = raw.stdout_text ? raw.stdout_text : jev_xstrndup("", 0u);
    r.stdout_len = raw.stdout_text ? raw.stdout_len : 0u;
    r.stderr_text = raw.stderr_text ? raw.stderr_text : jev_xstrndup("", 0u);
    r.stderr_len = raw.stderr_text ? raw.stderr_len : 0u;
    r.code = raw.code;
    r.timed_out = (raw.flags & JEV_REPORT_TIMED_OUT) != 0u;
    r.cancelled = (raw.flags & JEV_REPORT_CANCELLED) != 0u;
    r.stdout_cut = (raw.flags & JEV_REPORT_STDOUT_CUT) != 0u;
    r.stderr_cut = (raw.flags & JEV_REPORT_STDERR_CUT) != 0u;
    return r;
}

jev_report_t jev_report_decode_copy(int32_t code, uint32_t flags,
                                    const char *stdout_ptr, size_t stdout_len,
                                    const char *stderr_ptr, size_t stderr_len) {
    jev_report_raw_t raw;
    raw.stdout_text = jev_xstrndup(stdout_ptr ? stdout_ptr : "", stdout_ptr ? stdout_len : 0u);
    raw.stdout_len = stdout_ptr ? stdout_len : 0u;
    raw.stderr_text = jev_xstrndup(stderr_ptr ? stderr_ptr : "", stderr_ptr ? stderr_len : 0u);
    raw.stderr_len = stderr_ptr ? stderr_len : 0u;
    raw.code = code;
    raw.flags = flags;
    return jev_report_decode(raw);
}

const char *jev_report_state(int32_t code, bool timed_out, bool cancelled) {
    if (timed_out) {
        return "timed_out";
    }
    if (cancelled) {
        return "cancelled";
    }
    if (code == 0) {
        return "exited";
    }
    return "failed";
}

void jev_report_show_into(jev_buf_t *out, const jev_report_t *r) {
    const char *st = jev_report_state(r->code, r->timed_out, r->cancelled);
    jev_str_t st_v = jev_str_c(st);
    jev_buf_append_c(out, "{\"schemaVersion\":1,\"state\":");
    jev_print_quote_into(out, st_v.ptr, st_v.len);
    jev_buf_append_c(out, ",\"exitCode\":");
    jev_buf_append_i64(out, (int64_t)r->code);
    jev_buf_append_c(out, ",\"timedOut\":");
    jev_buf_append_c(out, jev_print_bool(r->timed_out));
    jev_buf_append_c(out, ",\"cancelled\":");
    jev_buf_append_c(out, jev_print_bool(r->cancelled));
    jev_buf_append_c(out, ",\"stdout\":");
    jev_print_quote_into(out, r->stdout_text ? r->stdout_text : "", r->stdout_len);
    jev_buf_append_c(out, ",\"stderr\":");
    jev_print_quote_into(out, r->stderr_text ? r->stderr_text : "", r->stderr_len);
    jev_buf_append_c(out, ",\"truncated\":{\"stdout\":");
    jev_buf_append_c(out, jev_print_bool(r->stdout_cut));
    jev_buf_append_c(out, ",\"stderr\":");
    jev_buf_append_c(out, jev_print_bool(r->stderr_cut));
    jev_buf_append_c(out, "}}");
}

char *jev_report_show(const jev_report_t *r, size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_report_show_into(&b, r);
    return jev_buf_take(&b, out_len);
}
