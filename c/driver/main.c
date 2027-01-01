#include "jev_cli.h"
#include "jev_jobs.h"
#include "jev_proc.h"
#include "jev_session.h"

#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <stdio.h>
#endif

#if defined(__APPLE__) && defined(__has_feature)
#if __has_feature(address_sanitizer)
const char *__asan_default_options(void) {
    return "external_symbolizer_path=/usr/bin/atos:abort_on_error=1";
}
#endif
#endif

int main(int argc, char **argv) {
#if defined(_WIN32)
    (void)_setmode(_fileno(stdin), _O_BINARY);
    (void)_setmode(_fileno(stdout), _O_BINARY);
    (void)_setmode(_fileno(stderr), _O_BINARY);
#endif
    jev_proc_install_signal_scope();

    size_t n = argc > 1 ? (size_t)(argc - 1) : 0u;
    const char *const *args = n > 0u ? (const char *const *)(argv + 1) : NULL;

    if (n > 0u && strcmp(args[0], "--RTS") == 0) {
        args++;
        n--;
    }

    const char *const *verb = args;
    size_t verb_n = n;
    if (verb_n > 0u && strcmp(verb[0], "--") == 0) {
        verb++;
        verb_n--;
    }

    int32_t code = 0;
    if (verb_n > 0u && strcmp(verb[0], "__job-worker") == 0) {
        code = jev_jobs_worker_main(verb, NULL, verb_n);
    } else if (verb_n > 0u && strcmp(verb[0], "__session-reaper") == 0) {
        code = jev_session_reaper_main(verb + 1u, NULL, verb_n - 1u);
    } else {
        code = jev_cli_main_with(args, NULL, n);
    }
    return (int)code;
}
