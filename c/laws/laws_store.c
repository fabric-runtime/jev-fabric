#if !defined(_WIN32)
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#endif

#include "kit.h"
#include "jev_store.h"
#include "jev_store_core.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <direct.h>
#include <io.h>
#include <process.h>
#include <windows.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

/* =========================================================================
 * Storage format marker laws (1:1 port of crates/jev-laws/src/store.rs)
 * ========================================================================= */

typedef enum marker_kind {
    MARKER_NONE       = 0,
    MARKER_UNREADABLE = 1,
    MARKER_ZERO       = 2,
    MARKER_CURRENT    = 3,
    MARKER_NEWER      = 4,
} marker_kind_t;

static const marker_kind_t ALL_MARKERS[5] = {
    MARKER_NONE,
    MARKER_UNREADABLE,
    MARKER_ZERO,
    MARKER_CURRENT,
    MARKER_NEWER,
};

static const char *marker_kind_name(marker_kind_t k) {
    switch (k) {
        case MARKER_NONE:       return "None";
        case MARKER_UNREADABLE: return "Unreadable";
        case MARKER_ZERO:       return "Zero";
        case MARKER_CURRENT:    return "Current";
        case MARKER_NEWER:      return "Newer";
    }
    return "Unknown";
}

static const char *const *texts_for(marker_kind_t k, size_t *out_len) {
    static const char *const k_none[1] = { "" };
    static const char *const k_unreadable[8] = {
        "not json",
        "{\"store\":1.0}",
        "{\"store\":\"1\"}",
        "{\"other\":1}",
        "{\"store\":1,\"store\":1}",
        "[1]",
        "{\"store\":-1}",
        "{\"store\":0001}",
    };
    static const char *const k_zero[2] = {
        "{\"store\":0}",
        " {\"store\":0} ",
    };
    static const char *const k_current[4] = {
        JEV_STORE_MARKER,
        "{\"store\":1}",
        " {\"store\":1,\"note\":\"x\"} ",
        "{\"note\":\"x\",\"store\":1}",
    };
    static const char *const k_newer[3] = {
        "{\"store\":2}\n",
        "{\"store\":3,\"note\":\"later\"}",
        "{\"store\":281474976710655}",
    };

    switch (k) {
        case MARKER_NONE:       *out_len = 1u; return k_none;
        case MARKER_UNREADABLE: *out_len = 8u; return k_unreadable;
        case MARKER_ZERO:       *out_len = 2u; return k_zero;
        case MARKER_CURRENT:    *out_len = 4u; return k_current;
        case MARKER_NEWER:      *out_len = 3u; return k_newer;
    }
    *out_len = 0u;
    return NULL;
}

static const gdp_c_t *and2(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y) {
    const gdp_c_t *xs[2] = { x, y };
    return gdp_c_and(a, xs, 2u);
}

static const gdp_c_t *and3(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y, const gdp_c_t *z) {
    const gdp_c_t *xs[3] = { x, y, z };
    return gdp_c_and(a, xs, 3u);
}

static const gdp_c_t *or2(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y) {
    const gdp_c_t *xs[2] = { x, y };
    return gdp_c_or(a, xs, 2u);
}

static const gdp_c_t *or3(gdp_arena_t *a, const gdp_c_t *x, const gdp_c_t *y, const gdp_c_t *z) {
    const gdp_c_t *xs[3] = { x, y, z };
    return gdp_c_or(a, xs, 3u);
}

static const gdp_c_t *is_true(gdp_arena_t *a, const gdp_e_t *e) {
    return gdp_c_ne(a, e, gdp_e_const(a, 0u));
}

static const gdp_e_t *bool_e(gdp_arena_t *a, const gdp_c_t *c) {
    return gdp_e_if(a, c, gdp_e_const(a, 1u), gdp_e_const(a, 0u));
}

/* ---- StoreDecision / StoreDecisionSloppy ------------------------------- */

static gdp_fun_builder_t *build_store_decision(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, sloppy ? "StoreDecisionSloppy" : "StoreDecision");
    gdp_fb_add_choice_input(fb, "marker", 5u);
    gdp_fb_add_bool_input(fb, "mutating");
    gdp_fb_add_bool_input(fb, "created");

    const gdp_c_t *m_none       = gdp_c_is_choice(a, "marker", (uint64_t)MARKER_NONE);
    const gdp_c_t *m_unreadable = gdp_c_is_choice(a, "marker", (uint64_t)MARKER_UNREADABLE);
    const gdp_c_t *m_zero       = gdp_c_is_choice(a, "marker", (uint64_t)MARKER_ZERO);
    const gdp_c_t *m_current    = gdp_c_is_choice(a, "marker", (uint64_t)MARKER_CURRENT);
    const gdp_c_t *m_newer      = gdp_c_is_choice(a, "marker", (uint64_t)MARKER_NEWER);
    const gdp_c_t *mutating     = is_true(a, gdp_e_var(a, "mutating"));
    const gdp_c_t *created      = is_true(a, gdp_e_var(a, "created"));

    const gdp_c_t *base_adopt  = and2(a, m_none, or2(a, mutating, created));
    const gdp_c_t *base_refuse = or3(a, m_unreadable, m_zero, m_newer);

    const gdp_c_t *adopt_c = sloppy
        ? or2(a, base_adopt, and2(a, m_newer, mutating))
        : base_adopt;
    const gdp_c_t *refuse_c = sloppy
        ? and2(a, base_refuse, or2(a, gdp_c_not(a, mutating), gdp_c_not(a, m_newer)))
        : base_refuse;

    gdp_fb_add_return(fb, "adopt", bool_e(a, adopt_c));
    gdp_fb_add_return(fb, "refuse", bool_e(a, refuse_c));

    const gdp_c_t *out_adopt  = is_true(a, gdp_e_var(a, "adopt"));
    const gdp_c_t *out_refuse = is_true(a, gdp_e_var(a, "refuse"));

    gdp_fb_add_law(fb, "newer_store_is_refused: by every verb, never adopted",
                   gdp_c_implies(a, m_newer, and2(a, out_refuse, gdp_c_not(a, out_adopt))));

    if (!sloppy) {
        gdp_fb_add_law(fb, "current_store_is_accepted: used as is",
                       gdp_c_implies(a, m_current,
                                     and2(a, gdp_c_not(a, out_refuse), gdp_c_not(a, out_adopt))));
        gdp_fb_add_law(fb, "writer_adopts_unmarked_home",
                       gdp_c_implies(a, and2(a, m_none, mutating), out_adopt));
        gdp_fb_add_law(fb, "reader_leaves_old_home_unmarked",
                       gdp_c_implies(a, and3(a, m_none, gdp_c_not(a, mutating), gdp_c_not(a, created)),
                                     and2(a, gdp_c_not(a, out_adopt), gdp_c_not(a, out_refuse))));
        gdp_fb_add_law(fb, "a marked home is never adopted (never rewritten)",
                       gdp_c_implies(a, gdp_c_not(a, m_none), gdp_c_not(a, out_adopt)));
    }
    return fb;
}

typedef struct store_decision_out {
    bool adopt;
    bool refuse;
} store_decision_out_t;

static store_decision_out_t store_decision_eval(marker_kind_t marker, bool mutating, bool created) {
    store_decision_out_t out;
    out.adopt = (marker == MARKER_NONE) && (mutating || created);
    out.refuse = (marker == MARKER_UNREADABLE) || (marker == MARKER_ZERO) || (marker == MARKER_NEWER);
    return out;
}

/* ---- StoreVersion / StoreVersionSloppy --------------------------------- */

static gdp_fun_builder_t *build_store_version(gdp_arena_t *a, bool sloppy) {
    gdp_fun_builder_t *fb = (gdp_fun_builder_t *)gdp_arena_calloc(a, 1u, sizeof(*fb));
    gdp_fb_init(fb, a, sloppy ? "StoreVersionSloppy" : "StoreVersion");
    gdp_fb_add_input(fb, "n");

    const gdp_e_t *n  = gdp_e_var(a, "n");
    const gdp_e_t *k0 = gdp_e_const(a, 0u);
    const gdp_e_t *k1 = gdp_e_const(a, 1u);
    const gdp_e_t *k2 = gdp_e_const(a, 2u);

    gdp_fb_add_return(fb, "accept", bool_e(a, gdp_c_eq(a, n, k1)));
    gdp_fb_add_return(fb, "refuse", bool_e(a, sloppy ? gdp_c_eq(a, n, k0) : gdp_c_ne(a, n, k1)));

    const gdp_c_t *out_accept = is_true(a, gdp_e_var(a, "accept"));
    const gdp_c_t *out_refuse = is_true(a, gdp_e_var(a, "refuse"));

    gdp_fb_add_law(fb, "newer_store_is_refused: every store number past 1",
                   gdp_c_implies(a, gdp_c_ge(a, n, k2),
                                 and2(a, out_refuse, gdp_c_not(a, out_accept))));
    if (!sloppy) {
        gdp_fb_add_law(fb, "store 0 is not a format any release wrote",
                       gdp_c_implies(a, gdp_c_eq(a, n, k0), out_refuse));
    }
    return fb;
}

/* ---- Differential Held Checks ------------------------------------------ */

static jev_law_agreement_t decide_held(void) {
    size_t checked = 0u;
    jev_buf_t answer;
    jev_buf_init(&answer);

    for (size_t variant = 0u; variant < 7u; variant++) {
        for (size_t mi = 0u; mi < 5u; mi++) {
            marker_kind_t marker = ALL_MARKERS[mi];
            size_t n_texts = 0u;
            const char *const *texts = texts_for(marker, &n_texts);
            const char *txt = texts[variant % n_texts];
            for (int mut_i = 0; mut_i < 2; mut_i++) {
                bool mutating = (mut_i != 0);
                for (int cr_i = 0; cr_i < 2; cr_i++) {
                    bool created = (cr_i != 0);
                    jev_buf_clear(&answer);
                    jev_buf_push(&answer, created ? '+' : '=');
                    jev_buf_append_c(&answer, txt);

                    jev_store_decision_t d = jev_store_decide(jev_buf_cstr(&answer), answer.len, mutating);
                    bool got_adopt = (d.kind == JEV_STORE_ADOPT);
                    bool got_refuse = (d.kind == JEV_STORE_REFUSE);
                    jev_store_decision_free(&d);

                    store_decision_out_t want = store_decision_eval(marker, mutating, created);
                    if (got_adopt != want.adopt || got_refuse != want.refuse) {
                        jev_law_agreement_t fail = jev_law_agree_failf(
                            checked, "decide(\"%s\", %s) mismatch",
                            jev_buf_cstr(&answer), mutating ? "true" : "false");
                        jev_buf_free(&answer);
                        return fail;
                    }
                    checked++;
                }
            }
        }
    }

    jev_buf_free(&answer);
    return jev_law_agree_exhaustive(checked);
}

static jev_law_agreement_t version_held(void) {
    jev_law_rng_t r = jev_law_rng_new(11u);
    size_t checked = 0u;
    for (size_t i = 0u; i < 3000u; i++) {
        uint64_t pool[7] = {
            UINT64_C(0),
            UINT64_C(1),
            UINT64_C(2),
            UINT64_C(3),
            UINT64_C(1) << 32,
            UINT64_C(281474976710655),
            (uint64_t)jev_law_rng_next(&r, 1000000000u),
        };
        uint64_t n = pool[jev_law_rng_next(&r, 7u)];
        char shown[32];
        int sn = snprintf(shown, sizeof(shown), "%llu", (unsigned long long)n);
        size_t slen = sn > 0 ? (size_t)sn : 0u;

        jev_store_decision_t d = jev_store_versioned(n, shown, slen);
        bool got_accept = (d.kind == JEV_STORE_ACCEPT);
        bool got_refuse = (d.kind == JEV_STORE_REFUSE);
        jev_store_decision_free(&d);

        bool want_accept = (n == UINT64_C(1));
        bool want_refuse = (n != UINT64_C(1));
        if (got_accept != want_accept || got_refuse != want_refuse) {
            return jev_law_agree_failf(checked, "versioned(%llu) mismatch",
                                       (unsigned long long)n);
        }
        checked++;
    }
    return jev_law_agree_ok(checked);
}

/* ---- Filesystem Helpers for host_held ---------------------------------- */

static void trim_trailing_sep(char *path) {
    size_t len = strlen(path);
    while (len > 1u && (path[len - 1u] == '/' || path[len - 1u] == '\\')) {
        path[--len] = '\0';
    }
}

static char *get_canonical_temp_dir(void) {
#if defined(_WIN32)
    char raw[MAX_PATH + 1];
    DWORD n = GetTempPathA((DWORD)sizeof(raw), raw);
    const char *src = (n > 0u && n < sizeof(raw)) ? raw : ".";
    char *full = _fullpath(NULL, src, 0u);
    char *res = full ? jev_xstrdup(full) : jev_xstrdup(src);
    free(full);
    trim_trailing_sep(res);
    return res;
#else
    const char *env = getenv("TMPDIR");
    if (!env || !env[0]) env = "/tmp";
    char *canon = realpath(env, NULL);
    char *res = canon ? jev_xstrdup(canon) : jev_xstrdup(env);
    free(canon);
    trim_trailing_sep(res);
    return res;
#endif
}

static void rm_rf(const char *path) {
    if (!path || !path[0]) return;
#if defined(_WIN32)
    DWORD attrs = GetFileAttributesA(path);
    if (attrs == INVALID_FILE_ATTRIBUTES) return;
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0u && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0u) {
        jev_buf_t pat;
        jev_buf_init(&pat);
        jev_buf_append_fmt(&pat, "%s\\*", path);
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA(jev_buf_cstr(&pat), &fd);
        jev_buf_free(&pat);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (strcmp(fd.cFileName, ".") == 0 || strcmp(fd.cFileName, "..") == 0) continue;
                jev_buf_t child;
                jev_buf_init(&child);
                jev_buf_append_fmt(&child, "%s\\%s", path, fd.cFileName);
                rm_rf(jev_buf_cstr(&child));
                jev_buf_free(&child);
            } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
        (void)RemoveDirectoryA(path);
    } else {
        (void)SetFileAttributesA(path, FILE_ATTRIBUTE_NORMAL);
        (void)DeleteFileA(path);
    }
#else
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d) {
            struct dirent *ent;
            while ((ent = readdir(d)) != NULL) {
                if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
                jev_buf_t child;
                jev_buf_init(&child);
                jev_buf_append_fmt(&child, "%s/%s", path, ent->d_name);
                rm_rf(jev_buf_cstr(&child));
                jev_buf_free(&child);
            }
            closedir(d);
        }
        (void)rmdir(path);
    } else {
        (void)unlink(path);
    }
#endif
}

static bool mkdir_private(const char *path) {
#if defined(_WIN32)
    if (_mkdir(path) == 0 || errno == EEXIST) return true;
    return false;
#else
    if (mkdir(path, (mode_t)0700) != 0 && errno != EEXIST) {
        return false;
    }
    (void)chmod(path, (mode_t)0700);
    return true;
#endif
}

static bool write_marker_file(const char *path, const char *text) {
    size_t len = strlen(text);
#if defined(_WIN32)
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    bool ok = (len == 0u) || (fwrite(text, 1u, len, f) == len);
    fclose(f);
    return ok;
#else
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, (mode_t)0600);
    if (fd < 0) return false;
    size_t off = 0u;
    bool ok = true;
    while (off < len) {
        ssize_t n = write(fd, text + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        off += (size_t)n;
    }
    (void)fchmod(fd, (mode_t)0600);
    (void)close(fd);
    return ok;
#endif
}

static bool read_file_optional(const char *path, char **out_text, size_t *out_len) {
    *out_text = NULL;
    *out_len = 0u;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    jev_buf_t b;
    jev_buf_init(&b);
    char chunk[1024];
    for (;;) {
        size_t n = fread(chunk, 1u, sizeof(chunk), f);
        if (n > 0u) jev_buf_append(&b, chunk, n);
        if (n < sizeof(chunk)) break;
    }
    fclose(f);
    *out_text = jev_buf_take(&b, out_len);
    return true;
}

static jev_law_agreement_t host_held(void) {
    char *tmp_root = get_canonical_temp_dir();
#if defined(_WIN32)
    unsigned long pid = (unsigned long)_getpid();
    const char *sep = "\\";
#else
    unsigned long pid = (unsigned long)getpid();
    const char *sep = "/";
#endif

    jev_buf_t base_buf;
    jev_buf_init(&base_buf);
    jev_buf_append_fmt(&base_buf, "%s%sjev-laws-store-%lu", tmp_root, sep, pid);
    char *base = jev_buf_take(&base_buf, NULL);
    free(tmp_root);

    rm_rf(base);

    jev_law_rng_t r = jev_law_rng_new(7u);
    size_t checked = 0u;
    jev_law_agreement_t res = jev_law_agree_ok(0u);

    for (size_t t = 0u; t < 60u; t++) {
        marker_kind_t kind = ALL_MARKERS[jev_law_rng_next(&r, 5u)];
        size_t n_texts = 0u;
        const char *const *texts = texts_for(kind, &n_texts);
        const char *text = texts[jev_law_rng_next(&r, n_texts)];
        bool mutating = (jev_law_rng_next(&r, 2u) == 0u);
        bool fresh = (kind == MARKER_NONE) && (jev_law_rng_next(&r, 2u) == 0u);

        jev_buf_t home_buf;
        jev_buf_init(&home_buf);
        jev_buf_append_fmt(&home_buf, "%s%s%zu", base, sep, t);
        size_t home_len = 0u;
        char *home = jev_buf_take(&home_buf, &home_len);

        jev_buf_t marker_buf;
        jev_buf_init(&marker_buf);
        jev_buf_append_fmt(&marker_buf, "%s%s%s", home, sep, JEV_STORE_NAME);
        char *marker_path = jev_buf_take(&marker_buf, NULL);

        if (!fresh) {
            if (!mkdir_private(base) || !mkdir_private(home)) {
                free(marker_path);
                free(home);
                res = jev_law_agree_fail(checked, "failed to create temp store dir");
                goto cleanup;
            }
            if (kind != MARKER_NONE) {
                (void)write_marker_file(marker_path, text);
            }
        }

        jev_err_t err;
        jev_err_init(&err);
        bool got_ok = jev_store_attempt_at(home, home_len, true, mutating, &err);
        int32_t err_code = err.code;
        jev_err_free(&err);

        store_decision_out_t want = store_decision_eval(kind, mutating, fresh);

        char *after = NULL;
        size_t after_len = 0u;
        bool has_after = read_file_optional(marker_path, &after, &after_len);

        if (got_ok == want.refuse) {
            res = jev_law_agree_failf(checked, "%s \"%s\" mutating=%s fresh=%s: ok=%s",
                                      marker_kind_name(kind), text,
                                      mutating ? "true" : "false",
                                      fresh ? "true" : "false",
                                      got_ok ? "true" : "false");
            free(after);
            free(marker_path);
            free(home);
            goto cleanup;
        }
        if (!got_ok && err_code != JEV_STORE_REFUSED_CODE) {
            res = jev_law_agree_failf(checked, "refused with code %d", (int)err_code);
            free(after);
            free(marker_path);
            free(home);
            goto cleanup;
        }

        bool expect_present = false;
        const char *expect_text = NULL;
        if (want.adopt) {
            expect_present = true;
            expect_text = JEV_STORE_MARKER;
        } else if (kind == MARKER_NONE) {
            expect_present = false;
            expect_text = NULL;
        } else {
            expect_present = true;
            expect_text = text;
        }

        bool after_matches = (has_after == expect_present);
        if (after_matches && expect_present) {
            size_t elen = strlen(expect_text);
            after_matches = (after_len == elen && memcmp(after, expect_text, elen) == 0);
        }
        if (!after_matches) {
            res = jev_law_agree_failf(checked, "marker is now %s, expected %s",
                                      has_after ? after : "None",
                                      expect_present ? expect_text : "None");
            free(after);
            free(marker_path);
            free(home);
            goto cleanup;
        }

        free(after);
        free(marker_path);
        free(home);
        checked++;
    }

    res = jev_law_agree_ok(checked);

cleanup:
    rm_rf(base);
    free(base);
    return res;
}

/* ---- Registration ------------------------------------------------------ */

void jev_laws_register_store(gdp_arena_t *arena, jev_law_entries_t *out) {
    /* 1. store decision */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "a writing verb that adopts (rewrites) a newer home";
        br[0].fun = build_store_decision(arena, true);
        br[0].is_decision = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 2u, sizeof(*hl));
        hl[0].against = "StoreCore.decide on every combination and marker text";
        hl[0].run = decide_held;
        hl[0].exhaustive = true;
        hl[1].against = "Host.storeAttempt on real roots (the marker untouched unless adopted)";
        hl[1].run = host_held;
        hl[1].exhaustive = false;

        jev_law_entry_t e = {
            .area = "store",
            .name = "store decision",
            .rule = NULL,
            .fun = build_store_decision(arena, false),
            .broken = br,
            .n_broken = 1u,
            .held = hl,
            .n_held = 2u,
            .is_decision = true,
            .has_steps = false,
        };
        jev_law_entries_push(out, e);
    }

    /* 2. store version */
    {
        jev_law_broken_t *br = (jev_law_broken_t *)gdp_arena_calloc(arena, 1u, sizeof(*br));
        br[0].what = "store numbers past 1 accepted";
        br[0].fun = build_store_version(arena, true);
        br[0].is_decision = true;

        jev_law_held_t *hl = (jev_law_held_t *)gdp_arena_calloc(arena, 1u, sizeof(*hl));
        hl[0].against = "StoreCore.versioned";
        hl[0].run = version_held;
        hl[0].exhaustive = false;

        jev_law_entry_t e = {
            .area = "store",
            .name = "store version",
            .rule = NULL,
            .fun = build_store_version(arena, false),
            .broken = br,
            .n_broken = 1u,
            .held = hl,
            .n_held = 1u,
            .is_decision = true,
            .has_steps = false,
        };
        jev_law_entries_push(out, e);
    }
}
