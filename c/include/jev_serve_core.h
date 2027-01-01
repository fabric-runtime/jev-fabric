#ifndef JEV_SERVE_CORE_H
#define JEV_SERVE_CORE_H

#include "jev_base.h"
#include "jev_codec.h"

/* =========================================================================
 * Protocol 2 Concurrent JSONL Session Policy & Hub Bookkeeping (serve.c)
 * ========================================================================= */

#define JEV_SERVE_PROTOCOL            ((uint32_t)2u)
#define JEV_SERVE_STORE_VERSION       UINT64_C(1)
#define JEV_SERVE_LINE_MAX            ((size_t)16777216u)
#define JEV_SERVE_CAPTURE_MAX         ((size_t)1048577u)
#define JEV_SERVE_ARGV_MAX            ((size_t)57u)
#define JEV_SERVE_GRACE               UINT64_C(2000)
#define JEV_SERVE_CONTROL_MAX         UINT64_C(15000)
#define JEV_SERVE_READS_MAX           ((size_t)16777216u)
#define JEV_SERVE_READ_CHUNK          ((size_t)65536u)
#define JEV_SERVE_MAX_TIMEOUT         UINT64_C(3600000)
#define JEV_SERVE_CHILDREN_MAX        ((size_t)16u)
#define JEV_SERVE_PENDING_MAX         ((size_t)64u)
#define JEV_SERVE_WORKER_GRACE        UINT64_C(5000)
#define JEV_SERVE_CONCURRENCY_DEFAULT ((uint32_t)1u)
#define JEV_SERVE_CONCURRENCY_MAX     ((uint32_t)32u)
#define JEV_SERVE_EXPIRED_CODE        ((int32_t)124)
#define JEV_SERVE_FEATURES_COUNT      ((size_t)18u)

#define JEV_SERVE_UNKNOWN_OP \
    "unknown op: use exec, start, spawn, write, closeInput, read, status, events, wait, stop, watch, list, capabilities, validate, jev, decide, validateDecision, decisionProviders, resolveDecision or cancel"

#define JEV_SERVE_EXPIRED_MSG           "serve deadline expired"
#define JEV_SERVE_UNKNOWN_CHILD_MSG     "unknown session child for this connection"
#define JEV_SERVE_TOO_MANY_CHILDREN_MSG "this connection already has 16 running session children"
#define JEV_SERVE_TOO_MANY_PENDING_MSG  "too many pending requests for this session child"
#define JEV_SERVE_CLOSED_MSG            "session child stdin is closed"
#define JEV_SERVE_GONE_MSG              "session child is no longer reading its input"
#define JEV_SERVE_NOT_STARTED_MSG       "session child did not start"

extern const char *const JEV_SERVE_FEATURES[JEV_SERVE_FEATURES_COUNT];

void jev_serve_features_json_into(jev_buf_t *out);

/* ---- Line framing ------------------------------------------------------- */

typedef struct jev_bytes {
    uint8_t *data;
    size_t len;
} jev_bytes_t;

typedef struct jev_lines {
    jev_bytes_t *items;
    size_t len;
    size_t cap;
} jev_lines_t;

void jev_lines_init(jev_lines_t *l);
void jev_lines_free(jev_lines_t *l);

typedef struct jev_framer {
    jev_buf_t pending;
    size_t size;
} jev_framer_t;

void jev_framer_init(jev_framer_t *f);
void jev_framer_free(jev_framer_t *f);
void jev_framer_frame(jev_framer_t *f, const uint8_t *bytes, size_t len, jev_lines_t *out_lines);
bool jev_framer_overflowed(const jev_framer_t *f);
void jev_framer_last(const jev_framer_t *f, jev_lines_t *out_lines);

/* ---- Session options & banner ------------------------------------------- */

bool jev_serve_deadline(bool has_raw, const char *raw, size_t len,
                        uint64_t *out_ms, jev_err_t *err);
bool jev_serve_budget(const char *const *args, size_t argc,
                      uint32_t *out_calls, uint32_t *out_tokens, jev_err_t *err);
bool jev_serve_options(const char *const *args, size_t argc,
                       uint32_t *out_concurrency, uint32_t *out_calls, uint32_t *out_tokens,
                       jev_err_t *err);

void jev_serve_banner_into(jev_buf_t *out, jev_str_t version, jev_str_t platform,
                           uint64_t timeout, uint32_t calls, uint32_t tokens);
void jev_serve_banner_with_concurrency_into(jev_buf_t *out, jev_str_t version, jev_str_t platform,
                                            uint64_t timeout, uint32_t calls, uint32_t tokens,
                                            uint32_t decision_concurrency);

/* ---- Requests ----------------------------------------------------------- */

typedef enum jev_serve_op_kind {
    JEV_OP_EXEC = 0,
    JEV_OP_START = 1,
    JEV_OP_SPAWN = 2,
    JEV_OP_STATUS = 3,
    JEV_OP_EVENTS = 4,
    JEV_OP_WAIT = 5,
    JEV_OP_STOP = 6,
    JEV_OP_WATCH = 7,
    JEV_OP_WRITE = 8,
    JEV_OP_CLOSE_INPUT = 9,
    JEV_OP_READ = 10,
    JEV_OP_LIST = 11,
    JEV_OP_CAPABILITIES = 12,
    JEV_OP_VALIDATE = 13,
    JEV_OP_DECISION_PROVIDERS = 14,
    JEV_OP_RESOLVE_DECISION = 15,
    JEV_OP_VALIDATE_DECISION = 16,
    JEV_OP_DECIDE = 17,
    JEV_OP_CANCEL = 18,
    JEV_OP_JEV = 19,
} jev_serve_op_kind_t;

typedef struct jev_serve_op {
    union {
        struct {
            jev_strvec_t argv;
            char *input;
            size_t input_len;
            char *cwd;
            uint64_t timeout;
            bool has_timeout;
            uint8_t _pad[7];
        } exec;
        struct {
            jev_strvec_t argv;
            char *label;
            char *cwd;
            uint64_t timeout;
            bool has_timeout;
            bool pipe;
            uint8_t _pad[6];
        } start;
        struct {
            jev_strvec_t argv;
            char *label;
            char *cwd;
            uint64_t timeout;
            uint64_t spool_bytes;
            bool has_timeout;
            bool pipe;
            uint8_t _pad[6];
        } spawn;
        struct {
            char *job;
        } status;
        struct {
            char *job;
            uint64_t wait;
            uint32_t after;
            bool has_wait;
            uint8_t _pad[3];
        } events;
        struct {
            char *job;
            uint64_t timeout;
            bool has_timeout;
            uint8_t _pad[7];
        } wait;
        struct {
            char *job;
        } stop;
        struct {
            char *job;
            char *literal;
            size_t literal_len;
            uint64_t timeout;
            bool has_timeout;
            uint8_t _pad[7];
        } watch;
        struct {
            char *job;
            char *text;
            size_t text_len;
        } write;
        struct {
            char *job;
        } close_input;
        struct {
            char *job;
            char *stream;
            uint64_t offset;
            uint64_t max;
            uint64_t wait;
            bool has_wait;
            bool base64;
            uint8_t _pad[6];
        } read;
        struct {
            bool sessions;
            uint8_t _pad[7];
        } list;
        struct {
            jev_json_t *request;
        } json_req;
        struct {
            jev_json_t *request;
            char *credential;
            uint64_t timeout;
            bool has_timeout;
            bool speculative;
            uint8_t _pad[6];
        } decide;
        struct {
            jev_json_t *target_id;
        } cancel;
        struct {
            jev_json_t *request;
            char *provider;
            char *credential;
            uint64_t timeout;
            bool has_timeout;
            uint8_t _pad[7];
        } jev;
    } u;
    jev_serve_op_kind_t kind;
    uint8_t _pad[4];
} jev_serve_op_t;

void jev_serve_op_free(jev_serve_op_t *op);

jev_json_t *jev_serve_id(const jev_json_t *value);
bool jev_serve_request(const jev_json_t *value, jev_serve_op_t *out, jev_err_t *err);
bool jev_serve_read_line(const uint8_t *bytes, size_t len, jev_json_t **out, jev_err_t *err);

/* ---- CLI child plans ---------------------------------------------------- */

typedef struct jev_serve_defaults {
    uint64_t work;
    uint64_t wait;
    uint64_t watch;
} jev_serve_defaults_t;

typedef struct jev_serve_call {
    jev_strvec_t argv;
    char *input;
    size_t input_len;
    uint64_t timeout;
    bool many;
    uint8_t _pad[7];
} jev_serve_call_t;

void jev_serve_call_free(jev_serve_call_t *c);

void jev_serve_expired(jev_err_t *err);
uint64_t jev_serve_left(uint64_t remaining);
uint64_t jev_serve_inner(bool has_requested, uint64_t requested,
                         uint64_t fallback, uint64_t remaining);
bool jev_serve_timed(const jev_strvec_t *argv, const char *input, size_t input_len,
                     uint64_t ms, bool many, jev_serve_call_t *out, jev_err_t *err);
bool jev_serve_control(const jev_strvec_t *argv, uint64_t remaining, bool many,
                       jev_serve_call_t *out, jev_err_t *err);
void jev_serve_cli_argv(const jev_strvec_t *self_argv, const jev_strvec_t *args,
                        jev_strvec_t *out);
bool jev_serve_plan(const jev_strvec_t *self_argv, const jev_serve_op_t *op,
                    jev_serve_defaults_t defaults, uint64_t remaining,
                    jev_serve_call_t *out, jev_err_t *err);

/* ---- CLI child output & response formatting ----------------------------- */

typedef bool (*jev_decision_validate_fn)(const jev_json_t *req,
                                         jev_json_t **out_checked,
                                         jev_err_t *err);

void jev_serve_message_into(const uint8_t *stderr_bytes, size_t stderr_len, jev_buf_t *out);
bool jev_serve_output(int32_t code,
                      const uint8_t *stdout_bytes, size_t stdout_len,
                      const uint8_t *stderr_bytes, size_t stderr_len,
                      bool many, jev_buf_t *out, jev_err_t *err);
bool jev_serve_outcome(bool started_ok, const jev_err_t *start_err,
                       int32_t code, uint32_t flags,
                       const uint8_t *stdout_bytes, size_t stdout_len,
                       const uint8_t *stderr_bytes, size_t stderr_len,
                       bool many, jev_buf_t *out, jev_err_t *err);
bool jev_serve_relayed(int32_t code, const jev_strvec_t *lines,
                       bool has_error, const char *error_msg, size_t error_len,
                       bool many, jev_buf_t *out, jev_err_t *err);

bool jev_serve_validated(const jev_json_t *req, jev_buf_t *out, jev_err_t *err);
bool jev_serve_validated_decision_with(const jev_json_t *req,
                                       jev_decision_validate_fn validate_fn,
                                       jev_buf_t *out, jev_err_t *err);

void jev_serve_encoded_id_into(const jev_json_t *value, jev_buf_t *out);
void jev_serve_respond_into(const jev_json_t *id, bool ok,
                            const char *result_json, size_t result_len,
                            const jev_err_t *err_info, jev_buf_t *out);

/* ---- Session child helpers ---------------------------------------------- */

bool jev_serve_session_dir(const char *job, size_t len, jev_str_t *out);
uint64_t jev_serve_child_lifetime(bool has_requested, uint64_t requested, uint64_t left_ms);
uint64_t jev_serve_worker_timeout(uint64_t lifetime);
const char *jev_serve_job_of(const jev_serve_op_t *op);
const char *jev_serve_session_target(const jev_serve_op_t *op);
void jev_serve_retarget(jev_serve_op_t *op, const char *dir, size_t dir_len);

/* ---- Hub bookkeeping ---------------------------------------------------- */

typedef enum jev_hub_group {
    JEV_GROUP_NONE   = 0,
    JEV_GROUP_LISTED = 1,
    JEV_GROUP_REAPED = 2,
} jev_hub_group_t;

typedef struct jev_hub_child {
    size_t pending;
    jev_hub_group_t group;
    bool live;
    bool finished;
    bool ready;
    uint8_t _pad[1];
} jev_hub_child_t;

typedef struct jev_hub_entry {
    char *dir;
    jev_hub_child_t child;
} jev_hub_entry_t;

typedef struct jev_hub_ending {
    char *message;
    int32_t code;
    bool set;
    uint8_t _pad[3];
} jev_hub_ending_t;

typedef struct jev_hub {
    jev_hub_entry_t *children;
    size_t children_len;
    size_t children_cap;
    size_t open;
    size_t accepted;
    size_t answered;
    jev_hub_ending_t ending;
    bool concluded;
    uint8_t _pad[7];
} jev_hub_t;

void jev_hub_init(jev_hub_t *h);
void jev_hub_free(jev_hub_t *h);
const jev_hub_child_t *jev_hub_get(const jev_hub_t *h, const char *dir);
jev_hub_child_t *jev_hub_get_mut(jev_hub_t *h, const char *dir);
bool jev_hub_serving(const jev_hub_t *h);
const char *jev_hub_accept(jev_hub_t *h);
const char *jev_hub_answer(jev_hub_t *h);
size_t jev_hub_running(const jev_hub_t *h);
bool jev_hub_room(const jev_hub_t *h);
const char *jev_hub_starting(jev_hub_t *h, const char *dir);
void jev_hub_ready(jev_hub_t *h, const char *dir);
void jev_hub_finished(jev_hub_t *h, const char *dir);
const char *jev_hub_spawned(jev_hub_t *h, const char *dir);
const char *jev_hub_reaped(jev_hub_t *h, const char *dir);
void jev_hub_listed(const jev_hub_t *h, jev_strvec_t *out);
const char *jev_hub_exited(jev_hub_t *h, const char *dir);
const jev_hub_child_t *jev_hub_addressed(const jev_hub_t *h, const char *dir);
bool jev_hub_queue(jev_hub_t *h, const char *dir);
void jev_hub_fed(jev_hub_t *h, const char *dir);
bool jev_hub_end(jev_hub_t *h, int32_t code, const char *message);
void jev_hub_dirs(const jev_hub_t *h, jev_strvec_t *out);
void jev_hub_started(const jev_hub_t *h, jev_strvec_t *out);
bool jev_hub_settled(const jev_hub_t *h);
bool jev_hub_drained(const jev_hub_t *h);
bool jev_hub_conclude(jev_hub_t *h);

/* ---- Per-child stdin feeder --------------------------------------------- */

typedef enum jev_feeder_item_kind {
    JEV_FEEDER_ITEM_WRITE = 0,
    JEV_FEEDER_ITEM_CLOSE = 1,
} jev_feeder_item_kind_t;

typedef struct jev_feeder_item {
    void *id;
    char *text;
    size_t text_len;
    jev_feeder_item_kind_t kind;
    uint8_t _pad[4];
} jev_feeder_item_t;

typedef enum jev_feeder_effect_kind {
    JEV_FEEDER_EFFECT_WRITE   = 0,
    JEV_FEEDER_EFFECT_RESPOND = 1,
    JEV_FEEDER_EFFECT_CLOSE   = 2,
} jev_feeder_effect_kind_t;

typedef struct jev_feeder_effect {
    void *id;
    char *text;
    size_t text_len;
    size_t bytes;
    jev_err_t error;
    jev_feeder_effect_kind_t kind;
    bool closed;
    uint8_t _pad[3];
} jev_feeder_effect_t;

typedef struct jev_feeder_effects {
    jev_feeder_effect_t *items;
    size_t len;
    size_t cap;
} jev_feeder_effects_t;

typedef struct jev_feeder {
    jev_feeder_item_t *queue;
    size_t queue_len;
    size_t queue_cap;
    bool input_open;
    bool busy;
    bool ending;
    bool released;
    uint8_t _pad[4];
} jev_feeder_t;

void jev_feeder_effects_init(jev_feeder_effects_t *e);
void jev_feeder_effects_free(jev_feeder_effects_t *e);

void jev_feeder_init(jev_feeder_t *f, bool pipe);
void jev_feeder_free(jev_feeder_t *f);
void jev_feeder_arrive_write(jev_feeder_t *f, void *id, const char *text, size_t text_len,
                             jev_feeder_effects_t *out);
void jev_feeder_arrive_close(jev_feeder_t *f, void *id, jev_feeder_effects_t *out);
void jev_feeder_wrote(jev_feeder_t *f, void *id, bool ok, size_t bytes,
                      jev_feeder_effects_t *out);
void jev_feeder_end(jev_feeder_t *f, jev_feeder_effects_t *out);

#endif /* JEV_SERVE_CORE_H */
