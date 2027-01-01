#ifndef JEV_SESSION_H
#define JEV_SESSION_H

#include "jev_base.h"
#include "jev_store.h"

/* =========================================================================
 * In-Process Supervision of `serve` Session Children & Crash Reaper (ISO C23)
 * Port of crates/jev-fabric/src/session.rs
 * All structs ordered largest-alignment-first for zero -Wpadded warnings.
 * ========================================================================= */

typedef void (*jev_session_pid_cb)(uint32_t pid, void *ctx);
typedef void (*jev_session_ended_cb)(bool published, void *ctx);

typedef struct jev_session_hooks {
    jev_session_pid_cb spawned;
    void *spawned_ctx;
    jev_session_pid_cb reaped;
    void *reaped_ctx;
    jev_session_ended_cb ended;
    void *ended_ctx;
} jev_session_hooks_t;

typedef struct jev_session_child jev_session_child_t;

jev_session_child_t *jev_session_child_ref(jev_session_child_t *child);
void jev_session_child_unref(jev_session_child_t *child);
void jev_session_child_stop(jev_session_child_t *child);

/* Transfers ownership of the stdin pipe write end to caller (sets internal fd to JEV_INVALID_FD). */
jev_fd_t jev_session_child_take_input(jev_session_child_t *child);

jev_str_t jev_session_child_dir(const jev_session_child_t *child);

/* Returns true on success: *out_child is non-NULL if started, or NULL if not_started.
 * Returns false on hard error and populates *err. */
bool jev_session_start(const char *dir, size_t dir_len,
                       const char *meta, size_t meta_len,
                       const char *const *argv, const size_t *arg_lens, size_t argc,
                       uint64_t lifetime_ms,
                       const char *cwd, size_t cwd_len,
                       bool pipe_stdin,
                       const jev_session_hooks_t *hooks,
                       jev_session_child_t **out_child,
                       jev_err_t *err);

/* Crash reaper entrypoint (`<self> --RTS __session-reaper <dir>...`). */
int32_t jev_session_reaper_main(const char *const *dirs, const size_t *dir_lens, size_t count);

#endif /* JEV_SESSION_H */
