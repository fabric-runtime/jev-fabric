#ifndef JEV_STORE_H
#define JEV_STORE_H

#include "jev_base.h"
#include "jev_store_core.h"

/* =========================================================================
 * Cross-Platform Private Storage Root & Job Files Driver (ISO C23)
 * Port of crates/jev-fabric/src/store/{mod,unix,win}.rs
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

#define JEV_STORE_NAME          ".jev-fabric-store.json"
#define JEV_STORE_FAILED        "native private job operation failed"
#define JEV_STORE_ID_LEN        ((size_t)32u)
#define JEV_STORE_LEAF_MAX      ((size_t)64u)
#define JEV_STORE_TEXT_MAX      ((size_t)1048576u)
#define JEV_STORE_JOBS_MAX      ((size_t)4096u)
#define JEV_STORE_MAX           ((size_t)4096u)
#define JEV_STORE_DIRECTORY_MAX ((size_t)4096u)

/* Kernel-owned advisory lease handle (mirrors Rust store::LeaseHandle). */
typedef struct jev_lease {
    jev_fd_t fd;
} jev_lease_t;

void jev_lease_release(jev_lease_t *lease);

/* Cross-platform OS file handle helpers (for spool/pipe/session callers). */
void jev_fd_close(jev_fd_t fd);
bool jev_fd_read_at(jev_fd_t fd, uint64_t offset, uint8_t *buf, size_t len,
                    size_t *out_read, jev_err_t *err);
bool jev_fd_write_at(jev_fd_t fd, uint64_t offset, const uint8_t *data, size_t len,
                     jev_err_t *err);
bool jev_fd_write_all(jev_fd_t fd, const uint8_t *data, size_t len, jev_err_t *err);
bool jev_fd_read_some(jev_fd_t fd, uint8_t *buf, size_t cap,
                      size_t *out_read, jev_err_t *err);
bool jev_fd_size(jev_fd_t fd, uint64_t *out_size, jev_err_t *err);

/* Process & time utilities (store/mod.rs + store/{unix,win}.rs). */
char *jev_store_clock_ms(size_t *out_len);
bool jev_store_self_path(char **out_path, size_t *out_len, jev_err_t *err);
char *jev_store_parent_pid(size_t *out_len);
bool jev_store_is_id(const char *s, size_t len);

/* Storage home format marker & adoption policy.
 * When has_home is false, the default ".jev-fabric-native" root is used
 * (and a 0600 ".gitignore" containing "*\n" is created if newly created). */
bool jev_store_answer_at(const char *home, size_t home_len, bool has_home,
                         char **out_answer, size_t *out_len, jev_err_t *err);
bool jev_store_adopt_marker_at(const char *home, size_t home_len, bool has_home,
                               const char *text, size_t text_len,
                               char **out_status, size_t *out_len, jev_err_t *err);
bool jev_store_attempt_at(const char *home, size_t home_len, bool has_home,
                          bool mutating, jev_err_t *err);
bool jev_store_attempt(bool mutating, jev_err_t *err);

/* Job lifecycle, files, leases, spools, input queue & detached spawning. */
bool jev_store_make(size_t max_jobs, char **out_id, size_t *out_len, jev_err_t *err);
bool jev_store_put(const char *id, size_t id_len,
                   const char *name, size_t name_len,
                   const char *text, size_t text_len,
                   jev_err_t *err);
bool jev_store_claim(const char *id, size_t id_len, jev_err_t *err);
bool jev_store_hold(const char *id, size_t id_len, jev_lease_t *out_lease, jev_err_t *err);
bool jev_store_open_spool(const char *id, size_t id_len,
                          const char *name, size_t name_len,
                          bool writing, jev_fd_t *out_fd, jev_err_t *err);
bool jev_store_reopen_spool_write(const char *id, size_t id_len,
                                  const char *name, size_t name_len,
                                  jev_fd_t *out_fd, jev_err_t *err);
bool jev_store_present_in_job(const char *id, size_t id_len,
                              const char *name, size_t name_len);
bool jev_store_spawn_detached(const char *const *argv,
                              const size_t *arg_lens,
                              size_t argc,
                              jev_err_t *err);
bool jev_store_enqueue(const char *id, size_t id_len,
                       const char *text, size_t text_len,
                       bool close_after, size_t limit,
                       size_t *out_queued, jev_err_t *err);
bool jev_store_dequeue(const char *id, size_t id_len,
                       size_t limit,
                       uint8_t **out_bytes, size_t *out_len,
                       jev_err_t *err);
bool jev_store_remove_job(const char *id, size_t id_len, jev_err_t *err);
bool jev_store_directory(const char *path, size_t path_len, jev_err_t *err);
bool jev_store_list_ids(size_t max_ids,
                        jev_strvec_t *out_ids,
                        bool *out_truncated,
                        jev_err_t *err);
bool jev_store_read_job_file(const char *id, size_t id_len,
                             const char *name, size_t name_len,
                             size_t limit,
                             char **out_text, size_t *out_len,
                             jev_err_t *err);
bool jev_store_probe_lease(const char *id, size_t id_len,
                           bool *out_locked, jev_err_t *err);

#endif /* JEV_STORE_H */
