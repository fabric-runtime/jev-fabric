#ifndef JEV_TIME_CORE_H
#define JEV_TIME_CORE_H

#include "jev_base.h"

#define JEV_TIME_WORK_DEFAULT  UINT64_C(3600000)
#define JEV_TIME_JEV_DEFAULT   UINT64_C(30000)
#define JEV_TIME_WAIT_DEFAULT  UINT64_C(30000)
#define JEV_TIME_WATCH_DEFAULT UINT64_C(5000)
#define JEV_TIME_JOB_MAX       UINT64_C(86400000)

#define JEV_TIME_TIMEOUT_ERROR "timeout must be an integer within the operation limit"

typedef struct jev_time_budget {
    uint64_t started;
    uint64_t duration;
} jev_time_budget_t;

bool jev_time_read_u32(const char *s, size_t len, uint32_t *out);
bool jev_time_read_nat(const char *s, size_t len, uint64_t *out);
bool jev_time_parse(const char *raw, size_t len, uint64_t max_ms, uint64_t *out, jev_err_t *err);
bool jev_time_config(const char *raw, size_t len, uint64_t fallback, uint64_t max_ms,
                     uint64_t *out, jev_err_t *err);
uint64_t jev_time_sub(uint64_t a, uint64_t b);
uint64_t jev_time_remaining(jev_time_budget_t budget, uint64_t now);
uint32_t jev_time_cap(uint64_t left, uint64_t local);

#endif /* JEV_TIME_CORE_H */
