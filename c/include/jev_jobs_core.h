#ifndef JEV_JOBS_CORE_H
#define JEV_JOBS_CORE_H

#include "jev_base.h"
#include "jev_codec.h"

/* =========================================================================
 * Durable & Session Job Policy (port of crates/jev-core/src/jobs.rs)
 * ========================================================================= */

#define JEV_JOBS_USAGE \
    "usage: start <timeout-ms> <command> [args...] | status <id> | events <id> [after-sequence] | " \
    "wait <id> <wait-timeout-ms> | stop <id> | follow <timeout-ms> <id> [after-sequence] | list | " \
    "write <id> (--stdin | -- text...) | close-input <id> | read [--wait-ms N] [--base64] <id> <stdout|stderr> [offset] [max]"

#define JEV_JOBS_META_LIMIT     ((size_t)4096u)
#define JEV_JOBS_SPOOL_LIMIT    ((size_t)1048576u)
#define JEV_JOBS_LABEL_MAX      ((size_t)120u)
#define JEV_JOBS_LABEL_ERROR    "label must be 1..120 printable characters on one line"
#define JEV_JOBS_QUEUE_MAX      ((size_t)1048576u)
#define JEV_JOBS_RING_SIZE      ((size_t)64u)
#define JEV_JOBS_WORKER_ARG_MAX ((size_t)4096u)

#define JEV_JOBS_SAVE_INTERVAL  UINT32_C(4)
#define JEV_JOBS_TICK_MS        UINT64_C(25)
#define JEV_JOBS_REST_MAX_MS    UINT64_C(100)
#define JEV_JOBS_QUIET_MAX      UINT32_C(2)

typedef struct jev_jobs_entry {
    char *id;
    size_t id_len;
    char *state;
    size_t state_len;
    char *label;
    size_t label_len;
    char *started;
    size_t started_len;
    char *exit_code;
    size_t exit_code_len;
    bool session;
    uint8_t _pad[7];
} jev_jobs_entry_t;

typedef enum jev_jobs_probe_kind {
    JEV_JOBS_PROBE_SKIP  = 0,
    JEV_JOBS_PROBE_KNOWN = 1,
    JEV_JOBS_PROBE_LEASE = 2,
} jev_jobs_probe_kind_t;

typedef struct jev_jobs_probe {
    jev_jobs_entry_t entry;
    char *lease_meta;
    size_t lease_meta_len;
    jev_jobs_probe_kind_t kind;
    uint8_t _pad[4];
} jev_jobs_probe_t;

typedef enum jev_jobs_follow_decision {
    JEV_JOBS_FOLLOW_CONTINUE = 0,
    JEV_JOBS_FOLLOW_FINISHED = 1,
    JEV_JOBS_FOLLOW_EXPIRED  = 2,
} jev_jobs_follow_decision_t;

typedef struct jev_jobs_queue {
    uint8_t *bytes;
    size_t len;
    bool closed;
    uint8_t _pad[7];
} jev_jobs_queue_t;

typedef struct jev_jobs_read_plan {
    char *id;
    size_t id_len;
    char *stream;
    size_t stream_len;
    uint64_t offset;
    uint64_t max_bytes;
    uint64_t wait_ms;
    bool base64;
    uint8_t _pad[7];
} jev_jobs_read_plan_t;

typedef struct jev_jobs_ring {
    jev_strvec_t newest; /* index 0 is newest, capped at JEV_JOBS_RING_SIZE */
    uint32_t next;
    uint8_t _pad[4];
} jev_jobs_ring_t;

typedef struct jev_jobs_pending {
    uint32_t age;
    uint32_t quiet;
    bool unsaved;
    uint8_t _pad[3];
} jev_jobs_pending_t;

/* Labels */
bool jev_jobs_printable(uint32_t code);
bool jev_jobs_label_checked(const char *text, size_t len,
                            char **out, size_t *out_len, jev_err_t *err);
bool jev_jobs_optional_label(const char *text, size_t len,
                             char **out, size_t *out_len, jev_err_t *err);
void jev_jobs_label_field_into(jev_buf_t *out, const char *label, size_t len);

/* Metadata & receipts */
void jev_jobs_meta_into(jev_buf_t *out,
                        const char *label, size_t label_len,
                        const char *started, size_t started_len,
                        const char *lifetime, size_t lifetime_len,
                        bool interactive);
void jev_jobs_meta_with_spool_into(jev_buf_t *out,
                                   const char *label, size_t label_len,
                                   const char *started, size_t started_len,
                                   const char *lifetime, size_t lifetime_len,
                                   bool interactive, uint64_t spool_bytes);
char *jev_jobs_meta(const char *label, size_t label_len,
                    const char *started, size_t started_len,
                    const char *lifetime, size_t lifetime_len,
                    bool interactive, size_t *out_len);
char *jev_jobs_meta_with_spool(const char *label, size_t label_len,
                               const char *started, size_t started_len,
                               const char *lifetime, size_t lifetime_len,
                               bool interactive, uint64_t spool_bytes, size_t *out_len);

jev_json_t *jev_jobs_document(const char *text, size_t len);
uint64_t jev_jobs_meta_spool_limit(const char *m, size_t len);
char *jev_jobs_meta_label(const char *m, size_t len, size_t *out_len);
const char *jev_jobs_meta_lifetime(const char *m, size_t len);
bool jev_jobs_is_session(const char *m, size_t len);
bool jev_jobs_meta_interactive(const char *m, size_t len);

void jev_jobs_public_id_into(jev_buf_t *out, const char *id, size_t id_len,
                             const char *m, size_t m_len);
char *jev_jobs_public_id(const char *id, size_t id_len,
                         const char *m, size_t m_len, size_t *out_len);
void jev_jobs_identity_into(jev_buf_t *out, const char *id, size_t id_len,
                            const char *m, size_t m_len);
void jev_jobs_with_id_into(jev_buf_t *out, const char *id, size_t id_len,
                           const char *m, size_t m_len,
                           const char *receipt, size_t receipt_len);
char *jev_jobs_with_id(const char *id, size_t id_len,
                       const char *m, size_t m_len,
                       const char *receipt, size_t receipt_len, size_t *out_len);
char *jev_jobs_failed(const char *id, size_t id_len,
                      const char *m, size_t m_len,
                      const char *message, size_t message_len, size_t *out_len);
char *jev_jobs_running(const char *id, size_t id_len,
                       const char *m, size_t m_len, size_t *out_len);
char *jev_jobs_receipt_state(const char *receipt, size_t receipt_len, size_t *out_len);

/* Listing & classification */
void jev_jobs_entry_free(jev_jobs_entry_t *e);
void jev_jobs_probe_free(jev_jobs_probe_t *p);
jev_jobs_entry_t jev_jobs_settled(const char *id, size_t id_len,
                                  const char *m, size_t m_len,
                                  const char *receipt, size_t receipt_len);
jev_jobs_entry_t jev_jobs_unsettled(const char *id, size_t id_len,
                                    const char *m, size_t m_len,
                                    const char *state, size_t state_len,
                                    const char *exit_code, size_t exit_code_len);
jev_jobs_probe_t jev_jobs_classify(const char *id, size_t id_len,
                                   bool m_ok, const char *m, size_t m_len,
                                   bool receipt_ok, const char *receipt, size_t receipt_len,
                                   bool ready_ok, const char *ready, size_t ready_len,
                                   bool sessions);
bool jev_jobs_dead(const char *id, size_t id_len,
                   const char *m, size_t m_len,
                   bool receipt_ok, const char *receipt, size_t receipt_len,
                   jev_jobs_entry_t *out);
uint64_t jev_jobs_started_at(const jev_jobs_entry_t *e);
void jev_jobs_entry_json_into(jev_buf_t *out, const jev_jobs_entry_t *e);
char *jev_jobs_entry_json(const jev_jobs_entry_t *e, size_t *out_len);
void jev_jobs_list_json_into(jev_buf_t *out, const jev_jobs_entry_t *entries, size_t count,
                             bool truncated);
char *jev_jobs_list_json(const jev_jobs_entry_t *entries, size_t count,
                         bool truncated, size_t *out_len);

/* Follow */
bool jev_jobs_sequence(const char *line, size_t len, uint32_t *out);
bool jev_jobs_pending_events(const char *const *lines, const size_t *lens, size_t count,
                             uint32_t after);
void jev_jobs_loss_json_into(jev_buf_t *out, uint32_t after, uint32_t next);
char *jev_jobs_loss_json(uint32_t after, uint32_t next, size_t *out_len);
void jev_jobs_end_json_into(jev_buf_t *out, const char *reason, size_t reason_len,
                            uint32_t next, const char *receipt, size_t receipt_len);
char *jev_jobs_end_json(const char *reason, size_t reason_len,
                        uint32_t next, const char *receipt, size_t receipt_len, size_t *out_len);
uint32_t jev_jobs_follow_line(const char *line, size_t len, uint32_t cursor, jev_strvec_t *outs);
uint32_t jev_jobs_follow(const char *const *lines, const size_t *lens, size_t count,
                         uint32_t cursor, jev_strvec_t *outs);
uint64_t jev_jobs_follow_fuel(uint64_t duration);
const char *jev_jobs_follow_decision_str(jev_jobs_follow_decision_t d);
jev_jobs_follow_decision_t jev_jobs_follow_decision(bool finished, bool expired);

/* Interactive input queue & read plan */
bool jev_jobs_admit(bool closed, size_t total, size_t max_bytes);
jev_jobs_queue_t jev_jobs_taken_bytes(const uint8_t *raw, size_t len);
void jev_jobs_queue_free(jev_jobs_queue_t *q);
void jev_jobs_write_json_into(jev_buf_t *out, const char *id, size_t id_len,
                              size_t written, bool closed);
char *jev_jobs_write_json(const char *id, size_t id_len,
                          size_t written, bool closed, size_t *out_len);

void jev_jobs_read_plan_free(jev_jobs_read_plan_t *p);
bool jev_jobs_read_plan(const char *const *args, const size_t *lens, size_t argc,
                        jev_jobs_read_plan_t *out, jev_err_t *err);

/* Event ring & save cadence */
void jev_jobs_ring_init(jev_jobs_ring_t *r);
void jev_jobs_ring_free(jev_jobs_ring_t *r);
void jev_jobs_ring_event(jev_jobs_ring_t *r, const char *kind, size_t kind_len,
                         const char *data, size_t data_len);
void jev_jobs_ring_lines_into(jev_buf_t *out, const jev_jobs_ring_t *r);
char *jev_jobs_ring_lines(const jev_jobs_ring_t *r, size_t *out_len);
void jev_jobs_started_ring(const char *id, size_t id_len,
                           const char *m, size_t m_len, jev_jobs_ring_t *out);
bool jev_jobs_reaches_worker(const char *const *argv, const size_t *lens, size_t argc);

jev_jobs_pending_t jev_jobs_first_pending(void);
bool jev_jobs_save_due(jev_jobs_pending_t p, bool changed, bool finished);
jev_jobs_pending_t jev_jobs_after_tick(jev_jobs_pending_t p, bool changed, bool saved);
uint64_t jev_jobs_rest_ms(jev_jobs_pending_t p);
bool jev_jobs_rest_for(jev_jobs_pending_t p, bool announced, uint64_t *out_ms);
uint64_t jev_jobs_poll_delay(size_t n);
uint32_t jev_jobs_control_fuel(uint64_t timeout);

#endif /* JEV_JOBS_CORE_H */
