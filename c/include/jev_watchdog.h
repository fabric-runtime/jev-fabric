#ifndef JEV_WATCHDOG_H
#define JEV_WATCHDOG_H

#include "jev_base.h"

/* =========================================================================
 * Owner Crash Watchdog Driver (ISO C23)
 * Port of crates/jev-fabric/src/watchdog.rs
 * ========================================================================= */

typedef struct jev_watchdog jev_watchdog_t;

jev_watchdog_t *jev_watchdog_new(const char *const *reaper_argv,
                                 const size_t *reaper_lens,
                                 size_t reaper_argc);

void jev_watchdog_add(jev_watchdog_t *wd, uint32_t pgid,
                      const char *dir, size_t dir_len);

void jev_watchdog_remove(jev_watchdog_t *wd, uint32_t pgid,
                         const char *dir, size_t dir_len);

void jev_watchdog_close(jev_watchdog_t *wd);

void jev_watchdog_free(jev_watchdog_t *wd);

#endif /* JEV_WATCHDOG_H */
