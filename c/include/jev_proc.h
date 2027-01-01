#ifndef JEV_PROC_H
#define JEV_PROC_H

#include "jev_base.h"
#include "jev_report.h"
#include "jev_spool_core.h"

#include <stdatomic.h>

/* =========================================================================
 * Cross-Platform OS Process-Tree Supervisor (ISO C23)
 * Port of crates/jev-fabric/src/proc/{mod,unix,win}.rs
 * All structs ordered largest-alignment-first for zero -Wpadded warnings.
 * ========================================================================= */

#ifndef JEV_FD_T_DEFINED
#define JEV_FD_T_DEFINED
typedef intptr_t jev_fd_t;
#define JEV_INVALID_FD ((jev_fd_t)-1)
static inline bool jev_fd_valid(jev_fd_t fd) {
#if defined(_WIN32)
    return fd != (jev_fd_t)0 && fd != JEV_INVALID_FD;
#else
    return fd >= (jev_fd_t)0;
#endif
}
#endif

#define JEV_PROC_TAIL               ((size_t)32768u)
#define JEV_PROC_SPOOL_LIMIT        ((size_t)1048576u)
#define JEV_PROC_RING               UINT64_C(1048576)
#define JEV_PROC_RING_HEAD          UINT64_C(16)
#define JEV_PROC_TIMEOUT_MAX_MS     UINT64_C(3600000)
#define JEV_PROC_JOB_TIMEOUT_MAX_MS UINT64_C(86400000)
#define JEV_PROC_FAILED             "native subprocess request failed"

typedef struct jev_env_pair {
    const char *key;
    const char *value;
} jev_env_pair_t;

/* Raw byte capture result (mirrors Rust jev_core::report::Raw<Vec<u8>>). */
typedef struct jev_proc_raw {
    uint8_t *stdout_bytes;
    size_t stdout_len;
    uint8_t *stderr_bytes;
    size_t stderr_len;
    int32_t code;
    uint32_t flags;
} jev_proc_raw_t;

void jev_proc_raw_free(jev_proc_raw_t *raw);

typedef void (*jev_proc_output_cb)(void *ctx);
typedef void (*jev_proc_spawn_cb)(uint32_t pid, void *ctx);

/* Supervision options (mirrors Rust proc::Supervise).
 * Note: stdin_file, log_out, and log_err are CONSUMED (closed) by
 * jev_proc_supervise_bytes on both success and failure, and reset to
 * JEV_INVALID_FD inside *s. Set unused handles to JEV_INVALID_FD. */
typedef struct jev_supervise {
    const char *const *argv;
    const size_t *arg_lens;      /* optional; if NULL, strlen(argv[i]) is used */
    size_t argc;
    const uint8_t *input;
    size_t input_len;
    const char *cwd;
    size_t cwd_len;
    const jev_env_pair_t *env;   /* used when has_env is true */
    size_t env_count;
    atomic_bool *cancel_flag;    /* optional external cancellation flag */
    jev_proc_output_cb on_output;
    void *on_output_ctx;
    jev_proc_spawn_cb on_spawn;
    void *on_spawn_ctx;
    uint64_t timeout_ms;
    uint64_t timeout_max;
    uint64_t ring_bytes;
    size_t limit;
    jev_fd_t stdin_file;
    jev_fd_t log_out;
    jev_fd_t log_err;
    int32_t cancelled_as;        /* used when has_cancelled_as is true */
    bool has_cancelled_as;
    bool inherit_stdin;
    bool rolling;
    bool session;
    bool has_env;
    bool bytes_input;
    uint8_t _pad[6];
} jev_supervise_t;

/* Initialize *s to defaults matching Rust Supervise::simple(argv, timeout_ms). */
void jev_supervise_init(jev_supervise_t *s,
                        const char *const *argv,
                        size_t argc,
                        uint64_t timeout_ms);

/* Signal / console-ctrl scope & pipe helpers. */
void jev_proc_install_signal_scope(void);
void jev_proc_cancel_scope(void);
bool jev_proc_launchable(void);
bool jev_proc_stdin_available(void);
bool jev_proc_create_pipe(jev_fd_t *out_r, jev_fd_t *out_w, jev_err_t *err);

/* Core process-group / Job-Object supervisor. */
bool jev_proc_supervise_bytes(jev_supervise_t *s,
                              jev_proc_raw_t *out,
                              jev_err_t *err);

/* Convenience wrappers matching Rust proc::run_in and proc::capture. */
bool jev_proc_run_in(const char *const *argv,
                     const size_t *arg_lens,
                     size_t argc,
                     const char *input,
                     size_t input_len,
                     uint64_t timeout_ms,
                     bool inherit_stdin,
                     const char *cwd,
                     size_t cwd_len,
                     jev_report_t *out,
                     jev_err_t *err);

bool jev_proc_capture(const char *const *argv,
                      const size_t *arg_lens,
                      size_t argc,
                      const uint8_t *input,
                      size_t input_len,
                      uint64_t timeout_ms,
                      size_t limit,
                      const jev_env_pair_t *env,
                      size_t env_count,
                      bool has_env,
                      atomic_bool *cancel_flag,
                      jev_proc_raw_t *out,
                      jev_err_t *err);

#endif /* JEV_PROC_H */
