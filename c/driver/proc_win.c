#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "jev_proc.h"
#include "jev_streams.h"
#include "jev_sys.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Windows Process-Tree Supervisor (port of crates/jev-fabric/src/proc/win.rs)
 * Uses Job Objects (JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE + TerminateJobObject),
 * PATHEXT resolution, bounded tail & spool readers, and SetConsoleCtrlHandler.
 * ========================================================================= */

#define PROC_ARGS_MAX        ((size_t)64u)
#define PROC_ARG_BYTES_MAX   ((size_t)4096u)
#define PROC_TEXT_INPUT_MAX  ((size_t)131072u)
#define PROC_BYTES_INPUT_MAX ((size_t)67108864u)
#define PROC_LIMIT_MAX       ((size_t)16777220u)
#define PROC_CWD_MAX         ((size_t)4096u)
#define PROC_TIMEOUT_EXIT    ((int32_t)124)
#define PROC_DRAIN_GRACE_MS  UINT64_C(100)

#define WIN_ENOENT ((int32_t)2)
#define WIN_EINTR  ((int32_t)4)
#define WIN_EIO    ((int32_t)5)
#define WIN_EINVAL ((int32_t)22)

static atomic_int g_interrupt = 0;
static atomic_bool g_handler_installed = false;

static BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT
        || ctrl_type == CTRL_BREAK_EVENT
        || ctrl_type == CTRL_CLOSE_EVENT) {
        atomic_store_explicit(&g_interrupt, 2, memory_order_seq_cst);
        return TRUE;
    }
    return FALSE;
}

void jev_proc_install_signal_scope(void) {
    bool expected = false;
    if (atomic_compare_exchange_strong_explicit(
            &g_handler_installed, &expected, true,
            memory_order_seq_cst, memory_order_seq_cst)) {
        (void)SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
    }
}

void jev_proc_cancel_scope(void) {
    jev_proc_install_signal_scope();
    atomic_store_explicit(&g_interrupt, 15, memory_order_seq_cst);
}

bool jev_proc_launchable(void) {
    return atomic_load_explicit(&g_interrupt, memory_order_seq_cst) == 0;
}

bool jev_proc_stdin_available(void) {
    return true;
}

bool jev_proc_create_pipe(jev_fd_t *out_r, jev_fd_t *out_w, jev_err_t *err) {
    if (out_r) *out_r = JEV_INVALID_FD;
    if (out_w) *out_w = JEV_INVALID_FD;
    if (!out_r || !out_w) {
        jev_err_set(err, WIN_EINVAL, "native pipe failed");
        return false;
    }
    HANDLE r = NULL;
    HANDLE w = NULL;
    if (!CreatePipe(&r, &w, NULL, 0u)) {
        jev_err_set(err, WIN_EIO, "native pipe failed");
        return false;
    }
    *out_r = (jev_fd_t)r;
    *out_w = (jev_fd_t)w;
    return true;
}

void jev_proc_raw_free(jev_proc_raw_t *raw) {
    if (!raw) return;
    free(raw->stdout_bytes);
    free(raw->stderr_bytes);
    raw->stdout_bytes = NULL;
    raw->stdout_len = 0u;
    raw->stderr_bytes = NULL;
    raw->stderr_len = 0u;
    raw->code = 0;
    raw->flags = 0u;
}

void jev_supervise_init(jev_supervise_t *s,
                        const char *const *argv,
                        size_t argc,
                        uint64_t timeout_ms) {
    memset(s, 0, sizeof(*s));
    s->argv = argv;
    s->argc = argc;
    s->cwd = "";
    s->cwd_len = 0u;
    s->timeout_ms = timeout_ms;
    s->timeout_max = JEV_PROC_TIMEOUT_MAX_MS;
    s->ring_bytes = JEV_PROC_RING;
    s->limit = JEV_PROC_TAIL;
    s->stdin_file = JEV_INVALID_FD;
    s->log_out = JEV_INVALID_FD;
    s->log_err = JEV_INVALID_FD;
}

/* ---- UTF-8 / UTF-16 helpers --------------------------------------------- */

static wchar_t *utf8_to_wide_n(const char *s, size_t len) {
    if (len == 0u || !s) {
        wchar_t *w = (wchar_t *)jev_xmalloc(sizeof(wchar_t));
        w[0] = 0;
        return w;
    }
    int need = MultiByteToWideChar(CP_UTF8, 0u, s, (int)len, NULL, 0);
    if (need <= 0) return NULL;
    wchar_t *w = (wchar_t *)jev_xmalloc(((size_t)need + 1u) * sizeof(wchar_t));
    int wrote = MultiByteToWideChar(CP_UTF8, 0u, s, (int)len, w, need);
    if (wrote <= 0) {
        free(w);
        return NULL;
    }
    w[wrote] = 0;
    return w;
}

static char *wide_to_utf8(const wchar_t *w, size_t *out_len) {
    if (!w || w[0] == 0) {
        if (out_len) *out_len = 0u;
        return jev_xstrndup("", 0u);
    }
    int need = WideCharToMultiByte(CP_UTF8, 0u, w, -1, NULL, 0, NULL, NULL);
    if (need <= 0) {
        if (out_len) *out_len = 0u;
        return jev_xstrndup("", 0u);
    }
    char *out = (char *)jev_xmalloc((size_t)need);
    int wrote = WideCharToMultiByte(CP_UTF8, 0u, w, -1, out, need, NULL, NULL);
    if (wrote <= 0) {
        free(out);
        if (out_len) *out_len = 0u;
        return jev_xstrndup("", 0u);
    }
    if (out_len) *out_len = (size_t)(wrote - 1);
    return out;
}

static void close_handle_quietly(HANDLE h) {
    if (h != NULL && h != INVALID_HANDLE_VALUE) {
        (void)CloseHandle(h);
    }
}

/* ---- Job Object --------------------------------------------------------- */

static HANDLE job_create(void) {
    HANDLE raw = CreateJobObjectW(NULL, NULL);
    if (raw == NULL) return NULL;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info;
    memset(&info, 0, sizeof(info));
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(raw, JobObjectExtendedLimitInformation,
                                 &info, (DWORD)sizeof(info))) {
        CloseHandle(raw);
        return NULL;
    }
    return raw;
}

/* ---- Bounded tail ring buffer & spool writer ---------------------------- */

typedef struct tail_ring {
    uint8_t *buf;
    size_t limit;
    size_t total;
    bool cut;
    uint8_t _pad[7];
} tail_ring_t;

static void tail_init(tail_ring_t *t, size_t limit) {
    t->buf = NULL;
    t->limit = limit;
    t->total = 0u;
    t->cut = false;
    memset(t->_pad, 0, sizeof(t->_pad));
}

static void tail_free(tail_ring_t *t) {
    free(t->buf);
    t->buf = NULL;
    t->total = 0u;
}

static void tail_push(tail_ring_t *t, const uint8_t *data, size_t len) {
    if (len == 0u || !data) return;
    if (!t->buf) {
        t->buf = (uint8_t *)jev_xcalloc(t->limit, 1u);
    }
    if (t->total > t->limit || len > t->limit - t->total) {
        t->cut = true;
    }
    size_t i = 0u;
    while (i < len) {
        size_t at = t->total % t->limit;
        size_t rem = len - i;
        size_t room = t->limit - at;
        size_t n = rem < room ? rem : room;
        memcpy(t->buf + at, data + i, n);
        i += n;
        t->total += n;
    }
}

static uint8_t *tail_take(tail_ring_t *t, size_t *out_len) {
    if (t->total == 0u || !t->buf) {
        tail_free(t);
        *out_len = 0u;
        uint8_t *empty = (uint8_t *)jev_xmalloc(1u);
        empty[0] = 0u;
        return empty;
    }
    if (t->total <= t->limit) {
        size_t n = t->total;
        uint8_t *out = (uint8_t *)jev_xmalloc(n + 1u);
        memcpy(out, t->buf, n);
        out[n] = 0u;
        tail_free(t);
        *out_len = n;
        return out;
    }
    size_t at = t->total % t->limit;
    size_t first = t->limit - at;
    uint8_t *out = (uint8_t *)jev_xmalloc(t->limit + 1u);
    memcpy(out, t->buf + at, first);
    if (at > 0u) memcpy(out + first, t->buf, at);
    out[t->limit] = 0u;
    size_t n = t->limit;
    tail_free(t);
    *out_len = n;
    return out;
}

static bool write_handle_at(HANDLE h, const uint8_t *data, size_t len, uint64_t offset, int32_t *out_err) {
    size_t pos = 0u;
    while (pos < len) {
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        uint64_t off = offset + (uint64_t)pos;
        ov.Offset = (DWORD)(off & UINT64_C(0xFFFFFFFF));
        ov.OffsetHigh = (DWORD)(off >> 32u);
        size_t rem = len - pos;
        DWORD chunk = rem > UINT32_C(0x7FFFFFFF) ? UINT32_C(0x7FFFFFFF) : (DWORD)rem;
        DWORD wrote = 0u;
        if (!WriteFile(h, data + pos, chunk, &wrote, &ov)) {
            if (out_err) *out_err = (int32_t)GetLastError();
            return false;
        }
        if (wrote == 0u) {
            if (out_err) *out_err = WIN_EIO;
            return false;
        }
        pos += (size_t)wrote;
    }
    return true;
}

static void put_le64(uint8_t dst[8], uint64_t v) {
    dst[0] = (uint8_t)(v & UINT64_C(0xFF));
    dst[1] = (uint8_t)((v >> 8u) & UINT64_C(0xFF));
    dst[2] = (uint8_t)((v >> 16u) & UINT64_C(0xFF));
    dst[3] = (uint8_t)((v >> 24u) & UINT64_C(0xFF));
    dst[4] = (uint8_t)((v >> 32u) & UINT64_C(0xFF));
    dst[5] = (uint8_t)((v >> 40u) & UINT64_C(0xFF));
    dst[6] = (uint8_t)((v >> 48u) & UINT64_C(0xFF));
    dst[7] = (uint8_t)((v >> 56u) & UINT64_C(0xFF));
}

typedef struct spool_writer {
    HANDLE handle;
    uint64_t ring_bytes;
    uint64_t logged;
    int32_t error_code;
    bool rolling;
    bool has_error;
    uint8_t _pad[2];
} spool_writer_t;

static void spool_writer_init(spool_writer_t *w, jev_fd_t fd, bool rolling, uint64_t ring_bytes) {
    uint64_t clamped = ring_bytes;
    if (clamped < JEV_PROC_RING) clamped = JEV_PROC_RING;
    if (clamped > JEV_SPOOL_RING_MAX) clamped = JEV_SPOOL_RING_MAX;
    w->handle = jev_fd_valid(fd) ? (HANDLE)fd : NULL;
    w->ring_bytes = clamped;
    w->logged = 0u;
    w->error_code = 0;
    w->rolling = rolling;
    w->has_error = false;
    w->_pad[0] = w->_pad[1] = 0u;
}

static void spool_writer_write_head(spool_writer_t *w, uint64_t flags) {
    if (!w->handle) return;
    uint8_t h[16];
    put_le64(h, w->logged);
    put_le64(h + 8u, flags);
    int32_t e = 0;
    if (!write_handle_at(w->handle, h, sizeof(h), 0u, &e)) {
        w->has_error = true;
        w->error_code = e != 0 ? e : WIN_EIO;
    }
}

static void spool_writer_write(spool_writer_t *w, const uint8_t *data, size_t len) {
    if (!w->handle || w->has_error || len == 0u) return;
    if (w->rolling) {
        uint64_t ring = w->ring_bytes;
        size_t i = 0u;
        while (i < len) {
            uint64_t at = w->logged % ring;
            uint64_t room = ring - at;
            size_t rem = len - i;
            size_t n = (uint64_t)rem < room ? rem : (size_t)room;
            int32_t e = 0;
            if (!write_handle_at(w->handle, data + i, n, JEV_PROC_RING_HEAD + at, &e)) {
                w->has_error = true;
                w->error_code = e != 0 ? e : WIN_EIO;
                return;
            }
            w->logged += (uint64_t)n;
            i += n;
        }
        spool_writer_write_head(w, 0u);
        return;
    }
    if (w->logged >= (uint64_t)JEV_PROC_SPOOL_LIMIT) return;
    size_t room = (size_t)((uint64_t)JEV_PROC_SPOOL_LIMIT - w->logged);
    size_t n = len < room ? len : room;
    int32_t e = 0;
    if (!write_handle_at(w->handle, data, n, w->logged, &e)) {
        w->has_error = true;
        w->error_code = e != 0 ? e : WIN_EIO;
        return;
    }
    w->logged += (uint64_t)n;
}

static void spool_writer_finish(spool_writer_t *w) {
    if (w->rolling && w->handle) {
        spool_writer_write_head(w, 1u);
    }
    close_handle_quietly(w->handle);
    w->handle = NULL;
}

/* ---- Program resolution & Win32 command-line quoting -------------------- */

static bool is_abs_cwd_win(const char *path, size_t len) {
    if (!path || len == 0u) return false;
    if (path[0] == '/') return true;
    if (len >= 3u) {
        char c0 = path[0];
        bool alpha = (c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z');
        if (alpha && path[1] == ':' && (path[2] == '\\' || path[2] == '/')) return true;
    }
    if (len >= 2u && path[0] == '\\' && path[1] == '\\') return true;
    return false;
}

static bool is_file_path(const char *path) {
    wchar_t *w = utf8_to_wide_n(path, strlen(path));
    if (!w) return false;
    DWORD attrs = GetFileAttributesW(w);
    free(w);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u;
}

static bool ascii_ieq(const char *a, const char *b) {
    while (*a && *b) {
        char ca = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a;
        char cb = *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
        if (ca != cb) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool has_extension(const char *path) {
    const char *slash = strrchr(path, '\\');
    const char *fslash = strrchr(path, '/');
    const char *base = path;
    if (slash && slash + 1 > base) base = slash + 1;
    if (fslash && fslash + 1 > base) base = fslash + 1;
    const char *dot = strrchr(base, '.');
    return dot != NULL && dot != base && dot[1] != '\0';
}

static bool is_cmd_script_path(const char *path) {
    const char *dot = strrchr(path, '.');
    if (!dot) return false;
    return ascii_ieq(dot, ".cmd") || ascii_ieq(dot, ".bat");
}

static void collect_pathext(jev_strvec_t *out) {
    jev_strvec_init(out);
    const char *raw = getenv("PATHEXT");
    if (!raw || raw[0] == '\0') raw = ".COM;.EXE;.BAT;.CMD";
    const char *p = raw;
    while (*p != '\0') {
        const char *semi = strchr(p, ';');
        size_t len = semi ? (size_t)(semi - p) : strlen(p);
        if (len > 0u) {
            if (p[0] == '.') {
                jev_strvec_push_n(out, p, len);
            } else {
                jev_buf_t b;
                jev_buf_init(&b);
                jev_buf_push(&b, '.');
                jev_buf_append(&b, p, len);
                size_t blen = 0u;
                char *s = jev_buf_take(&b, &blen);
                jev_strvec_push_take(out, s, blen);
            }
        }
        if (!semi) break;
        p = semi + 1;
    }
    if (out->len == 0u) {
        jev_strvec_push(out, ".COM");
        jev_strvec_push(out, ".EXE");
        jev_strvec_push(out, ".BAT");
        jev_strvec_push(out, ".CMD");
    }
}

static char *resolve_candidate(const char *base, const jev_strvec_t *exts, bool *out_is_cmd) {
    if (has_extension(base) && is_file_path(base)) {
        *out_is_cmd = is_cmd_script_path(base);
        return jev_xstrdup(base);
    }
    size_t blen = strlen(base);
    for (size_t i = 0u; i < exts->len; i++) {
        size_t elen = exts->lens[i];
        char *cand = (char *)jev_xmalloc(blen + elen + 1u);
        memcpy(cand, base, blen);
        memcpy(cand + blen, exts->items[i], elen);
        cand[blen + elen] = '\0';
        if (is_file_path(cand)) {
            *out_is_cmd = is_cmd_script_path(cand);
            return cand;
        }
        free(cand);
    }
    if (is_file_path(base)) {
        *out_is_cmd = false;
        return jev_xstrdup(base);
    }
    return NULL;
}

static char *resolve_program_win(const char *prog, const char *cwd, bool *out_is_cmd) {
    *out_is_cmd = false;
    if (!prog || prog[0] == '\0') return NULL;
    jev_strvec_t exts;
    collect_pathext(&exts);
    char *found = NULL;

    if (strchr(prog, '/') != NULL || strchr(prog, '\\') != NULL) {
        if (is_abs_cwd_win(prog, strlen(prog))) {
            found = resolve_candidate(prog, &exts, out_is_cmd);
        } else {
            jev_buf_t full;
            jev_buf_init(&full);
            jev_buf_append_c(&full, cwd);
            if (full.len > 0u && full.data[full.len - 1u] != '\\' && full.data[full.len - 1u] != '/') {
                jev_buf_push(&full, '\\');
            }
            jev_buf_append_c(&full, prog);
            found = resolve_candidate(jev_buf_cstr(&full), &exts, out_is_cmd);
            jev_buf_free(&full);
        }
        jev_strvec_free(&exts);
        return found;
    }

    const char *path_env = getenv("PATH");
    if (path_env) {
        const char *p = path_env;
        while (*p != '\0') {
            const char *semi = strchr(p, ';');
            size_t dlen = semi ? (size_t)(semi - p) : strlen(p);
            if (dlen > 0u) {
                jev_buf_t cand;
                jev_buf_init(&cand);
                jev_buf_append(&cand, p, dlen);
                if (cand.data[cand.len - 1u] != '\\' && cand.data[cand.len - 1u] != '/') {
                    jev_buf_push(&cand, '\\');
                }
                jev_buf_append_c(&cand, prog);
                found = resolve_candidate(jev_buf_cstr(&cand), &exts, out_is_cmd);
                jev_buf_free(&cand);
                if (found) break;
            }
            if (!semi) break;
            p = semi + 1;
        }
    }
    jev_strvec_free(&exts);
    return found;
}

static void quote_win_arg(jev_buf_t *out, const char *arg, size_t len) {
    bool need_quotes = (len == 0u);
    for (size_t i = 0u; i < len && !need_quotes; i++) {
        if (arg[i] == ' ' || arg[i] == '\t' || arg[i] == '"') {
            need_quotes = true;
        }
    }
    if (!need_quotes) {
        jev_buf_append(out, arg, len);
        return;
    }
    jev_buf_push(out, '"');
    size_t backslashes = 0u;
    for (size_t i = 0u; i < len; i++) {
        char c = arg[i];
        if (c == '\\') {
            backslashes++;
        } else if (c == '"') {
            for (size_t k = 0u; k < backslashes * 2u + 1u; k++) jev_buf_push(out, '\\');
            jev_buf_push(out, '"');
            backslashes = 0u;
        } else {
            for (size_t k = 0u; k < backslashes; k++) jev_buf_push(out, '\\');
            backslashes = 0u;
            jev_buf_push(out, c);
        }
    }
    for (size_t k = 0u; k < backslashes * 2u; k++) jev_buf_push(out, '\\');
    jev_buf_push(out, '"');
}

static void quote_cmd_arg(jev_buf_t *out, const char *arg, size_t len) {
    bool needs = (len == 0u);
    for (size_t i = 0u; i < len && !needs; i++) {
        unsigned char b = (unsigned char)arg[i];
        if (b == ' ' || b == '\t' || b == '"' || b == '&' || b == '|'
            || b == '<' || b == '>' || b == '^' || b == '(' || b == ')' || b == '%') {
            needs = true;
        }
    }
    if (!needs) {
        jev_buf_append(out, arg, len);
        return;
    }
    jev_buf_push(out, '"');
    for (size_t i = 0u; i < len; i++) {
        if (arg[i] == '"') {
            jev_buf_append_c(out, "\"\"");
        } else {
            jev_buf_push(out, arg[i]);
        }
    }
    jev_buf_push(out, '"');
}

static size_t arg_length(const jev_supervise_t *s, size_t idx) {
    if (s->arg_lens) return s->arg_lens[idx];
    return s->argv[idx] ? strlen(s->argv[idx]) : 0u;
}

static bool validate_request(const jev_supervise_t *s, bool has_stdin_file) {
    size_t input_max = s->bytes_input ? PROC_BYTES_INPUT_MAX : PROC_TEXT_INPUT_MAX;
    if (s->cwd_len > PROC_CWD_MAX) return false;
    if (s->cwd_len > 0u) {
        if (!s->cwd) return false;
        if (memchr(s->cwd, '\0', s->cwd_len) != NULL) return false;
        if (!is_abs_cwd_win(s->cwd, s->cwd_len)) return false;
    }
    if (s->argc == 0u || s->argc > PROC_ARGS_MAX || !s->argv) return false;
    if (!s->argv[0] || arg_length(s, 0u) == 0u) return false;
    for (size_t i = 0u; i < s->argc; i++) {
        if (!s->argv[i]) return false;
        size_t len = arg_length(s, i);
        if (len > PROC_ARG_BYTES_MAX) return false;
        if (len > 0u && memchr(s->argv[i], '\0', len) != NULL) return false;
    }
    if (s->input_len > input_max) return false;
    if (s->input_len > 0u && !s->input) return false;
    if (s->limit < 1u || s->limit > PROC_LIMIT_MAX) return false;
    if (has_stdin_file && s->inherit_stdin) return false;
    if (s->timeout_ms < 1u || s->timeout_ms > s->timeout_max) return false;
    return true;
}

/* ---- Background reader & stdin writer threads --------------------------- */

typedef struct reader_ctx {
    HANDLE pipe_r;
    HANDLE done_ev;
    CRITICAL_SECTION *lock;
    tail_ring_t *tail;
    spool_writer_t *spool;
    jev_proc_output_cb on_output;
    void *on_output_ctx;
} reader_ctx_t;

static DWORD WINAPI reader_thread_fn(LPVOID arg) {
    reader_ctx_t *ctx = (reader_ctx_t *)arg;
    uint8_t buf[16384];
    for (;;) {
        DWORD got = 0u;
        BOOL ok = ReadFile(ctx->pipe_r, buf, (DWORD)sizeof(buf), &got, NULL);
        if (!ok || got == 0u) break;
        EnterCriticalSection(ctx->lock);
        spool_writer_write(ctx->spool, buf, (size_t)got);
        tail_push(ctx->tail, buf, (size_t)got);
        LeaveCriticalSection(ctx->lock);
        if (ctx->on_output) ctx->on_output(ctx->on_output_ctx);
    }
    close_handle_quietly(ctx->pipe_r);
    (void)SetEvent(ctx->done_ev);
    return 0u;
}

typedef struct stdin_writer_ctx {
    HANDLE pipe_w;
    uint8_t *data;
    size_t len;
} stdin_writer_ctx_t;

static DWORD WINAPI stdin_writer_thread_fn(LPVOID arg) {
    stdin_writer_ctx_t *ctx = (stdin_writer_ctx_t *)arg;
    size_t pos = 0u;
    while (pos < ctx->len) {
        size_t rem = ctx->len - pos;
        DWORD chunk = rem > UINT32_C(0x7FFFFFFF) ? UINT32_C(0x7FFFFFFF) : (DWORD)rem;
        DWORD wrote = 0u;
        if (!WriteFile(ctx->pipe_w, ctx->data + pos, chunk, &wrote, NULL) || wrote == 0u) {
            break;
        }
        pos += (size_t)wrote;
    }
    close_handle_quietly(ctx->pipe_w);
    free(ctx->data);
    free(ctx);
    return 0u;
}

static wchar_t *build_env_block(const jev_env_pair_t *env, size_t count) {
    size_t cap = 64u;
    size_t len = 0u;
    wchar_t *block = (wchar_t *)jev_xmalloc(cap * sizeof(wchar_t));
    for (size_t i = 0u; i < count; i++) {
        const char *k = env[i].key ? env[i].key : "";
        const char *v = env[i].value ? env[i].value : "";
        size_t kl = strlen(k);
        size_t vl = strlen(v);
        char *kv = (char *)jev_xmalloc(kl + 1u + vl + 1u);
        memcpy(kv, k, kl);
        kv[kl] = '=';
        memcpy(kv + kl + 1u, v, vl);
        kv[kl + 1u + vl] = '\0';
        wchar_t *wkv = utf8_to_wide_n(kv, kl + 1u + vl);
        free(kv);
        if (!wkv) continue;
        size_t wl = wcslen(wkv) + 1u;
        if (len + wl + 2u > cap) {
            while (len + wl + 2u > cap) cap *= 2u;
            block = (wchar_t *)jev_xrealloc(block, cap * sizeof(wchar_t));
        }
        memcpy(block + len, wkv, wl * sizeof(wchar_t));
        len += wl;
        free(wkv);
    }
    if (len == 0u) {
        block[len++] = 0;
    }
    block[len++] = 0;
    return block;
}

bool jev_proc_supervise_bytes(jev_supervise_t *s,
                              jev_proc_raw_t *out,
                              jev_err_t *err) {
    if (out) memset(out, 0, sizeof(*out));
    if (!s || !out) {
        jev_err_set(err, WIN_EINVAL, JEV_PROC_FAILED);
        return false;
    }

    jev_proc_install_signal_scope();

    jev_fd_t stdin_file = s->stdin_file;
    jev_fd_t log_out = s->log_out;
    jev_fd_t log_err = s->log_err;
    s->stdin_file = JEV_INVALID_FD;
    s->log_out = JEV_INVALID_FD;
    s->log_err = JEV_INVALID_FD;

    spool_writer_t out_spool;
    spool_writer_t err_spool;
    spool_writer_init(&out_spool, log_out, s->rolling, s->ring_bytes);
    spool_writer_init(&err_spool, log_err, s->rolling, s->ring_bytes);

    bool has_stdin_file = jev_fd_valid(stdin_file);
    if (!validate_request(s, has_stdin_file)) {
        if (has_stdin_file) close_handle_quietly((HANDLE)stdin_file);
        spool_writer_finish(&out_spool);
        spool_writer_finish(&err_spool);
        jev_err_set(err, WIN_EINVAL, JEV_PROC_FAILED);
        return false;
    }

    if (atomic_load_explicit(&g_interrupt, memory_order_seq_cst) != 0) {
        if (has_stdin_file) close_handle_quietly((HANDLE)stdin_file);
        spool_writer_finish(&out_spool);
        spool_writer_finish(&err_spool);
        jev_err_set(err, WIN_EINTR, JEV_PROC_FAILED);
        return false;
    }

    if (s->rolling) {
        spool_writer_write_head(&out_spool, 0u);
        spool_writer_write_head(&err_spool, 0u);
    }

    char *work_dir = NULL;
    if (s->cwd_len > 0u) {
        work_dir = jev_xstrndup(s->cwd, s->cwd_len);
    } else {
        DWORD need = GetCurrentDirectoryW(0u, NULL);
        if (need > 0u) {
            wchar_t *wdir = (wchar_t *)jev_xmalloc(((size_t)need + 1u) * sizeof(wchar_t));
            if (GetCurrentDirectoryW(need, wdir) > 0u) {
                work_dir = wide_to_utf8(wdir, NULL);
            }
            free(wdir);
        }
        if (!work_dir) work_dir = jev_xstrdup(".");
    }

    char *prog0 = jev_xstrndup(s->argv[0], arg_length(s, 0u));
    bool is_cmd = false;
    char *resolved = resolve_program_win(prog0, work_dir, &is_cmd);
    free(prog0);
    if (!resolved) {
        free(work_dir);
        if (has_stdin_file) close_handle_quietly((HANDLE)stdin_file);
        spool_writer_finish(&out_spool);
        spool_writer_finish(&err_spool);
        jev_err_set(err, WIN_ENOENT, JEV_PROC_FAILED);
        return false;
    }

    jev_buf_t cmdline;
    jev_buf_init(&cmdline);
    char *app_path = NULL;
    if (!is_cmd) {
        app_path = jev_xstrdup(resolved);
        quote_win_arg(&cmdline, resolved, strlen(resolved));
        for (size_t i = 1u; i < s->argc; i++) {
            jev_buf_push(&cmdline, ' ');
            quote_win_arg(&cmdline, s->argv[i], arg_length(s, i));
        }
    } else {
        const char *comspec = getenv("COMSPEC");
        if (!comspec || comspec[0] == '\0') comspec = "cmd.exe";
        app_path = jev_xstrdup(comspec);
        quote_win_arg(&cmdline, comspec, strlen(comspec));
        jev_buf_append_c(&cmdline, " /d /s /c \"");
        quote_cmd_arg(&cmdline, resolved, strlen(resolved));
        for (size_t i = 1u; i < s->argc; i++) {
            jev_buf_push(&cmdline, ' ');
            quote_cmd_arg(&cmdline, s->argv[i], arg_length(s, i));
        }
        jev_buf_push(&cmdline, '"');
    }
    free(resolved);

    SECURITY_ATTRIBUTES sa_inherit;
    memset(&sa_inherit, 0, sizeof(sa_inherit));
    sa_inherit.nLength = (DWORD)sizeof(sa_inherit);
    sa_inherit.bInheritHandle = TRUE;

    HANDLE out_r = NULL, out_w = NULL;
    HANDLE err_r = NULL, err_w = NULL;
    HANDLE in_r = NULL, in_w = NULL;
    HANDLE nul_in = NULL;

    if (!CreatePipe(&out_r, &out_w, &sa_inherit, 0u)
        || !SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0u)
        || !CreatePipe(&err_r, &err_w, &sa_inherit, 0u)
        || !SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0u)) {
        close_handle_quietly(out_r); close_handle_quietly(out_w);
        close_handle_quietly(err_r); close_handle_quietly(err_w);
        if (has_stdin_file) close_handle_quietly((HANDLE)stdin_file);
        free(app_path);
        free(work_dir);
        jev_buf_free(&cmdline);
        spool_writer_finish(&out_spool);
        spool_writer_finish(&err_spool);
        jev_err_set(err, WIN_EIO, JEV_PROC_FAILED);
        return false;
    }

    HANDLE child_stdin = NULL;
    if (has_stdin_file) {
        child_stdin = (HANDLE)stdin_file;
        (void)SetHandleInformation(child_stdin, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    } else if (s->inherit_stdin) {
        child_stdin = GetStdHandle(STD_INPUT_HANDLE);
    } else if (s->input_len == 0u) {
        nul_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             &sa_inherit, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        child_stdin = nul_in;
    } else {
        if (!CreatePipe(&in_r, &in_w, &sa_inherit, 0u)
            || !SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0u)) {
            close_handle_quietly(in_r); close_handle_quietly(in_w);
            close_handle_quietly(out_r); close_handle_quietly(out_w);
            close_handle_quietly(err_r); close_handle_quietly(err_w);
            free(app_path);
            free(work_dir);
            jev_buf_free(&cmdline);
            spool_writer_finish(&out_spool);
            spool_writer_finish(&err_spool);
            jev_err_set(err, WIN_EIO, JEV_PROC_FAILED);
            return false;
        }
        child_stdin = in_r;
    }

    wchar_t *w_app = utf8_to_wide_n(app_path, strlen(app_path));
    wchar_t *w_cmd = utf8_to_wide_n(jev_buf_cstr(&cmdline), cmdline.len);
    wchar_t *w_cwd = s->cwd_len > 0u ? utf8_to_wide_n(s->cwd, s->cwd_len) : NULL;
    wchar_t *w_env = s->has_env ? build_env_block(s->env, s->env_count) : NULL;
    free(app_path);
    free(work_dir);
    jev_buf_free(&cmdline);

    STARTUPINFOW si;
    memset(&si, 0, sizeof(si));
    si.cb = (DWORD)sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = child_stdin;
    si.hStdOutput = out_w;
    si.hStdError = err_w;

    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));

    DWORD cflags = CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP;
    if (s->has_env) cflags |= CREATE_UNICODE_ENVIRONMENT;

    HANDLE job = job_create();
    BOOL spawned = CreateProcessW(is_cmd ? NULL : w_app, w_cmd, NULL, NULL, TRUE,
                                  cflags, w_env, w_cwd, &si, &pi);
    DWORD spawn_err = spawned ? 0u : GetLastError();
    free(w_app);
    free(w_cmd);
    free(w_cwd);
    free(w_env);

    /* Close child-side handles in parent. */
    close_handle_quietly(out_w);
    close_handle_quietly(err_w);
    close_handle_quietly(in_r);
    close_handle_quietly(nul_in);
    if (has_stdin_file) close_handle_quietly((HANDLE)stdin_file);

    if (!spawned) {
        close_handle_quietly(in_w);
        close_handle_quietly(out_r);
        close_handle_quietly(err_r);
        close_handle_quietly(job);
        spool_writer_finish(&out_spool);
        spool_writer_finish(&err_spool);
        int32_t code = (spawn_err == ERROR_FILE_NOT_FOUND || spawn_err == ERROR_PATH_NOT_FOUND)
            ? WIN_ENOENT : (spawn_err != 0u ? (int32_t)spawn_err : 1);
        jev_err_set(err, code, JEV_PROC_FAILED);
        return false;
    }

    if (job != NULL) {
        if (!AssignProcessToJobObject(job, pi.hProcess)) {
            close_handle_quietly(job);
            job = NULL;
        }
    }

    if (s->on_spawn) {
        s->on_spawn((uint32_t)pi.dwProcessId, s->on_spawn_ctx);
    }

    if (in_w != NULL) {
        stdin_writer_ctx_t *wctx = (stdin_writer_ctx_t *)jev_xmalloc(sizeof(*wctx));
        wctx->pipe_w = in_w;
        wctx->data = (uint8_t *)jev_xmalloc(s->input_len);
        memcpy(wctx->data, s->input, s->input_len);
        wctx->len = s->input_len;
        HANDLE wt = CreateThread(NULL, 0u, stdin_writer_thread_fn, wctx, 0u, NULL);
        if (wt) {
            CloseHandle(wt);
        } else {
            close_handle_quietly(wctx->pipe_w);
            free(wctx->data);
            free(wctx);
        }
    }

    CRITICAL_SECTION out_lock, err_lock;
    InitializeCriticalSection(&out_lock);
    InitializeCriticalSection(&err_lock);

    tail_ring_t out_tail, err_tail;
    tail_init(&out_tail, s->limit);
    tail_init(&err_tail, s->limit);

    HANDLE out_done_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE err_done_ev = CreateEventW(NULL, TRUE, FALSE, NULL);

    reader_ctx_t out_ctx = {
        .pipe_r = out_r,
        .done_ev = out_done_ev,
        .lock = &out_lock,
        .tail = &out_tail,
        .spool = &out_spool,
        .on_output = s->on_output,
        .on_output_ctx = s->on_output_ctx,
    };
    reader_ctx_t err_ctx = {
        .pipe_r = err_r,
        .done_ev = err_done_ev,
        .lock = &err_lock,
        .tail = &err_tail,
        .spool = &err_spool,
        .on_output = s->on_output,
        .on_output_ctx = s->on_output_ctx,
    };

    HANDLE out_th = CreateThread(NULL, 0u, reader_thread_fn, &out_ctx, 0u, NULL);
    HANDLE err_th = CreateThread(NULL, 0u, reader_thread_fn, &err_ctx, 0u, NULL);
    if (!out_th) { close_handle_quietly(out_r); SetEvent(out_done_ev); }
    if (!err_th) { close_handle_quietly(err_r); SetEvent(err_done_ev); }

    uint64_t deadline_ms = jev_sys_now_ms() + s->timeout_ms;
    uint32_t flags = 0u;
    int32_t code = 0;
    bool exited = false;

    while (!exited) {
        int sig = atomic_load_explicit(&g_interrupt, memory_order_seq_cst);
        bool aborted = s->cancel_flag != NULL
            && atomic_load_explicit(s->cancel_flag, memory_order_seq_cst);
        if ((sig != 0 || aborted) && (flags & JEV_REPORT_CANCELLED) == 0u) {
            flags |= JEV_REPORT_CANCELLED;
            int32_t report_sig = s->has_cancelled_as
                ? s->cancelled_as
                : (sig != 0 ? (int32_t)sig : 15);
            code = 128 + report_sig;
            if (job) (void)TerminateJobObject(job, 1u);
            else (void)TerminateProcess(pi.hProcess, 1u);
            (void)WaitForSingleObject(pi.hProcess, INFINITE);
            break;
        }
        uint64_t now = jev_sys_now_ms();
        if (now >= deadline_ms && (flags & (JEV_REPORT_TIMED_OUT | JEV_REPORT_CANCELLED)) == 0u) {
            flags |= JEV_REPORT_TIMED_OUT;
            code = PROC_TIMEOUT_EXIT;
            if (job) (void)TerminateJobObject(job, 1u);
            else (void)TerminateProcess(pi.hProcess, 1u);
            (void)WaitForSingleObject(pi.hProcess, INFINITE);
            break;
        }
        uint64_t rem = deadline_ms > now ? (deadline_ms - now) : 0u;
        DWORD wait_ms = rem > 25u ? 25u : (DWORD)rem;
        if (WaitForSingleObject(pi.hProcess, wait_ms) == WAIT_OBJECT_0) {
            DWORD exit_code = 1u;
            if (GetExitCodeProcess(pi.hProcess, &exit_code)) {
                code = (int32_t)exit_code;
            } else {
                code = 1;
            }
            if (job) (void)TerminateJobObject(job, 1u);
            exited = true;
        }
    }

    uint64_t drain_deadline = jev_sys_now_ms() + PROC_DRAIN_GRACE_MS;
    uint64_t now_d1 = jev_sys_now_ms();
    DWORD w1 = drain_deadline > now_d1 ? (DWORD)(drain_deadline - now_d1) : 0u;
    bool out_done = (WaitForSingleObject(out_done_ev, w1) == WAIT_OBJECT_0);
    uint64_t now_d2 = jev_sys_now_ms();
    DWORD w2 = drain_deadline > now_d2 ? (DWORD)(drain_deadline - now_d2) : 0u;
    bool err_done = (WaitForSingleObject(err_done_ev, w2) == WAIT_OBJECT_0);

    if (out_th) {
        if (out_done) (void)WaitForSingleObject(out_th, 100u);
        CloseHandle(out_th);
    }
    if (err_th) {
        if (err_done) (void)WaitForSingleObject(err_th, 100u);
        CloseHandle(err_th);
    }

    close_handle_quietly(out_done_ev);
    close_handle_quietly(err_done_ev);
    close_handle_quietly(pi.hThread);
    close_handle_quietly(pi.hProcess);
    close_handle_quietly(job);

    EnterCriticalSection(&out_lock);
    spool_writer_finish(&out_spool);
    bool out_cut = out_tail.cut || !out_done;
    out->stdout_bytes = tail_take(&out_tail, &out->stdout_len);
    LeaveCriticalSection(&out_lock);

    EnterCriticalSection(&err_lock);
    spool_writer_finish(&err_spool);
    bool err_cut = err_tail.cut || !err_done;
    out->stderr_bytes = tail_take(&err_tail, &out->stderr_len);
    LeaveCriticalSection(&err_lock);

    DeleteCriticalSection(&out_lock);
    DeleteCriticalSection(&err_lock);

    if (out_cut) flags |= JEV_REPORT_STDOUT_CUT;
    if (err_cut) flags |= JEV_REPORT_STDERR_CUT;
    out->code = code;
    out->flags = flags;
    return true;
}

/* WHATWG / Rust String::from_utf8_lossy maximal-subpart replacement decoder. */
static char *utf8_lossy_decode(const uint8_t *bytes, size_t len, size_t *out_len) {
    static const uint8_t k_rep[3] = { 0xEFu, 0xBFu, 0xBDu };
    jev_buf_t out;
    jev_buf_init_cap(&out, len);
    size_t i = 0u;
    while (i < len) {
        uint8_t b0 = bytes[i];
        if (b0 < 0x80u) {
            jev_buf_push(&out, (char)b0);
            i++;
        } else if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1u < len && bytes[i + 1u] >= 0x80u && bytes[i + 1u] <= 0xBFu) {
                jev_buf_append(&out, bytes + i, 2u);
                i += 2u;
            } else {
                jev_buf_append(&out, k_rep, 3u);
                i++;
            }
        } else if (b0 >= 0xE0u && b0 <= 0xEFu) {
            uint8_t lo = (b0 == 0xE0u) ? 0xA0u : 0x80u;
            uint8_t hi = (b0 == 0xEDu) ? 0x9Fu : 0xBFu;
            if (i + 1u < len && bytes[i + 1u] >= lo && bytes[i + 1u] <= hi) {
                if (i + 2u < len && bytes[i + 2u] >= 0x80u && bytes[i + 2u] <= 0xBFu) {
                    jev_buf_append(&out, bytes + i, 3u);
                    i += 3u;
                } else {
                    jev_buf_append(&out, k_rep, 3u);
                    i += 2u;
                }
            } else {
                jev_buf_append(&out, k_rep, 3u);
                i++;
            }
        } else if (b0 >= 0xF0u && b0 <= 0xF4u) {
            uint8_t lo = (b0 == 0xF0u) ? 0x90u : 0x80u;
            uint8_t hi = (b0 == 0xF4u) ? 0x8Fu : 0xBFu;
            if (i + 1u < len && bytes[i + 1u] >= lo && bytes[i + 1u] <= hi) {
                if (i + 2u < len && bytes[i + 2u] >= 0x80u && bytes[i + 2u] <= 0xBFu) {
                    if (i + 3u < len && bytes[i + 3u] >= 0x80u && bytes[i + 3u] <= 0xBFu) {
                        jev_buf_append(&out, bytes + i, 4u);
                        i += 4u;
                    } else {
                        jev_buf_append(&out, k_rep, 3u);
                        i += 3u;
                    }
                } else {
                    jev_buf_append(&out, k_rep, 3u);
                    i += 2u;
                }
            } else {
                jev_buf_append(&out, k_rep, 3u);
                i++;
            }
        } else {
            jev_buf_append(&out, k_rep, 3u);
            i++;
        }
    }
    return jev_buf_take(&out, out_len);
}

bool jev_proc_run_in(const char *const *argv,
                     const size_t *arg_lens,
                     size_t argc,
                     const char *input,
                     size_t input_len,
                     uint64_t timeout_ms,
                     bool inherit_stdin,
                     const char *cwd,
                     size_t cwd_len,
                     jev_report_t *out,
                     jev_err_t *err) {
    if (!out) {
        jev_err_set(err, WIN_EINVAL, JEV_PROC_FAILED);
        return false;
    }
    jev_supervise_t s;
    jev_supervise_init(&s, argv, argc, timeout_ms);
    s.arg_lens = arg_lens;
    s.input = (const uint8_t *)input;
    s.input_len = input_len;
    s.inherit_stdin = inherit_stdin;
    s.cwd = cwd ? cwd : "";
    s.cwd_len = cwd ? cwd_len : 0u;

    jev_proc_raw_t raw;
    if (!jev_proc_supervise_bytes(&s, &raw, err)) {
        return false;
    }

    jev_report_raw_t rraw;
    rraw.stdout_text = utf8_lossy_decode(raw.stdout_bytes, raw.stdout_len, &rraw.stdout_len);
    rraw.stderr_text = utf8_lossy_decode(raw.stderr_bytes, raw.stderr_len, &rraw.stderr_len);
    rraw.code = raw.code;
    rraw.flags = raw.flags;
    jev_proc_raw_free(&raw);

    *out = jev_report_decode(rraw);
    return true;
}

bool jev_proc_capture(const char *const *argv,
                      const size_t *arg_lens,
                      size_t argc,
                      const uint8_t *input,
                      size_t input_len,
                      uint64_t timeout_ms,
                      size_t limit,
                      const jev_env_pair_t *env,
                      size_t env_count,
                      bool has_env,
                      atomic_bool *cancel_flag,
                      jev_proc_raw_t *out,
                      jev_err_t *err) {
    jev_supervise_t s;
    jev_supervise_init(&s, argv, argc, timeout_ms);
    s.arg_lens = arg_lens;
    s.input = input;
    s.input_len = input_len;
    s.limit = limit;
    s.env = env;
    s.env_count = env_count;
    s.has_env = has_env;
    s.cancel_flag = cancel_flag;
    s.bytes_input = true;
    return jev_proc_supervise_bytes(&s, out, err);
}

#else
typedef int jev_proc_win_unused_tu_t;
#endif /* defined(_WIN32) */
