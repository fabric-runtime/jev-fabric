#ifndef JEV_CLI_H
#define JEV_CLI_H

#include "jev_base.h"

/* Host platform string ("darwin-arm64", "linux-x64", "win32-x64", etc.) */
char *jev_cli_host_platform(size_t *out_len);

/* Main CLI dispatcher (1:1 port of `crates/jev-fabric/src/cli.rs::main_with`). */
int32_t jev_cli_main_with(const char *const *args, const size_t *arg_lens, size_t argc);

#endif /* JEV_CLI_H */
