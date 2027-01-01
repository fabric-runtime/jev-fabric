#ifndef JEV_DECISION_MATH_H
#define JEV_DECISION_MATH_H

#include "jev_base.h"

void jev_math_g17(double value, jev_buf_t *out);
bool jev_decision_math_statistics(const char *temperature, size_t temp_len,
                                  const char *values, size_t values_len,
                                  jev_buf_t *out, jev_err_t *err);

#endif /* JEV_DECISION_MATH_H */
