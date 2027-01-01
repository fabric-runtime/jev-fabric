#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "jev_store.h"
#include "jev_streams.h"
#include "jev_sys.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Windows Private Storage Root & Job Files Driver
 * Port of crates/jev-fabric/src/store/{mod,win}.rs
 * - Rejects symlinks/junctions via FILE_FLAG_OPEN_REPARSE_POINT and
 *   FILE_ATTRIBUTE_REPARSE_POINT
 * - Enforces single-link regular files via GetFileInformationByHandle
 * - Uses kernel-owned LockFileEx advisory leases on .lease
 * ========================================================================= */

#define STORE_PATH_MAX ((size_t)4096u)

#define WIN_EPERM       ((int32_t)1)
#define WIN_ENOENT      ((int32_t)2)
#define WIN_EIO         ((int32_t)5)
#define WIN_EWOULDBLOCK ((int32_t)11)
#define WIN_EBUSY       ((int32_t)16)
#define WIN_ENOTDIR     ((int32_t)20)
#define WIN_EINVAL      ((int32_t)22)
#define WIN_EFBIG       ((int32_t)27)
#define WIN_ENOSPC      ((int32_t)28)
#define WIN_EPIPE       ((int32_t)32)

static atomic_intptr_t g_claimed_lease = 0;
static atomic_uint_fast64_t g_id_seq = 1u;

/* ---- Cross-platform OS file handle helpers ------------------------------ */

static void close_handle_quietly(HANDLE h) {
    if (h != NULL && h != INVALID_HANDLE_VALUE) {
        (void)CloseHandle(h);
    }
}

void jev_lease_release(jev_lease_t *lease) {
    if (!lease) return;
    if (jev_fd_valid(lease->fd)) {
        close_handle_quietly((HANDLE)lease->fd);
        lease->fd = JEV_INVALID_FD;
    }
}

void jev_fd_close(jev_fd_t fd) {
    if (jev_fd_valid(fd)) {
        close_handle_quietly((HANDLE)fd);
    }
}

bool jev_fd_read_at(jev_fd_t fd, uint64_t offset, uint8_t *buf, size_t len,
                    size_t *out_read, jev_err_t *err) {
    if (out_read) *out_read = 0u;
    if (len == 0u) return true;
    if (!jev_fd_valid(fd) || !buf) {
        jev_err_set(err, WIN_EINVAL, "native file operation failed");
        return false;
    }
    size_t used = 0u;
    while (used < len) {
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        uint64_t off = offset + (uint64_t)used;
        ov.Offset = (DWORD)(off & UINT64_C(0xFFFFFFFF));
        ov.OffsetHigh = (DWORD)(off >> 32u);
        size_t rem = len - used;
        DWORD chunk = rem > UINT32_C(0x7FFFFFFF) ? UINT32_C(0x7FFFFFFF) : (DWORD)rem;
        DWORD got = 0u;
        if (!ReadFile((HANDLE)fd, buf + used, chunk, &got, &ov)) {
            DWORD le = GetLastError();
            if (le == ERROR_HANDLE_EOF) break;
            jev_err_set(err, (int32_t)(le != 0u ? le : (DWORD)WIN_EIO),
                        "native file operation failed");
            return false;
        }
        if (got == 0u) break;
        used += (size_t)got;
    }
    if (out_read) *out_read = used;
    return true;
}

bool jev_fd_write_at(jev_fd_t fd, uint64_t offset, const uint8_t *data, size_t len,
                     jev_err_t *err) {
    if (len == 0u) return true;
    if (!jev_fd_valid(fd) || !data) {
        jev_err_set(err, WIN_EINVAL, "native file operation failed");
        return false;
    }
    size_t used = 0u;
    while (used < len) {
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        uint64_t off = offset + (uint64_t)used;
        ov.Offset = (DWORD)(off & UINT64_C(0xFFFFFFFF));
        ov.OffsetHigh = (DWORD)(off >> 32u);
        size_t rem = len - used;
        DWORD chunk = rem > UINT32_C(0x7FFFFFFF) ? UINT32_C(0x7FFFFFFF) : (DWORD)rem;
        DWORD wrote = 0u;
        if (!WriteFile((HANDLE)fd, data + used, chunk, &wrote, &ov)) {
            DWORD le = GetLastError();
            jev_err_set(err, (int32_t)(le != 0u ? le : (DWORD)WIN_EIO),
                        "native file operation failed");
            return false;
        }
        if (wrote == 0u) {
            jev_err_set(err, WIN_EIO, "native file operation failed");
            return false;
        }
        used += (size_t)wrote;
    }
    return true;
}

bool jev_fd_write_all(jev_fd_t fd, const uint8_t *data, size_t len, jev_err_t *err) {
    if (len == 0u) return true;
    if (!jev_fd_valid(fd) || !data) {
        jev_err_set(err, WIN_EINVAL, "native file operation failed");
        return false;
    }
    size_t used = 0u;
    while (used < len) {
        size_t rem = len - used;
        DWORD chunk = rem > UINT32_C(0x7FFFFFFF) ? UINT32_C(0x7FFFFFFF) : (DWORD)rem;
        DWORD wrote = 0u;
        if (!WriteFile((HANDLE)fd, data + used, chunk, &wrote, NULL)) {
            DWORD le = GetLastError();
            jev_err_set(err, (int32_t)(le != 0u ? le : (DWORD)WIN_EIO),
                        "native file operation failed");
            return false;
        }
        if (wrote == 0u) {
            jev_err_set(err, WIN_EIO, "native file operation failed");
            return false;
        }
        used += (size_t)wrote;
    }
    return true;
}

bool jev_fd_read_some(jev_fd_t fd, uint8_t *buf, size_t cap,
                      size_t *out_read, jev_err_t *err) {
    if (out_read) *out_read = 0u;
    if (cap == 0u) return true;
    if (!jev_fd_valid(fd) || !buf) {
        jev_err_set(err, WIN_EINVAL, "native file operation failed");
        return false;
    }
    DWORD chunk = cap > UINT32_C(0x7FFFFFFF) ? UINT32_C(0x7FFFFFFF) : (DWORD)cap;
    DWORD got = 0u;
    if (!ReadFile((HANDLE)fd, buf, chunk, &got, NULL)) {
        DWORD le = GetLastError();
        if (le == ERROR_BROKEN_PIPE || le == ERROR_HANDLE_EOF) {
            if (out_read) *out_read = 0u;
            return true;
        }
        jev_err_set(err, (int32_t)(le != 0u ? le : (DWORD)WIN_EIO),
                    "native file operation failed");
        return false;
    }
    if (out_read) *out_read = (size_t)got;
    return true;
}

bool jev_fd_size(jev_fd_t fd, uint64_t *out_size, jev_err_t *err) {
    if (out_size) *out_size = 0u;
    if (!jev_fd_valid(fd) || !out_size) {
        jev_err_set(err, WIN_EINVAL, "native file operation failed");
        return false;
    }
    LARGE_INTEGER li;
    if (!GetFileSizeEx((HANDLE)fd, &li)) {
        DWORD le = GetLastError();
        jev_err_set(err, (int32_t)(le != 0u ? le : (DWORD)WIN_EIO),
                    "native file operation failed");
        return false;
    }
    *out_size = li.QuadPart > 0 ? (uint64_t)li.QuadPart : 0u;
    return true;
}

/* ---- UTF-8 / UTF-16 & internal helpers ---------------------------------- */

static bool fail_store(jev_err_t *err, int32_t code) {
    jev_err_set(err, code, JEV_STORE_FAILED);
    return false;
}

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

static char *join_path(const char *a, const char *b) {
    size_t al = strlen(a);
    size_t bl = strlen(b);
    bool sep = al > 0u && a[al - 1u] != '\\' && a[al - 1u] != '/';
    char *out = (char *)jev_xmalloc(al + (sep ? 1u : 0u) + bl + 1u);
    memcpy(out, a, al);
    size_t pos = al;
    if (sep) out[pos++] = '\\';
    memcpy(out + pos, b, bl);
    out[pos + bl] = '\0';
    return out;
}

bool jev_store_is_id(const char *s, size_t len) {
    if (!s || len != JEV_STORE_ID_LEN) return false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!ok) return false;
    }
    return true;
}

static bool is_leaf(const char *s, size_t len) {
    if (!s || len == 0u || len > JEV_STORE_LEAF_MAX || s[0] == '.') return false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-';
        if (!ok) return false;
    }
    return true;
}

static uint64_t unix_epoch_ms_now(void) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32u) | (uint64_t)ft.dwLowDateTime;
    const uint64_t epoch_diff = UINT64_C(116444736000000000);
    if (t <= epoch_diff) return 0u;
    return (t - epoch_diff) / UINT64_C(10000);
}

static void random_hex_buf(char out[33]) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t now = ((uint64_t)ft.dwHighDateTime << 32u) | (uint64_t)ft.dwLowDateTime;
    uint64_t pid = (uint64_t)GetCurrentProcessId();
    uint64_t seq = (uint64_t)atomic_fetch_add_explicit(&g_id_seq, 1u, memory_order_relaxed);
    uint64_t a = now ^ (seq * UINT64_C(0x9E3779B97F4A7C15));
    uint64_t b = (pid << 32u) ^ a ^ UINT64_C(0xBF58476D1CE4E5B9);
    a ^= a >> 33u; a *= UINT64_C(0xFF51AFD7ED558CCD); a ^= a >> 33u;
    b ^= b >> 33u; b *= UINT64_C(0xC4CEB9FE1A85EC53); b ^= b >> 33u;
    uint8_t bytes[16];
    memcpy(bytes, &a, 8u);
    memcpy(bytes + 8u, &b, 8u);
    static const char HEX[17] = "0123456789abcdef";
    for (size_t i = 0u; i < 16u; i++) {
        out[i * 2u] = HEX[(bytes[i] >> 4u) & 0xFu];
        out[i * 2u + 1u] = HEX[bytes[i] & 0xFu];
    }
    out[32] = '\0';
}

/* Returns: 1 = exists & safe dir, 0 = does not exist, -1 = error (*out_code set). */
static int check_no_reparse_dir(const char *path, int32_t *out_code) {
    wchar_t *w = utf8_to_wide_n(path, strlen(path));
    if (!w) { *out_code = WIN_EINVAL; return -1; }
    DWORD attrs = GetFileAttributesW(w);
    free(w);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        DWORD le = GetLastError();
        if (le == ERROR_FILE_NOT_FOUND || le == ERROR_PATH_NOT_FOUND) return 0;
        *out_code = WIN_EIO;
        return -1;
    }
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0u) {
        *out_code = WIN_ENOTDIR;
        return -1;
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
        *out_code = WIN_ENOTDIR;
        return -1;
    }
    return 1;
}

static void write_gitignore_win(const char *root) {
    char *p = join_path(root, ".gitignore");
    wchar_t *w = utf8_to_wide_n(p, strlen(p));
    free(p);
    if (!w) return;
    HANDLE h = CreateFileW(w, FILE_GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    free(w);
    if (h != INVALID_HANDLE_VALUE) {
        static const uint8_t content[2] = { '*', '\n' };
        DWORD wrote = 0u;
        (void)WriteFile(h, content, 2u, &wrote, NULL);
        CloseHandle(h);
    }
}

static bool open_root_at(const char *home, size_t home_len, bool has_home,
                         char **out_path, bool *out_created, int32_t *out_code) {
    *out_path = NULL;
    *out_created = false;
    const char *raw = has_home ? home : ".jev-fabric-native";
    size_t raw_len = has_home ? home_len : strlen(".jev-fabric-native");
    if (!raw || raw_len == 0u || raw_len >= STORE_PATH_MAX
        || memchr(raw, '\0', raw_len) != NULL) {
        *out_code = WIN_EINVAL;
        return false;
    }

    jev_buf_t cur;
    jev_buf_init(&cur);
    size_t i = 0u;
    if (raw_len >= 2u && ((raw[0] >= 'A' && raw[0] <= 'Z') || (raw[0] >= 'a' && raw[0] <= 'z'))
        && raw[1] == ':') {
        jev_buf_append(&cur, raw, 2u);
        i = 2u;
        if (i < raw_len && (raw[i] == '\\' || raw[i] == '/')) {
            jev_buf_push(&cur, '\\');
            i++;
        }
    } else if (raw_len >= 2u && raw[0] == '\\' && raw[1] == '\\') {
        jev_buf_append_c(&cur, "\\\\");
        i = 2u;
    } else if (raw[0] == '\\' || raw[0] == '/') {
        jev_buf_push(&cur, '\\');
        i = 1u;
    }

    bool created = false;
    while (i < raw_len) {
        while (i < raw_len && (raw[i] == '\\' || raw[i] == '/')) i++;
        size_t seg_start = i;
        while (i < raw_len && raw[i] != '\\' && raw[i] != '/') i++;
        size_t seg_len = i - seg_start;
        if (seg_len == 0u) continue;
        if ((seg_len == 1u && raw[seg_start] == '.')
            || (seg_len == 2u && raw[seg_start] == '.' && raw[seg_start + 1u] == '.')) {
            jev_buf_free(&cur);
            *out_code = WIN_EINVAL;
            return false;
        }
        if (cur.len > 0u && cur.data[cur.len - 1u] != '\\' && cur.data[cur.len - 1u] != '/') {
            jev_buf_push(&cur, '\\');
        }
        jev_buf_append(&cur, raw + seg_start, seg_len);
        created = false;
        int chk = check_no_reparse_dir(jev_buf_cstr(&cur), out_code);
        if (chk < 0) {
            jev_buf_free(&cur);
            return false;
        }
        if (chk == 0) {
            wchar_t *w = utf8_to_wide_n(jev_buf_cstr(&cur), cur.len);
            if (!w) { jev_buf_free(&cur); *out_code = WIN_EINVAL; return false; }
            if (CreateDirectoryW(w, NULL)) {
                created = true;
            } else {
                DWORD le = GetLastError();
                if (le != ERROR_ALREADY_EXISTS) {
                    free(w);
                    jev_buf_free(&cur);
                    *out_code = WIN_EIO;
                    return false;
                }
            }
            free(w);
            int chk2 = check_no_reparse_dir(jev_buf_cstr(&cur), out_code);
            if (chk2 <= 0) {
                jev_buf_free(&cur);
                if (chk2 == 0) *out_code = WIN_EIO;
                return false;
            }
        }
    }

    if (cur.len == 0u) {
        jev_buf_free(&cur);
        *out_code = WIN_EINVAL;
        return false;
    }
    if (!has_home && created) {
        write_gitignore_win(jev_buf_cstr(&cur));
    }
    *out_path = jev_buf_take(&cur, NULL);
    *out_created = created;
    return true;
}

static bool open_root_env(char **out_path, bool *out_created, int32_t *out_code) {
    const char *env = getenv("JEV_FABRIC_HOME");
    if (env) return open_root_at(env, strlen(env), true, out_path, out_created, out_code);
    return open_root_at(NULL, 0u, false, out_path, out_created, out_code);
}

static char *open_job_path(const char *id, size_t id_len, int32_t *out_code) {
    if (!jev_store_is_id(id, id_len)) {
        *out_code = WIN_EINVAL;
        return NULL;
    }
    char *root = NULL;
    bool created = false;
    if (!open_root_env(&root, &created, out_code)) return NULL;
    char id_c[JEV_STORE_ID_LEN + 1u];
    memcpy(id_c, id, JEV_STORE_ID_LEN);
    id_c[JEV_STORE_ID_LEN] = '\0';
    char *dir = join_path(root, id_c);
    free(root);
    int chk = check_no_reparse_dir(dir, out_code);
    if (chk <= 0) {
        free(dir);
        if (chk == 0) *out_code = WIN_ENOENT;
        return NULL;
    }
    return dir;
}

/* Returns: 1 = read file, 0 = not found, -1 = error (*out_code set). */
static int read_file_win(const char *path, size_t limit,
                         uint8_t **out_buf, size_t *out_len, int32_t *out_code) {
    *out_buf = NULL;
    *out_len = 0u;
    wchar_t *w = utf8_to_wide_n(path, strlen(path));
    if (!w) { *out_code = WIN_EINVAL; return -1; }
    HANDLE h = CreateFileW(w, FILE_GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD le = GetLastError();
        if (le == ERROR_FILE_NOT_FOUND || le == ERROR_PATH_NOT_FOUND) return 0;
        *out_code = WIN_EPERM;
        return -1;
    }

    BY_HANDLE_FILE_INFORMATION info;
    memset(&info, 0, sizeof(info));
    if (!GetFileInformationByHandle(h, &info)) {
        CloseHandle(h);
        *out_code = WIN_EIO;
        return -1;
    }
    if ((info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0u
        || info.nNumberOfLinks != 1u) {
        CloseHandle(h);
        *out_code = WIN_EPERM;
        return -1;
    }
    uint64_t size = ((uint64_t)info.nFileSizeHigh << 32u) | (uint64_t)info.nFileSizeLow;
    if (size > (uint64_t)limit) {
        CloseHandle(h);
        *out_code = WIN_EFBIG;
        return -1;
    }

    jev_buf_t b;
    jev_buf_init_cap(&b, (size_t)size + 1u);
    uint8_t chunk[8192];
    for (;;) {
        size_t max_left = (limit + 1u) > b.len ? ((limit + 1u) - b.len) : 0u;
        DWORD to_read = (DWORD)(sizeof(chunk) < max_left ? sizeof(chunk) : max_left);
        if (to_read == 0u) break;
        DWORD got = 0u;
        if (!ReadFile(h, chunk, to_read, &got, NULL)) {
            jev_buf_free(&b);
            CloseHandle(h);
            *out_code = WIN_EIO;
            return -1;
        }
        if (got == 0u) break;
        jev_buf_append(&b, chunk, (size_t)got);
        if (b.len > limit) {
            jev_buf_free(&b);
            CloseHandle(h);
            *out_code = WIN_EFBIG;
            return -1;
        }
    }
    CloseHandle(h);

    size_t len = 0u;
    char *taken = jev_buf_take(&b, &len);
    *out_buf = (uint8_t *)taken;
    *out_len = len;
    return 1;
}

static HANDLE open_locked_file(const char *path, bool nonblock, int32_t *out_code) {
    wchar_t *w = utf8_to_wide_n(path, strlen(path));
    if (!w) { *out_code = WIN_EINVAL; return INVALID_HANDLE_VALUE; }
    HANDLE h = CreateFileW(w, FILE_GENERIC_READ | FILE_GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) {
        *out_code = WIN_EPERM;
        return INVALID_HANDLE_VALUE;
    }
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    DWORD flags = LOCKFILE_EXCLUSIVE_LOCK | (nonblock ? LOCKFILE_FAIL_IMMEDIATELY : 0u);
    if (!LockFileEx(h, flags, 0u, 1u, 0u, &ov)) {
        DWORD le = GetLastError();
        CloseHandle(h);
        *out_code = (nonblock && le == ERROR_LOCK_VIOLATION) ? WIN_EWOULDBLOCK : WIN_EIO;
        return INVALID_HANDLE_VALUE;
    }
    return h;
}

static bool write_all_handle(HANDLE h, const uint8_t *data, size_t len) {
    size_t pos = 0u;
    while (pos < len) {
        size_t rem = len - pos;
        DWORD chunk = rem > UINT32_C(0x7FFFFFFF) ? UINT32_C(0x7FFFFFFF) : (DWORD)rem;
        DWORD wrote = 0u;
        if (!WriteFile(h, data + pos, chunk, &wrote, NULL) || wrote == 0u) return false;
        pos += (size_t)wrote;
    }
    return true;
}

static bool path_exists_win(const char *path) {
    wchar_t *w = utf8_to_wide_n(path, strlen(path));
    if (!w) return false;
    DWORD attrs = GetFileAttributesW(w);
    free(w);
    return attrs != INVALID_FILE_ATTRIBUTES;
}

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

/* ---- Public API --------------------------------------------------------- */

char *jev_store_clock_ms(size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_buf_append_u64(&b, unix_epoch_ms_now());
    return jev_buf_take(&b, out_len);
}

bool jev_store_self_path(char **out_path, size_t *out_len, jev_err_t *err) {
    if (out_path) *out_path = NULL;
    if (out_len) *out_len = 0u;
    if (!out_path) return fail_store(err, WIN_EIO);
    wchar_t wbuf[32768];
    DWORD n = GetModuleFileNameW(NULL, wbuf, 32768u);
    if (n == 0u || n >= 32768u) {
        return fail_store(err, WIN_EIO);
    }
    wbuf[n] = 0;
    size_t len = 0u;
    char *utf8 = wide_to_utf8(wbuf, &len);
    *out_path = utf8;
    if (out_len) *out_len = len;
    return true;
}

char *jev_store_parent_pid(size_t *out_len) {
    if (out_len) *out_len = 1u;
    return jev_xstrndup("0", 1u);
}

bool jev_store_answer_at(const char *home, size_t home_len, bool has_home,
                         char **out_answer, size_t *out_len, jev_err_t *err) {
    if (out_answer) *out_answer = NULL;
    if (out_len) *out_len = 0u;
    if (!out_answer) return fail_store(err, WIN_EINVAL);

    char *root = NULL;
    bool created = false;
    int32_t code = 0;
    if (!open_root_at(home, home_len, has_home, &root, &created, &code)) {
        return fail_store(err, code);
    }
    char *marker = join_path(root, JEV_STORE_NAME);
    free(root);

    uint8_t *bytes = NULL;
    size_t bytes_len = 0u;
    int rc = 0;
    for (int tries = 0; tries < 20; tries++) {
        code = 0;
        rc = read_file_win(marker, JEV_STORE_MAX, &bytes, &bytes_len, &code);
        if (rc >= 0) break;
        if (code == WIN_EPERM && tries < 19) {
            jev_sys_sleep_ms(1u);
            continue;
        }
        free(marker);
        return fail_store(err, code);
    }
    free(marker);

    jev_buf_t out;
    jev_buf_init(&out);
    jev_buf_push(&out, created ? '+' : '=');
    if (rc == 1 && bytes) {
        jev_streams_text_into(&out, bytes, bytes_len);
    }
    free(bytes);
    *out_answer = jev_buf_take(&out, out_len);
    return true;
}

bool jev_store_adopt_marker_at(const char *home, size_t home_len, bool has_home,
                               const char *text, size_t text_len,
                               char **out_status, size_t *out_len, jev_err_t *err) {
    if (out_status) *out_status = NULL;
    if (out_len) *out_len = 0u;

    char *root = NULL;
    bool created = false;
    int32_t code = 0;
    if (!open_root_at(home, home_len, has_home, &root, &created, &code)) {
        return fail_store(err, code);
    }
    char *marker = join_path(root, JEV_STORE_NAME);
    free(root);
    wchar_t *w = utf8_to_wide_n(marker, strlen(marker));
    free(marker);
    if (!w) return fail_store(err, WIN_EINVAL);

    HANDLE h = CreateFileW(w, FILE_GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD le = (h == INVALID_HANDLE_VALUE) ? GetLastError() : 0u;
    free(w);

    const char *status = NULL;
    if (h != INVALID_HANDLE_VALUE) {
        bool ok = write_all_handle(h, (const uint8_t *)text, text_len);
        (void)FlushFileBuffers(h);
        CloseHandle(h);
        if (!ok) return fail_store(err, WIN_EIO);
        status = "written";
    } else if (le == ERROR_FILE_EXISTS || le == ERROR_ALREADY_EXISTS) {
        status = "exists";
    } else {
        return fail_store(err, WIN_EIO);
    }

    if (out_status) {
        size_t slen = strlen(status);
        *out_status = jev_xstrndup(status, slen);
        if (out_len) *out_len = slen;
    }
    return true;
}

bool jev_store_attempt_at(const char *home, size_t home_len, bool has_home,
                          bool mutating, jev_err_t *err) {
    char *answer = NULL;
    size_t answer_len = 0u;
    if (!jev_store_answer_at(home, home_len, has_home, &answer, &answer_len, err)) {
        return false;
    }
    jev_store_decision_t dec = jev_store_decide(answer, answer_len, mutating);
    free(answer);
    if (dec.kind == JEV_STORE_ACCEPT) {
        jev_store_decision_free(&dec);
        return true;
    }
    if (dec.kind == JEV_STORE_REFUSE) {
        jev_err_set(err, JEV_STORE_REFUSED_CODE, dec.reason ? dec.reason : JEV_STORE_UNREADABLE_MSG);
        jev_store_decision_free(&dec);
        return false;
    }
    jev_store_decision_free(&dec);
    return jev_store_adopt_marker_at(home, home_len, has_home,
                                     JEV_STORE_MARKER, strlen(JEV_STORE_MARKER),
                                     NULL, NULL, err);
}

bool jev_store_attempt(bool mutating, jev_err_t *err) {
    const char *env = getenv("JEV_FABRIC_HOME");
    if (env) return jev_store_attempt_at(env, strlen(env), true, mutating, err);
    return jev_store_attempt_at(NULL, 0u, false, mutating, err);
}

bool jev_store_make(size_t max_jobs, char **out_id, size_t *out_len, jev_err_t *err) {
    if (out_id) *out_id = NULL;
    if (out_len) *out_len = 0u;
    if (!out_id) return fail_store(err, WIN_EINVAL);
    if (!jev_store_attempt(true, err)) return false;
    if (max_jobs == 0u || max_jobs > JEV_STORE_JOBS_MAX) return fail_store(err, WIN_EINVAL);

    char *root = NULL;
    bool created = false;
    int32_t code = 0;
    if (!open_root_env(&root, &created, &code)) return fail_store(err, code);

    char *pat = join_path(root, "*");
    wchar_t *wpat = utf8_to_wide_n(pat, strlen(pat));
    free(pat);
    if (!wpat) { free(root); return fail_store(err, WIN_EIO); }

    WIN32_FIND_DATAW fd;
    HANDLE fh = FindFirstFileW(wpat, &fd);
    free(wpat);
    size_t count = 0u;
    if (fh != INVALID_HANDLE_VALUE) {
        do {
            if (count >= max_jobs) break;
            if (fd.cFileName[0] != L'.') count++;
        } while (FindNextFileW(fh, &fd));
        FindClose(fh);
    }

    if (count >= max_jobs) {
        free(root);
        return fail_store(err, WIN_ENOSPC);
    }

    char id[33];
    random_hex_buf(id);
    char *job_dir = join_path(root, id);
    free(root);
    wchar_t *wdir = utf8_to_wide_n(job_dir, strlen(job_dir));
    free(job_dir);
    if (!wdir || !CreateDirectoryW(wdir, NULL)) {
        free(wdir);
        return fail_store(err, WIN_EIO);
    }
    free(wdir);

    *out_id = jev_xstrndup(id, JEV_STORE_ID_LEN);
    if (out_len) *out_len = JEV_STORE_ID_LEN;
    return true;
}

bool jev_store_put(const char *id, size_t id_len,
                   const char *name, size_t name_len,
                   const char *text, size_t text_len,
                   jev_err_t *err) {
    if (!jev_store_is_id(id, id_len) || !is_leaf(name, name_len)
        || text_len > JEV_STORE_TEXT_MAX || (text_len > 0u && !text)) {
        return fail_store(err, WIN_EINVAL);
    }
    int32_t code = 0;
    char *dir = open_job_path(id, id_len, &code);
    if (!dir) return fail_store(err, code);

    char hex[33];
    random_hex_buf(hex);
    char temp_name[40];
    snprintf(temp_name, sizeof(temp_name), ".%s.tmp", hex);
    char name_c[JEV_STORE_LEAF_MAX + 1u];
    memcpy(name_c, name, name_len);
    name_c[name_len] = '\0';

    char *temp_path = join_path(dir, temp_name);
    char *target_path = join_path(dir, name_c);
    free(dir);

    wchar_t *w_temp = utf8_to_wide_n(temp_path, strlen(temp_path));
    wchar_t *w_target = utf8_to_wide_n(target_path, strlen(target_path));
    free(temp_path);
    free(target_path);
    if (!w_temp || !w_target) {
        free(w_temp);
        free(w_target);
        return fail_store(err, WIN_EIO);
    }

    HANDLE h = CreateFileW(w_temp, FILE_GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        free(w_temp);
        free(w_target);
        return fail_store(err, WIN_EIO);
    }
    bool ok = write_all_handle(h, (const uint8_t *)text, text_len);
    (void)FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok || !MoveFileExW(w_temp, w_target, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        (void)DeleteFileW(w_temp);
        free(w_temp);
        free(w_target);
        return fail_store(err, WIN_EIO);
    }
    free(w_temp);
    free(w_target);
    return true;
}

bool jev_store_claim(const char *id, size_t id_len, jev_err_t *err) {
    int32_t code = 0;
    char *dir = open_job_path(id, id_len, &code);
    if (!dir) return fail_store(err, code);
    if (atomic_load_explicit(&g_claimed_lease, memory_order_seq_cst) != 0) {
        free(dir);
        return fail_store(err, WIN_EBUSY);
    }
    char *lease_path = join_path(dir, ".lease");
    free(dir);
    HANDLE h = open_locked_file(lease_path, true, &code);
    free(lease_path);
    if (h == INVALID_HANDLE_VALUE) return fail_store(err, code);
    intptr_t expected = 0;
    if (!atomic_compare_exchange_strong_explicit(
            &g_claimed_lease, &expected, (intptr_t)h,
            memory_order_seq_cst, memory_order_seq_cst)) {
        CloseHandle(h);
        return fail_store(err, WIN_EBUSY);
    }
    return true;
}

bool jev_store_hold(const char *id, size_t id_len, jev_lease_t *out_lease, jev_err_t *err) {
    if (out_lease) out_lease->fd = JEV_INVALID_FD;
    if (!out_lease) return fail_store(err, WIN_EINVAL);
    int32_t code = 0;
    char *dir = open_job_path(id, id_len, &code);
    if (!dir) return fail_store(err, code);
    char *lease_path = join_path(dir, ".lease");
    free(dir);
    HANDLE h = open_locked_file(lease_path, true, &code);
    free(lease_path);
    if (h == INVALID_HANDLE_VALUE) return fail_store(err, code);
    out_lease->fd = (jev_fd_t)h;
    return true;
}

bool jev_store_open_spool(const char *id, size_t id_len,
                          const char *name, size_t name_len,
                          bool writing, jev_fd_t *out_fd, jev_err_t *err) {
    if (out_fd) *out_fd = JEV_INVALID_FD;
    if (!jev_store_is_id(id, id_len) || !is_leaf(name, name_len) || !out_fd) {
        return fail_store(err, WIN_EINVAL);
    }
    int32_t code = 0;
    char *dir = open_job_path(id, id_len, &code);
    if (!dir) return fail_store(err, code);
    char name_c[JEV_STORE_LEAF_MAX + 1u];
    memcpy(name_c, name, name_len);
    name_c[name_len] = '\0';
    char *path = join_path(dir, name_c);
    free(dir);
    wchar_t *w = utf8_to_wide_n(path, strlen(path));
    free(path);
    if (!w) return fail_store(err, WIN_EIO);
    HANDLE h = CreateFileW(w, writing ? FILE_GENERIC_WRITE : FILE_GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, writing ? CREATE_NEW : OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) {
        return fail_store(err, writing ? WIN_EIO : WIN_ENOENT);
    }
    *out_fd = (jev_fd_t)h;
    return true;
}

bool jev_store_reopen_spool_write(const char *id, size_t id_len,
                                  const char *name, size_t name_len,
                                  jev_fd_t *out_fd, jev_err_t *err) {
    if (out_fd) *out_fd = JEV_INVALID_FD;
    if (!jev_store_is_id(id, id_len) || !is_leaf(name, name_len) || !out_fd) {
        return fail_store(err, WIN_EINVAL);
    }
    int32_t code = 0;
    char *dir = open_job_path(id, id_len, &code);
    if (!dir) return fail_store(err, code);
    char name_c[JEV_STORE_LEAF_MAX + 1u];
    memcpy(name_c, name, name_len);
    name_c[name_len] = '\0';
    char *path = join_path(dir, name_c);
    free(dir);
    wchar_t *w = utf8_to_wide_n(path, strlen(path));
    free(path);
    if (!w) return fail_store(err, WIN_EIO);
    HANDLE h = CreateFileW(w, FILE_GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) return fail_store(err, WIN_EIO);
    *out_fd = (jev_fd_t)h;
    return true;
}

bool jev_store_present_in_job(const char *id, size_t id_len,
                              const char *name, size_t name_len) {
    if (!name || name_len == 0u || name_len > JEV_STORE_LEAF_MAX
        || memchr(name, '\0', name_len) != NULL) {
        return false;
    }
    int32_t code = 0;
    char *dir = open_job_path(id, id_len, &code);
    if (!dir) return false;
    char name_c[JEV_STORE_LEAF_MAX + 1u];
    memcpy(name_c, name, name_len);
    name_c[name_len] = '\0';
    char *path = join_path(dir, name_c);
    free(dir);
    bool exists = path_exists_win(path);
    free(path);
    return exists;
}

static void quote_win_arg(jev_buf_t *out, const char *arg, size_t len) {
    bool need_quotes = (len == 0u);
    for (size_t i = 0u; i < len && !need_quotes; i++) {
        if (arg[i] == ' ' || arg[i] == '\t' || arg[i] == '"') need_quotes = true;
    }
    if (!need_quotes) {
        jev_buf_append(out, arg, len);
        return;
    }
    jev_buf_push(out, '"');
    size_t bs = 0u;
    for (size_t i = 0u; i < len; i++) {
        if (arg[i] == '\\') {
            bs++;
        } else if (arg[i] == '"') {
            for (size_t k = 0u; k < bs * 2u + 1u; k++) jev_buf_push(out, '\\');
            jev_buf_push(out, '"');
            bs = 0u;
        } else {
            for (size_t k = 0u; k < bs; k++) jev_buf_push(out, '\\');
            bs = 0u;
            jev_buf_push(out, arg[i]);
        }
    }
    for (size_t k = 0u; k < bs * 2u; k++) jev_buf_push(out, '\\');
    jev_buf_push(out, '"');
}

bool jev_store_spawn_detached(const char *const *argv,
                              const size_t *arg_lens,
                              size_t argc,
                              jev_err_t *err) {
    if (argc == 0u || !argv || !argv[0]) return fail_store(err, WIN_EINVAL);
    static const DWORD std_ids[3] = { STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE };
    for (size_t i = 0u; i < 3u; i++) {
        HANDLE h = GetStdHandle(std_ids[i]);
        if (h != NULL && h != INVALID_HANDLE_VALUE) {
            (void)SetHandleInformation(h, HANDLE_FLAG_INHERIT, 0u);
        }
    }

    jev_buf_t cmd;
    jev_buf_init(&cmd);
    for (size_t i = 0u; i < argc; i++) {
        if (i > 0u) jev_buf_push(&cmd, ' ');
        size_t l = arg_lens ? arg_lens[i] : strlen(argv[i]);
        quote_win_arg(&cmd, argv[i], l);
    }
    size_t l0 = arg_lens ? arg_lens[0] : strlen(argv[0]);
    wchar_t *w_app = utf8_to_wide_n(argv[0], l0);
    wchar_t *w_cmd = utf8_to_wide_n(jev_buf_cstr(&cmd), cmd.len);
    jev_buf_free(&cmd);
    if (!w_app || !w_cmd) {
        free(w_app);
        free(w_cmd);
        return fail_store(err, WIN_EIO);
    }

    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = (DWORD)sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE nul_r = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    HANDLE nul_w = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);

    STARTUPINFOW si;
    memset(&si, 0, sizeof(si));
    si.cb = (DWORD)sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul_r;
    si.hStdOutput = nul_w;
    si.hStdError = nul_w;

    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));
    BOOL ok = CreateProcessW(w_app, w_cmd, NULL, NULL, TRUE,
                             CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP,
                             NULL, NULL, &si, &pi);
    free(w_app);
    free(w_cmd);
    close_handle_quietly(nul_r);
    close_handle_quietly(nul_w);
    if (!ok) return fail_store(err, WIN_EIO);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

bool jev_store_enqueue(const char *id, size_t id_len,
                       const char *text, size_t text_len,
                       bool close_after, size_t limit,
                       size_t *out_queued, jev_err_t *err) {
    if (out_queued) *out_queued = 0u;
    if (!jev_store_is_id(id, id_len) || limit > JEV_STORE_TEXT_MAX
        || (text_len > 0u && !text)) {
        return fail_store(err, WIN_EINVAL);
    }
    int32_t code = 0;
    char *dir = open_job_path(id, id_len, &code);
    if (!dir) return fail_store(err, code);

    char *qpath = join_path(dir, "input.queue");
    char *cpath = join_path(dir, "input.closed");
    free(dir);

    HANDLE h = open_locked_file(qpath, false, &code);
    free(qpath);
    if (h == INVALID_HANDLE_VALUE) {
        free(cpath);
        return fail_store(err, code);
    }

    if (path_exists_win(cpath)) {
        CloseHandle(h);
        free(cpath);
        return fail_store(err, WIN_EPIPE);
    }

    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0) {
        CloseHandle(h);
        free(cpath);
        return fail_store(err, WIN_EIO);
    }
    size_t size = (size_t)sz.QuadPart;
    if (text_len > limit || size > limit - text_len) {
        CloseHandle(h);
        free(cpath);
        return fail_store(err, WIN_ENOSPC);
    }
    if (text_len > 0u) {
        LARGE_INTEGER zero;
        zero.QuadPart = 0;
        if (!SetFilePointerEx(h, zero, NULL, FILE_END)
            || !write_all_handle(h, (const uint8_t *)text, text_len)) {
            CloseHandle(h);
            free(cpath);
            return fail_store(err, WIN_EIO);
        }
    }
    if (close_after) {
        wchar_t *wc = utf8_to_wide_n(cpath, strlen(cpath));
        if (wc) {
            HANDLE ch = CreateFileW(wc, FILE_GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
            if (ch != INVALID_HANDLE_VALUE) CloseHandle(ch);
            free(wc);
        }
    }
    CloseHandle(h);
    free(cpath);
    if (out_queued) *out_queued = size + text_len;
    return true;
}

bool jev_store_dequeue(const char *id, size_t id_len,
                       size_t limit,
                       uint8_t **out_bytes, size_t *out_len,
                       jev_err_t *err) {
    if (out_bytes) *out_bytes = NULL;
    if (out_len) *out_len = 0u;
    if (!jev_store_is_id(id, id_len) || limit > JEV_STORE_TEXT_MAX || !out_bytes) {
        return fail_store(err, WIN_EINVAL);
    }
    int32_t code = 0;
    char *dir = open_job_path(id, id_len, &code);
    if (!dir) return fail_store(err, code);

    char *qpath = join_path(dir, "input.queue");
    char *cpath = join_path(dir, "input.closed");
    free(dir);

    HANDLE h = open_locked_file(qpath, false, &code);
    free(qpath);
    if (h == INVALID_HANDLE_VALUE) {
        free(cpath);
        return fail_store(err, code);
    }

    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0) {
        CloseHandle(h);
        free(cpath);
        return fail_store(err, WIN_EIO);
    }
    size_t size = (size_t)sz.QuadPart;
    if (size > limit) {
        CloseHandle(h);
        free(cpath);
        return fail_store(err, WIN_EFBIG);
    }

    uint8_t *out = (uint8_t *)jev_xmalloc(size + 2u);
    out[0] = path_exists_win(cpath) ? (uint8_t)'C' : (uint8_t)'O';
    free(cpath);

    LARGE_INTEGER zero;
    zero.QuadPart = 0;
    if (!SetFilePointerEx(h, zero, NULL, FILE_BEGIN)) {
        free(out);
        CloseHandle(h);
        return fail_store(err, WIN_EIO);
    }
    size_t used = 0u;
    while (used < size) {
        DWORD want = (DWORD)((size - used) > UINT32_C(0x7FFFFFFF) ? UINT32_C(0x7FFFFFFF) : (size - used));
        DWORD got = 0u;
        if (!ReadFile(h, out + 1u + used, want, &got, NULL) || got == 0u) {
            free(out);
            CloseHandle(h);
            return fail_store(err, WIN_EIO);
        }
        used += (size_t)got;
    }
    if (size > 0u) {
        if (!SetFilePointerEx(h, zero, NULL, FILE_BEGIN) || !SetEndOfFile(h)) {
            free(out);
            CloseHandle(h);
            return fail_store(err, WIN_EIO);
        }
    }
    CloseHandle(h);
    out[size + 1u] = 0u;
    *out_bytes = out;
    if (out_len) *out_len = size + 1u;
    return true;
}

bool jev_store_remove_job(const char *id, size_t id_len, jev_err_t *err) {
    int32_t code = 0;
    char *dir = open_job_path(id, id_len, &code);
    if (!dir) return fail_store(err, code);

    char *lpath = join_path(dir, ".lease");
    if (path_exists_win(lpath)) {
        int32_t lc = 0;
        HANDLE lh = open_locked_file(lpath, true, &lc);
        if (lh == INVALID_HANDLE_VALUE) {
            free(lpath);
            free(dir);
            return fail_store(err, WIN_EBUSY);
        }
        CloseHandle(lh);
    }
    free(lpath);

    char *pat = join_path(dir, "*");
    wchar_t *wpat = utf8_to_wide_n(pat, strlen(pat));
    free(pat);
    if (wpat) {
        WIN32_FIND_DATAW fd;
        HANDLE fh = FindFirstFileW(wpat, &fd);
        free(wpat);
        if (fh != INVALID_HANDLE_VALUE) {
            do {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                char *cname = wide_to_utf8(fd.cFileName, NULL);
                char *cpath = join_path(dir, cname);
                free(cname);
                wchar_t *wc = utf8_to_wide_n(cpath, strlen(cpath));
                free(cpath);
                if (wc) {
                    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
                        (void)DeleteFileW(wc);
                    }
                    free(wc);
                }
            } while (FindNextFileW(fh, &fd));
            FindClose(fh);
        }
    }

    wchar_t *wdir = utf8_to_wide_n(dir, strlen(dir));
    free(dir);
    BOOL ok = wdir != NULL && RemoveDirectoryW(wdir);
    free(wdir);
    if (!ok) return fail_store(err, WIN_EIO);
    return true;
}

bool jev_store_directory(const char *path, size_t path_len, jev_err_t *err) {
    if (!path || path_len == 0u || !is_abs_cwd_win(path, path_len)
        || path_len > JEV_STORE_DIRECTORY_MAX
        || memchr(path, '\0', path_len) != NULL) {
        return fail_store(err, WIN_EINVAL);
    }
    wchar_t *w = utf8_to_wide_n(path, path_len);
    if (!w) return fail_store(err, WIN_EIO);
    DWORD attrs = GetFileAttributesW(w);
    free(w);
    if (attrs == INVALID_FILE_ATTRIBUTES) return fail_store(err, WIN_EIO);
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0u) return fail_store(err, WIN_ENOTDIR);
    return true;
}

bool jev_store_list_ids(size_t max_ids,
                        jev_strvec_t *out_ids,
                        bool *out_truncated,
                        jev_err_t *err) {
    if (out_truncated) *out_truncated = false;
    if (!out_ids) return fail_store(err, WIN_EINVAL);
    if (!jev_store_attempt(false, err)) return false;

    char *root = NULL;
    bool created = false;
    int32_t code = 0;
    if (!open_root_env(&root, &created, &code)) return fail_store(err, code);

    char *pat = join_path(root, "*");
    free(root);
    wchar_t *wpat = utf8_to_wide_n(pat, strlen(pat));
    free(pat);
    if (!wpat) return fail_store(err, WIN_EIO);

    WIN32_FIND_DATAW fd;
    HANDLE fh = FindFirstFileW(wpat, &fd);
    free(wpat);
    bool truncated = false;
    if (fh != INVALID_HANDLE_VALUE) {
        do {
            size_t nlen = 0u;
            char *name = wide_to_utf8(fd.cFileName, &nlen);
            if (jev_store_is_id(name, nlen)) {
                if (out_ids->len >= max_ids) {
                    truncated = true;
                    free(name);
                    break;
                }
                jev_strvec_push_take(out_ids, name, nlen);
            } else {
                free(name);
            }
        } while (FindNextFileW(fh, &fd));
        FindClose(fh);
    }
    if (out_truncated) *out_truncated = truncated;
    return true;
}

bool jev_store_read_job_file(const char *id, size_t id_len,
                             const char *name, size_t name_len,
                             size_t limit,
                             char **out_text, size_t *out_len,
                             jev_err_t *err) {
    if (out_text) *out_text = NULL;
    if (out_len) *out_len = 0u;
    if (!jev_store_is_id(id, id_len) || !is_leaf(name, name_len)
        || limit > JEV_STORE_TEXT_MAX || !out_text) {
        return fail_store(err, WIN_EINVAL);
    }
    int32_t code = 0;
    char *dir = open_job_path(id, id_len, &code);
    if (!dir) return fail_store(err, code);
    char name_c[JEV_STORE_LEAF_MAX + 1u];
    memcpy(name_c, name, name_len);
    name_c[name_len] = '\0';
    char *path = join_path(dir, name_c);
    free(dir);

    uint8_t *bytes = NULL;
    size_t bytes_len = 0u;
    int rc = read_file_win(path, limit, &bytes, &bytes_len, &code);
    free(path);
    if (rc < 0) return fail_store(err, code);
    if (rc == 0 || !bytes) {
        free(bytes);
        *out_text = jev_xstrndup("", 0u);
        if (out_len) *out_len = 0u;
        return true;
    }
    size_t tlen = 0u;
    char *text = jev_streams_text(bytes, bytes_len, &tlen);
    free(bytes);
    *out_text = text;
    if (out_len) *out_len = tlen;
    return true;
}

bool jev_store_probe_lease(const char *id, size_t id_len,
                           bool *out_locked, jev_err_t *err) {
    if (out_locked) *out_locked = false;
    if (!out_locked) return fail_store(err, WIN_EINVAL);
    int32_t code = 0;
    char *dir = open_job_path(id, id_len, &code);
    if (!dir) return fail_store(err, code);
    char *lpath = join_path(dir, ".lease");
    free(dir);
    wchar_t *w = utf8_to_wide_n(lpath, strlen(lpath));
    free(lpath);
    if (!w) return fail_store(err, WIN_EIO);

    HANDLE h = CreateFileW(w, FILE_GENERIC_READ | FILE_GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD le = GetLastError();
        if (le == ERROR_FILE_NOT_FOUND || le == ERROR_PATH_NOT_FOUND) {
            *out_locked = false;
            return true;
        }
        return fail_store(err, WIN_EPERM);
    }
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    if (LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0u, 1u, 0u, &ov)) {
        (void)UnlockFileEx(h, 0u, 1u, 0u, &ov);
        CloseHandle(h);
        *out_locked = false;
        return true;
    }
    DWORD le = GetLastError();
    CloseHandle(h);
    if (le == ERROR_LOCK_VIOLATION) {
        *out_locked = true;
        return true;
    }
    return fail_store(err, WIN_EIO);
}

#else
typedef int jev_store_win_unused_tu_t;
#endif /* defined(_WIN32) */
