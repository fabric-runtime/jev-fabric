#include "kit.h"
#include "jev_sys.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void register_all(gdp_arena_t *arena, jev_law_entries_t *entries) {
    jev_laws_register_spool(arena, entries);
    jev_laws_register_store(arena, entries);
    jev_laws_register_time(arena, entries);
    jev_laws_register_monitor(arena, entries);
    jev_laws_register_jobs(arena, entries);
    jev_laws_register_serve(arena, entries);
    jev_laws_register_jev(arena, entries);
    jev_laws_register_decision(arena, entries);
    jev_laws_register_codec(arena, entries);
}

static char *read_file_text(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    jev_buf_t b;
    jev_buf_init(&b);
    char chunk[4096];
    for (;;) {
        size_t n = fread(chunk, 1u, sizeof(chunk), f);
        if (n > 0u) jev_buf_append(&b, chunk, n);
        if (n < sizeof(chunk)) break;
    }
    fclose(f);
    /* Normalize CRLF -> LF */
    jev_buf_t norm;
    jev_buf_init_cap(&norm, b.len);
    for (size_t i = 0u; i < b.len; i++) {
        if (b.data[i] == '\r' && i + 1u < b.len && b.data[i + 1u] == '\n') continue;
        jev_buf_push(&norm, b.data[i]);
    }
    jev_buf_free(&b);
    return jev_buf_take(&norm, NULL);
}

int main(int argc, char **argv) {
    bool doc_write = false;
    bool doc_check = false;
    const char *doc_path = "docs/laws.md";
    const char *lib_path = getenv("GDP_PROVER_LIB");
    const char *cli_path = getenv("GDP_PROVER_CLI");

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--doc") == 0) {
            doc_write = true;
        } else if (strcmp(argv[i], "--doc-check") == 0) {
            doc_check = true;
        } else if (strcmp(argv[i], "--doc-path") == 0 && i + 1 < argc) {
            doc_path = argv[++i];
        } else if (strcmp(argv[i], "--prover-lib") == 0 && i + 1 < argc) {
            lib_path = argv[++i];
        } else if (strcmp(argv[i], "--prover-cli") == 0 && i + 1 < argc) {
            cli_path = argv[++i];
        }
    }

    gdp_arena_t arena;
    gdp_arena_init_heap(&arena, 64u * 1024u * 1024u);
    jev_law_entries_t entries;
    jev_law_entries_init(&entries);
    register_all(&arena, &entries);

    if (doc_write || doc_check) {
        size_t text_len = 0u;
        char *text = jev_law_render_markdown(entries.items, entries.len, &text_len);
        int rc = 0;
        if (doc_check) {
            char *cur = read_file_text(doc_path);
            if (!cur || strcmp(cur, text) != 0) {
                fprintf(stderr, "%s is stale: run `bun run laws:doc`\n", doc_path);
                rc = 1;
            } else {
                printf("%s is current\n", doc_path);
            }
            free(cur);
        } else {
            FILE *f = fopen(doc_path, "wb");
            if (!f || fwrite(text, 1u, text_len, f) != text_len) {
                fprintf(stderr, "failed to write %s\n", doc_path);
                rc = 1;
            } else {
                printf("wrote %s\n", doc_path);
            }
            if (f) fclose(f);
        }
        free(text);
        jev_law_entries_free(&entries);
        gdp_arena_destroy(&arena);
        return rc;
    }

    char err[512];
    gdp_bridge_t *bridge = NULL;
    if (lib_path && lib_path[0]) {
        bridge = gdp_bridge_open_dlopen(lib_path, err, sizeof(err));
    } else if (cli_path && cli_path[0]) {
        bridge = gdp_bridge_open_cli(cli_path, err, sizeof(err));
    } else {
        fprintf(stderr, "error: set GDP_PROVER_LIB (path to libgdp_wired_ffi.{so,dylib}) or GDP_PROVER_CLI\n");
        jev_law_entries_free(&entries);
        gdp_arena_destroy(&arena);
        return 2;
    }
    if (!bridge) {
        fprintf(stderr, "error: failed to open gdp-wired prover bridge: %s\n", err);
        jev_law_entries_free(&entries);
        gdp_arena_destroy(&arena);
        return 1;
    }

    uint64_t t0 = jev_sys_now_ms();
    const char *last_area = "";
    size_t failed = 0u;
    size_t total = 0u;

    for (size_t i = 0u; i < entries.len; i++) {
        const jev_law_entry_t *e = &entries.items[i];
        if (strcmp(e->area, last_area) != 0) {
            printf("\n%s\n", e->area);
            last_area = e->area;
        }
        jev_law_rows_t rows;
        jev_law_rows_init(&rows);
        jev_law_run_entry(bridge, &arena, e, &rows);
        for (size_t r = 0u; r < rows.len; r++) {
            total++;
            if (!rows.items[r].ok) failed++;
            printf("  %s %s\n", rows.items[r].ok ? "ok  " : "FAIL", rows.items[r].law);
            printf("         %s: %s\n", rows.items[r].how, rows.items[r].verdict);
        }
        jev_law_rows_free(&rows);
    }

    uint64_t elapsed = jev_sys_now_ms() - t0;
    printf("\n%zu rows in %llu ms\n", total, (unsigned long long)elapsed);

    gdp_bridge_close(bridge);
    jev_law_entries_free(&entries);
    gdp_arena_destroy(&arena);

    if (failed > 0u) {
        printf("%zu FAILED\n", failed);
        return 1;
    }
    printf("ALL LAWS PROVEN\n");
    return 0;
}
