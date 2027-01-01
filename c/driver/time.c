#include "jev_time.h"
#include "jev_time_core.h"

#include <stdlib.h>
#include <string.h>

bool jev_time_env_setting(const char *name, uint64_t fallback, uint64_t max_ms,
                          uint64_t *out, jev_err_t *err) {
    const char *raw = name ? getenv(name) : NULL;
    if (!raw) raw = "";
    return jev_time_config(raw, strlen(raw), fallback, max_ms, out, err);
}

bool jev_time_work(uint64_t *out, jev_err_t *err) {
    return jev_time_env_setting("JEV_FABRIC_TIMEOUT_MS", JEV_TIME_WORK_DEFAULT,
                                JEV_DRIVER_MAX_TIMEOUT, out, err);
}

bool jev_time_jev(uint64_t *out, jev_err_t *err) {
    return jev_time_env_setting("JEV_FABRIC_JEV_TIMEOUT_MS", JEV_TIME_JEV_DEFAULT,
                                JEV_DRIVER_MAX_TIMEOUT, out, err);
}

bool jev_time_wait(uint64_t *out, jev_err_t *err) {
    return jev_time_env_setting("JEV_FABRIC_WAIT_MS", JEV_TIME_WAIT_DEFAULT,
                                JEV_DRIVER_MAX_TIMEOUT, out, err);
}

bool jev_time_watch(uint64_t *out, jev_err_t *err) {
    return jev_time_env_setting("JEV_FABRIC_WATCH_MS", JEV_TIME_WATCH_DEFAULT,
                                UINT64_C(300000), out, err);
}
