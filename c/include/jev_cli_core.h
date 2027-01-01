#ifndef JEV_CLI_CORE_H
#define JEV_CLI_CORE_H

#include "jev_base.h"

/* =========================================================================
 * CLI Policy, Capabilities & Argument Planning (port of crates/jev-core/src/cli.rs)
 * ========================================================================= */

#define JEV_CLI_RELEASE  "0.14.0"
#define JEV_CLI_VERSION  "0.14.0-native"
#define JEV_CLI_PROTOCOL UINT32_C(2)
#define JEV_CLI_STORE    UINT32_C(1)

#define JEV_CLI_FEATURE_COUNT ((size_t)18u)
extern const char *const JEV_CLI_FEATURES[JEV_CLI_FEATURE_COUNT];

extern const char *const JEV_CLI_USAGE;

#define JEV_CLI_UPDATE_COMMAND \
    "curl -fsSL https://raw.githubusercontent.com/fabric-runtime/jev-fabric/main/install.sh | sh"
#define JEV_CLI_UPDATE_TIMEOUT UINT64_C(600000)

#define JEV_CLI_CWD_MAX                      ((size_t)4096u)
#define JEV_CLI_DECISION_CONCURRENCY_DEFAULT UINT32_C(1)
#define JEV_CLI_DECISION_CONCURRENCY_MAX     UINT32_C(32)
#define JEV_CLI_DECISION_CONCURRENCY_ERROR   "--decision-concurrency must be an integer from 1 to 32"

typedef struct jev_cli_launch {
    char *label;
    size_t label_len;
    char *cwd;
    size_t cwd_len;
    uint32_t decision_concurrency;
    bool has_decision_concurrency;
    bool pipe;
    uint8_t _pad[2];
} jev_cli_launch_t;

typedef enum jev_cli_plan_kind {
    JEV_CLI_PLAN_PASS  = 0,
    JEV_CLI_PLAN_TIMED = 1,
} jev_cli_plan_kind_t;

typedef struct jev_cli_plan {
    char *command;
    size_t command_len;
    jev_strvec_t args;
    jev_cli_launch_t launch;
    uint64_t timeout;
    jev_cli_plan_kind_t kind;
    bool has_timeout;
    bool input;
    uint8_t _pad[2];
} jev_cli_plan_t;

typedef enum jev_cli_default_limit {
    JEV_CLI_LIMIT_JEV   = 0,
    JEV_CLI_LIMIT_WAIT  = 1,
    JEV_CLI_LIMIT_WATCH = 2,
    JEV_CLI_LIMIT_WORK  = 3,
} jev_cli_default_limit_t;

/* Lifecycle */
void jev_cli_launch_init(jev_cli_launch_t *l);
void jev_cli_launch_free(jev_cli_launch_t *l);
void jev_cli_plan_init(jev_cli_plan_t *p);
void jev_cli_plan_free(jev_cli_plan_t *p);

/* Version, platform & capabilities */
void jev_cli_platform_of_into(jev_buf_t *out, const char *os, size_t os_len,
                              const char *arch, size_t arch_len);
char *jev_cli_platform_of(const char *os, size_t os_len,
                          const char *arch, size_t arch_len, size_t *out_len);
void jev_cli_version_line_into(jev_buf_t *out, const char *runtime, size_t runtime_len,
                               const char *platform, size_t platform_len);
char *jev_cli_version_line(const char *runtime, size_t runtime_len,
                           const char *platform, size_t platform_len, size_t *out_len);
void jev_cli_features_json_into(jev_buf_t *out);
char *jev_cli_features_json(size_t *out_len);
void jev_cli_capability_fields_into(jev_buf_t *out, const char *version, size_t version_len,
                                    const char *platform, size_t platform_len);
void jev_cli_capabilities_into(jev_buf_t *out, const char *version, size_t version_len,
                               const char *platform, size_t platform_len);
char *jev_cli_capabilities(const char *version, size_t version_len,
                           const char *platform, size_t platform_len, size_t *out_len);

/* Validation & planning */
uint64_t jev_cli_max_timeout(const char *command, size_t len);
bool jev_cli_is_absolute_cwd(const char *path, size_t len);
bool jev_cli_cwd_checked(const char *path, size_t len,
                         char **out, size_t *out_len, jev_err_t *err);
bool jev_cli_decision_concurrency_checked(const char *raw, size_t len,
                                          uint32_t *out, jev_err_t *err);
bool jev_cli_accepts_timeout(const char *command, size_t len);

bool jev_cli_parse(const char *const *raw_args, const size_t *raw_lens, size_t raw_argc,
                   jev_cli_plan_t *out, jev_err_t *err);

const char *jev_cli_launch_mode(const jev_cli_launch_t *l);
void jev_cli_canonical(const char *command, size_t command_len,
                       const char *const *args, const size_t *arg_lens, size_t argc,
                       uint64_t ms, bool input, const jev_cli_launch_t *l,
                       jev_strvec_t *out);
jev_cli_default_limit_t jev_cli_default_timeout(const char *command, size_t len);

#endif /* JEV_CLI_CORE_H */
