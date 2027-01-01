#ifndef JEV_MONITOR_H
#define JEV_MONITOR_H

#include "jev_base.h"
#include "jev_monitor_core.h"

#include <stdatomic.h>

/* =========================================================================
 * Bounded Watch / Monitor Driver (ISO C23)
 * Port of crates/jev-fabric/src/monitor.rs
 * ========================================================================= */

typedef void (*jev_monitor_out_cb)(const char *line, size_t len, void *ctx);

bool jev_monitor_watch(const char *id, size_t id_len,
                       const char *ms, size_t ms_len,
                       const char *literal, size_t literal_len,
                       jev_monitor_out_cb out_cb, void *out_ctx,
                       const atomic_bool *cancel,
                       jev_err_t *err);

bool jev_monitor_command(const char *const *args, const size_t *arg_lens, size_t argc,
                         jev_monitor_out_cb out_cb, void *out_ctx,
                         const atomic_bool *cancel,
                         jev_err_t *err);

#endif /* JEV_MONITOR_H */
