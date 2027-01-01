#ifndef JEV_SERVE_H
#define JEV_SERVE_H

#include "jev_base.h"

/* =========================================================================
 * Protocol 2 Concurrent JSONL `serve` Session Driver (ISO C23 + FTLC)
 * Port of crates/jev-fabric/src/serve.rs
 * ========================================================================= */

int32_t jev_serve_run(uint64_t timeout_ms,
                      const char *const *args,
                      const size_t *arg_lens,
                      size_t argc);

int32_t jev_serve_main(const char *const *args,
                       const size_t *arg_lens,
                       size_t argc);

#endif /* JEV_SERVE_H */
