#ifndef JEV_TIME_H
#define JEV_TIME_H

#include "jev_base.h"

#define JEV_DRIVER_MAX_TIMEOUT UINT64_C(3600000)

bool jev_time_env_setting(const char *name, uint64_t fallback, uint64_t max_ms,
                          uint64_t *out, jev_err_t *err);
bool jev_time_work(uint64_t *out, jev_err_t *err);
bool jev_time_jev(uint64_t *out, jev_err_t *err);
bool jev_time_wait(uint64_t *out, jev_err_t *err);
bool jev_time_watch(uint64_t *out, jev_err_t *err);

#endif /* JEV_TIME_H */
