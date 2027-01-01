#ifndef JEV_REPORT_H
#define JEV_REPORT_H

#include "jev_base.h"

/* =========================================================================
 * Process Execution Report (port of crates/jev-core/src/report.rs)
 * ========================================================================= */

#define JEV_REPORT_TIMED_OUT  UINT32_C(1)
#define JEV_REPORT_STDOUT_CUT UINT32_C(2)
#define JEV_REPORT_STDERR_CUT UINT32_C(4)
#define JEV_REPORT_CANCELLED  UINT32_C(8)

typedef struct jev_report_raw {
    char *stdout_text;
    size_t stdout_len;
    char *stderr_text;
    size_t stderr_len;
    int32_t code;
    uint32_t flags;
} jev_report_raw_t;

typedef struct jev_report {
    char *stdout_text;
    size_t stdout_len;
    char *stderr_text;
    size_t stderr_len;
    int32_t code;
    bool timed_out;
    bool cancelled;
    bool stdout_cut;
    bool stderr_cut;
} jev_report_t;

void jev_report_raw_free(jev_report_raw_t *raw);
void jev_report_free(jev_report_t *r);

/* Consumes ownership of raw.stdout_text and raw.stderr_text. */
jev_report_t jev_report_decode(jev_report_raw_t raw);

/* Allocates copies of stdout and stderr buffers. */
jev_report_t jev_report_decode_copy(int32_t code, uint32_t flags,
                                    const char *stdout_ptr, size_t stdout_len,
                                    const char *stderr_ptr, size_t stderr_len);

const char *jev_report_state(int32_t code, bool timed_out, bool cancelled);

void jev_report_show_into(jev_buf_t *out, const jev_report_t *r);
char *jev_report_show(const jev_report_t *r, size_t *out_len);

#endif /* JEV_REPORT_H */
