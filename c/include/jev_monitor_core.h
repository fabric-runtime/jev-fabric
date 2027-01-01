#ifndef JEV_MONITOR_CORE_H
#define JEV_MONITOR_CORE_H

#include "jev_base.h"
#include "jev_codec.h"

/* =========================================================================
 * Bounded Watch / Monitor Policy (port of crates/jev-core/src/monitor.rs)
 * ========================================================================= */

#define JEV_MONITOR_LINE_MAX     ((size_t)4096u)
#define JEV_MONITOR_BATCH_MAX    ((size_t)32u)
#define JEV_MONITOR_TOTAL_MAX    ((size_t)1024u)
#define JEV_MONITOR_DURATION_MAX UINT32_C(300000)
#define JEV_MONITOR_LITERAL_MAX  ((size_t)256u)
#define JEV_MONITOR_USAGE \
    "usage: watch <id> <duration-ms> <literal>; duration 1..300000, literal 1..256 chars"

typedef struct jev_monitor_line {
    char *text;
    size_t text_len;
    bool clipped;
    uint8_t _pad[7];
} jev_monitor_line_t;

typedef struct jev_monitor_linevec {
    jev_monitor_line_t *items;
    size_t len;
    size_t cap;
} jev_monitor_linevec_t;

typedef struct jev_monitor_frame {
    char *partial;
    size_t partial_len;
    bool clipped;
    uint8_t _pad[7];
} jev_monitor_frame_t;

typedef struct jev_monitor_pending {
    jev_monitor_linevec_t lines; /* newest first */
    size_t omitted;
    size_t clipped;
} jev_monitor_pending_t;

typedef struct jev_monitor_channel {
    jev_monitor_frame_t frame;
    jev_monitor_pending_t pending;
    char *previous;
    size_t previous_len;
    size_t emitted;
    size_t batches;
    uint32_t from;
    uint32_t to;
} jev_monitor_channel_t;

typedef struct jev_monitor_model {
    jev_monitor_channel_t out;
    jev_monitor_channel_t err;
    size_t losses;
    uint32_t last;
    bool finished;
    uint8_t _pad[3];
} jev_monitor_model_t;

typedef struct jev_monitor_reading {
    char *kind;
    size_t kind_len;
    jev_json_t *data;
    uint32_t sequence;
    uint8_t _pad[4];
} jev_monitor_reading_t;

typedef struct jev_monitor_summary {
    size_t lines;
    size_t batches;
    bool finished;
    uint8_t _pad[7];
} jev_monitor_summary_t;

typedef enum jev_monitor_stop_reason {
    JEV_MONITOR_STOP_FINISHED     = 0,
    JEV_MONITOR_STOP_OUTPUT_LIMIT = 1,
    JEV_MONITOR_STOP_DEADLINE     = 2,
} jev_monitor_stop_reason_t;

typedef struct jev_monitor_decision {
    jev_monitor_stop_reason_t reason;
    bool should_stop;
    bool terminal;
    uint8_t _pad[2];
} jev_monitor_decision_t;

/* Lifecycle */
void jev_monitor_line_free(jev_monitor_line_t *l);
void jev_monitor_linevec_init(jev_monitor_linevec_t *v);
void jev_monitor_linevec_free(jev_monitor_linevec_t *v);
void jev_monitor_frame_init(jev_monitor_frame_t *f);
void jev_monitor_frame_free(jev_monitor_frame_t *f);
void jev_monitor_pending_init(jev_monitor_pending_t *p);
void jev_monitor_pending_free(jev_monitor_pending_t *p);
void jev_monitor_channel_init(jev_monitor_channel_t *c);
void jev_monitor_channel_free(jev_monitor_channel_t *c);
void jev_monitor_model_init(jev_monitor_model_t *m);
void jev_monitor_model_free(jev_monitor_model_t *m);
void jev_monitor_reading_free(jev_monitor_reading_t *r);

/* Line bounding & framing */
jev_monitor_line_t jev_monitor_bounded(const char *text, size_t text_len, bool clipped,
                                       const char *addition, size_t addition_len, size_t max_cps);
void jev_monitor_frame_chunk(const jev_monitor_frame_t *frame, const char *text, size_t text_len,
                             bool loss, size_t max_cps,
                             jev_monitor_frame_t *out_frame, jev_monitor_linevec_t *out_lines);

/* JSON formatters */
void jev_monitor_line_json_into(jev_buf_t *out, const jev_monitor_line_t *l);
char *jev_monitor_line_json(const jev_monitor_line_t *l, size_t *out_len);
void jev_monitor_batch_json_into(jev_buf_t *out, const char *stream, size_t stream_len,
                                 uint32_t from, uint32_t to, size_t omitted, size_t clipped,
                                 const jev_monitor_line_t *lines, size_t line_count);
char *jev_monitor_batch_json(const char *stream, size_t stream_len,
                             uint32_t from, uint32_t to, size_t omitted, size_t clipped,
                             const jev_monitor_line_t *lines, size_t line_count,
                             size_t *out_len);
void jev_monitor_loss_json_into(jev_buf_t *out, const char *stream, size_t stream_len,
                                const char *reason, size_t reason_len, uint64_t count);
char *jev_monitor_loss_json(const char *stream, size_t stream_len,
                            const char *reason, size_t reason_len, uint64_t count,
                            size_t *out_len);
void jev_monitor_end_json_into(jev_buf_t *out, const char *reason, size_t reason_len,
                               bool terminal, size_t lines, size_t batches,
                               size_t losses, uint64_t elapsed_ms);
char *jev_monitor_end_json(const char *reason, size_t reason_len,
                           bool terminal, size_t lines, size_t batches,
                           size_t losses, uint64_t elapsed_ms, size_t *out_len);

/* Matching, channel state & model transitions */
bool jev_monitor_limited_match(const char *text, size_t text_len,
                               const char *literal, size_t literal_len,
                               const char *previous, size_t previous_len,
                               bool allowed, char **out, size_t *out_len);
void jev_monitor_flush(const char *stream, size_t stream_len,
                       jev_monitor_channel_t *c, jev_strvec_t *outs);
void jev_monitor_push(const char *stream, size_t stream_len,
                      jev_monitor_channel_t *c, jev_monitor_line_t line,
                      uint32_t sequence, const char *literal, size_t literal_len,
                      size_t batch, jev_strvec_t *outs);
void jev_monitor_feed(const char *stream, size_t stream_len,
                      jev_monitor_channel_t *c, const char *text, size_t text_len,
                      uint32_t sequence, const char *literal, size_t literal_len,
                      size_t batch, bool loss, jev_strvec_t *outs);

bool jev_monitor_read_event(const char *line, size_t line_len, jev_monitor_reading_t *out);
void jev_monitor_consume_line(const char *line, size_t line_len,
                              jev_monitor_model_t *m, const char *literal, size_t literal_len,
                              size_t batch, jev_strvec_t *outs);
void jev_monitor_consume(const char *const *lines, const size_t *lens, size_t count,
                         jev_monitor_model_t *m, const char *literal, size_t literal_len,
                         size_t batch, jev_strvec_t *outs);
void jev_monitor_drain(jev_monitor_model_t *m, const char *literal, size_t literal_len,
                       bool terminal, jev_strvec_t *outs);

/* Summary, validation & stopping policy */
jev_monitor_summary_t jev_monitor_summarize(const jev_monitor_model_t *m);
bool jev_monitor_validate(const char *ms, size_t ms_len,
                          const char *literal, size_t literal_len, uint32_t *out_ms);
uint32_t jev_monitor_fuel(uint32_t duration);
const char *jev_monitor_stop_reason_str(jev_monitor_stop_reason_t reason);
jev_monitor_decision_t jev_monitor_decide(const jev_monitor_summary_t *s,
                                          const char *receipt, size_t receipt_len,
                                          uint64_t elapsed_ms, uint64_t duration_ms);

#endif /* JEV_MONITOR_CORE_H */
