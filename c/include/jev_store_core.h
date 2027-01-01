#ifndef JEV_STORE_CORE_H
#define JEV_STORE_CORE_H

#include "jev_base.h"

/* =========================================================================
 * Storage Home Format Marker Policy (port of crates/jev-core/src/store.rs)
 * ========================================================================= */

#define JEV_STORE_VERSION        UINT64_C(1)
#define JEV_STORE_MARKER         "{\"store\":1}\n"
#define JEV_STORE_REFUSED_CODE   ((int32_t)22)
#define JEV_STORE_UNREADABLE_MSG \
    "storage home marker .jev-fabric-store.json is not readable by this jev-fabric"

typedef enum jev_store_decision_kind {
    JEV_STORE_ACCEPT = 0,
    JEV_STORE_ADOPT  = 1,
    JEV_STORE_REFUSE = 2,
} jev_store_decision_kind_t;

typedef struct jev_store_decision {
    char *reason; /* owned string when kind == JEV_STORE_REFUSE, else NULL */
    jev_store_decision_kind_t kind;
    uint8_t _pad[4];
} jev_store_decision_t;

void jev_store_decision_free(jev_store_decision_t *d);

jev_store_decision_t jev_store_unreadable(void);
jev_store_decision_t jev_store_newer(const char *shown, size_t shown_len);
jev_store_decision_t jev_store_versioned(uint64_t found, const char *shown, size_t shown_len);
jev_store_decision_t jev_store_number(const char *lex, size_t lex_len);
jev_store_decision_t jev_store_parsed(const char *text, size_t len);
jev_store_decision_t jev_store_missing(bool mutating, bool created);
jev_store_decision_t jev_store_marked(const char *text, size_t len, bool created, bool mutating);
jev_store_decision_t jev_store_decide(const char *answer, size_t len, bool mutating);

#endif /* JEV_STORE_CORE_H */
