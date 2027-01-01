#include "jev_decision_math.h"
#include "jev_text.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool is_json_number(const char *s, size_t n) {
    if (!s || n == 0u || n > 1024u) return false;
    size_t i = 0u;
    if (s[i] == '-') {
        i++;
        if (i == n) return false;
    }
    if (s[i] == '0') {
        i++;
    } else if (s[i] >= '1' && s[i] <= '9') {
        i++;
        while (i < n && s[i] >= '0' && s[i] <= '9') i++;
    } else {
        return false;
    }
    if (i < n && s[i] == '.') {
        i++;
        if (i == n || s[i] < '0' || s[i] > '9') return false;
        while (i < n && s[i] >= '0' && s[i] <= '9') i++;
    }
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        i++;
        if (i < n && (s[i] == '+' || s[i] == '-')) i++;
        if (i == n || s[i] < '0' || s[i] > '9') return false;
        while (i < n && s[i] >= '0' && s[i] <= '9') i++;
    }
    return i == n;
}

static bool parse_number(const char *s, size_t n, double *out) {
    if (!is_json_number(s, n)) return false;
    char tmp[1025];
    memcpy(tmp, s, n);
    tmp[n] = '\0';
    char *end = NULL;
    double v = strtod(tmp, &end);
    if (!end || (size_t)(end - tmp) != n || !isfinite(v)) return false;
    *out = v;
    return true;
}

static bool nonzero_mantissa(const char *s, size_t n) {
    for (size_t i = 0u; i < n; i++) {
        if (s[i] == 'e' || s[i] == 'E') return false;
        if (s[i] >= '1' && s[i] <= '9') return true;
    }
    return false;
}

void jev_math_g17(double value, jev_buf_t *out) {
    if (value == 0.0) {
        jev_buf_push(out, '0');
        return;
    }
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "%.17g", value);
    if (n > 0) {
        jev_buf_append(out, buf, (size_t)n);
    }
}

static bool emit_double(double value, jev_buf_t *out) {
    if (!isfinite(value)) return false;
    jev_buf_t tmp;
    jev_buf_init(&tmp);
    jev_math_g17(value == 0.0 ? 0.0 : value, &tmp);
    double back = 0.0;
    bool ok = parse_number(jev_buf_cstr(&tmp), tmp.len, &back) && back == value;
    if (ok) {
        jev_buf_append(out, tmp.data, tmp.len);
    }
    jev_buf_free(&tmp);
    return ok;
}

static bool compute_stats(const char *temp, size_t temp_len,
                          const char *input, size_t input_len,
                          jev_buf_t *out) {
    if (temp_len > 1024u || input_len > 63550u) return false;
    double t = 0.0;
    if (!parse_number(temp, temp_len, &t) || !(t > 0.0)) return false;
    if (input_len == 0u) {
        jev_buf_append_c(out, "{}");
        return true;
    }

    double values[62];
    size_t n_values = 0u;
    double peak = -INFINITY;
    size_t best = 0u;

    size_t pos = 0u;
    for (;;) {
        const char *nl = (const char *)memchr(input + pos, '\n', input_len - pos);
        size_t line_end = nl ? (size_t)(nl - input) : input_len;
        size_t line_len = line_end - pos;
        const char *line = input + pos;

        if (n_values >= 62u) return false;
        if (nl == NULL && n_values > 0u && line_len == 0u) {
            return false; /* trailing empty line */
        }
        double v = 0.0;
        if (!parse_number(line, line_len, &v)) return false;
        if (v > 0.0 || (line_len > 0u && line[0] != '-' && nonzero_mantissa(line, line_len))) {
            return false;
        }
        if (v > peak) {
            peak = v;
            best = n_values;
        }
        values[n_values++] = v;

        if (!nl) break;
        pos = line_end + 1u;
    }

    if (n_values < 2u || peak <= -1e30) return false;

    double weights[62];
    double total = 0.0;
    for (size_t i = 0u; i < n_values; i++) {
        double scaled = (values[i] - peak) / t;
        if (isnan(scaled) || scaled > 0.0) return false;
        double w = isinf(scaled) ? 0.0 : exp(scaled);
        if (!isfinite(w)) return false;
        weights[i] = w;
        total += w;
    }
    if (!isfinite(total) || total <= 0.0) return false;

    jev_buf_t b;
    jev_buf_init(&b);
    jev_buf_append_c(&b, "{\"probabilities\":[");
    double score = 0.0;
    for (size_t i = 0u; i < n_values; i++) {
        if (i > 0u) jev_buf_push(&b, ',');
        double p = weights[i] / total;
        score += (double)i * p;
        if (!emit_double(p, &b)) {
            jev_buf_free(&b);
            return false;
        }
    }
    double n_f = (double)n_values;
    double confidence = (((n_f * weights[best]) / total) - 1.0) / (n_f - 1.0);
    if (confidence < 0.0) confidence = 0.0;
    if (confidence > 1.0) confidence = 1.0;

    jev_buf_append_c(&b, "],\"best\":");
    jev_buf_append_u64(&b, (uint64_t)best);
    jev_buf_append_c(&b, ",\"confidence\":");
    if (!emit_double(confidence, &b)) {
        jev_buf_free(&b);
        return false;
    }
    jev_buf_append_c(&b, ",\"score\":");
    if (!emit_double(score, &b)) {
        jev_buf_free(&b);
        return false;
    }
    jev_buf_push(&b, '}');

    if (b.len >= 8192u) {
        jev_buf_free(&b);
        return false;
    }
    jev_buf_append(out, b.data, b.len);
    jev_buf_free(&b);
    return true;
}

bool jev_decision_math_statistics(const char *temperature, size_t temp_len,
                                  const char *values, size_t values_len,
                                  jev_buf_t *out, jev_err_t *err) {
    if (!(jev_text_cp_length(temperature, temp_len) <= 1024u &&
          jev_text_cp_length(values, values_len) <= 63550u)) {
        jev_err_set(err, 22, "local math input limit");
        return false;
    }
    if (!compute_stats(temperature, temp_len, values, values_len, out)) {
        jev_err_set(err, 22, "invalid/nonfinite local probability statistics");
        return false;
    }
    return true;
}
