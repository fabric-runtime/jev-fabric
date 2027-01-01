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

#include "jev_store.h"
#include "jev_streams.h"
#include "jev_sys.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

/* =========================================================================
 * Unix Private Storage Root & Job Files Driver
 * Port of crates/jev-fabric/src/store/{mod,unix}.rs
 * ========================================================================= */

#define STORE_ARGS_MAX      ((size_t)69u)
#define STORE_ARG_BYTES_MAX ((size_t)4096u)

#if defined(__APPLE__)
#define STORE_PATH_MAX ((size_t)1024u)
#else
#define STORE_PATH_MAX ((size_t)4096u)
#endif

#define STORE_DIR_FLAGS (O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)

static atomic_int g_claimed_lease = -1;
static atomic_uint_fast64_t g_rand_seq = 1u;

/* ---- Cross-platform OS file handle helpers ------------------------------ */

void jev_lease_release(jev_lease_t *lease) {
    if (!lease) return;
    if (jev_fd_valid(lease->fd)) {
        jev_sys_close_quietly((int)lease->fd);
        lease->fd = JEV_INVALID_FD;
    }
}

void jev_fd_close(jev_fd_t fd) {
    if (jev_fd_valid(fd)) {
        jev_sys_close_quietly((int)fd);
    }
}

bool jev_fd_read_at(jev_fd_t fd, uint64_t offset, uint8_t *buf, size_t len,
                    size_t *out_read, jev_err_t *err) {
    if (out_read) *out_read = 0u;
    if (len == 0u) return true;
    if (!jev_fd_valid(fd) || !buf) {
        jev_err_set(err, EINVAL, "native file operation failed");
        return false;
    }
    size_t used = 0u;
    while (used < len) {
        ssize_t rc = pread((int)fd, buf + used, len - used, (off_t)(offset + (uint64_t)used));
        if (rc < 0) {
            int e = errno;
            if (e == EINTR) continue;
            jev_err_set(err, (int32_t)e, "native file operation failed");
            return false;
        }
        if (rc == 0) break;
        used += (size_t)rc;
    }
    if (out_read) *out_read = used;
    return true;
}

bool jev_fd_write_at(jev_fd_t fd, uint64_t offset, const uint8_t *data, size_t len,
                     jev_err_t *err) {
    if (len == 0u) return true;
    if (!jev_fd_valid(fd) || !data) {
        jev_err_set(err, EINVAL, "native file operation failed");
        return false;
    }
    size_t used = 0u;
    while (used < len) {
        ssize_t rc = pwrite((int)fd, data + used, len - used, (off_t)(offset + (uint64_t)used));
        if (rc < 0) {
            int e = errno;
            if (e == EINTR) continue;
            jev_err_set(err, (int32_t)e, "native file operation failed");
            return false;
        }
        if (rc == 0) {
            jev_err_set(err, EIO, "native file operation failed");
            return false;
        }
        used += (size_t)rc;
    }
    return true;
}

bool jev_fd_write_all(jev_fd_t fd, const uint8_t *data, size_t len, jev_err_t *err) {
    if (len == 0u) return true;
    if (!jev_fd_valid(fd) || !data) {
        jev_err_set(err, EINVAL, "native file operation failed");
        return false;
    }
    size_t used = 0u;
    while (used < len) {
        ssize_t rc = write((int)fd, data + used, len - used);
        if (rc < 0) {
            int e = errno;
            if (e == EINTR) continue;
            jev_err_set(err, (int32_t)e, "native file operation failed");
            return false;
        }
        if (rc == 0) {
            jev_err_set(err, EIO, "native file operation failed");
            return false;
        }
        used += (size_t)rc;
    }
    return true;
}

bool jev_fd_read_some(jev_fd_t fd, uint8_t *buf, size_t cap,
                      size_t *out_read, jev_err_t *err) {
    if (out_read) *out_read = 0u;
    if (cap == 0u) return true;
    if (!jev_fd_valid(fd) || !buf) {
        jev_err_set(err, EINVAL, "native file operation failed");
        return false;
    }
    for (;;) {
        ssize_t rc = read((int)fd, buf, cap);
        if (rc < 0) {
            int e = errno;
            if (e == EINTR) continue;
            jev_err_set(err, (int32_t)e, "native file operation failed");
            return false;
        }
        if (out_read) *out_read = (size_t)rc;
        return true;
    }
}

bool jev_fd_size(jev_fd_t fd, uint64_t *out_size, jev_err_t *err) {
    if (out_size) *out_size = 0u;
    if (!jev_fd_valid(fd) || !out_size) {
        jev_err_set(err, EINVAL, "native file operation failed");
        return false;
    }
    struct stat st;
    int e = 0;
    if (!jev_sys_fstat((int)fd, &st, &e)) {
        jev_err_set(err, (int32_t)e, "native file operation failed");
        return false;
    }
    *out_size = st.st_size > 0 ? (uint64_t)st.st_size : 0u;
    return true;
}

/* ---- Internal helpers --------------------------------------------------- */

static int32_t native_errno_code(int code) {
#if defined(__APPLE__)
    /* FTLC's macOS libc shim uses Linux errno numbers (e.g. ELOOP=40) rather than
     * Darwin's native errno values (ELOOP=62). Normalize so exit codes match macOS. */
    if (code == ELOOP) return 62;
    if (code == ENAMETOOLONG) return 63;
    if (code == ENOTEMPTY) return 66;
    if (code == EAGAIN || code == EWOULDBLOCK) return 35;
#endif
    return (int32_t)code;
}

static bool fail_store(jev_err_t *err, int code) {
    jev_err_set(err, native_errno_code(code), JEV_STORE_FAILED);
    return false;
}

static bool ensure_private(int fd, bool directory, struct stat *out_st, int *out_errno) {
    struct stat st;
    if (!jev_sys_fstat(fd, &st, out_errno)) {
        return false;
    }
    uid_t euid = geteuid();
    mode_t ftype = st.st_mode & S_IFMT;
    bool right_type = directory
        ? (ftype == S_IFDIR)
        : (ftype == S_IFREG && st.st_nlink == 1);
    if (st.st_uid != euid || (st.st_mode & 077) != 0 || !right_type) {
        *out_errno = EPERM;
        return false;
    }
    if (out_st) *out_st = st;
    return true;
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

static void random_hex_buf(char out[33]) {
    uint8_t bytes[16];
    bool filled = false;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        size_t got = 0u;
        while (got < sizeof(bytes)) {
            ssize_t rc = read(fd, bytes + got, sizeof(bytes) - got);
            if (rc < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (rc == 0) break;
            got += (size_t)rc;
        }
        jev_sys_close_quietly(fd);
        filled = (got == sizeof(bytes));
    }
    if (!filled) {
        struct timespec ts;
        memset(&ts, 0, sizeof(ts));
        (void)clock_gettime(CLOCK_REALTIME, &ts);
        uint64_t seq = (uint64_t)atomic_fetch_add_explicit(&g_rand_seq, 1u, memory_order_relaxed);
        uint64_t a = ((uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec)
            ^ (seq * UINT64_C(0x9E3779B97F4A7C15));
        uint64_t b = ((uint64_t)(unsigned long)getpid() << 32u) ^ a ^ UINT64_C(0xBF58476D1CE4E5B9);
        a ^= a >> 30u; a *= UINT64_C(0xBF58476D1CE4E5B9); a ^= a >> 27u; a *= UINT64_C(0x94D049BB133111EB); a ^= a >> 31u;
        b ^= b >> 30u; b *= UINT64_C(0xBF58476D1CE4E5B9); b ^= b >> 27u; b *= UINT64_C(0x94D049BB133111EB); b ^= b >> 31u;
        memcpy(bytes, &a, 8u);
        memcpy(bytes + 8u, &b, 8u);
    }
    static const char HEX[17] = "0123456789abcdef";
    for (size_t i = 0u; i < 16u; i++) {
        out[i * 2u] = HEX[(bytes[i] >> 4u) & 0xFu];
        out[i * 2u + 1u] = HEX[bytes[i] & 0xFu];
    }
    out[32] = '\0';
}

static bool write_all_raw(int fd, const uint8_t *data, size_t len, int *out_errno) {
    size_t used = 0u;
    while (used < len) {
        ssize_t rc = write(fd, data + used, len - used);
        if (rc < 0) {
            int e = errno;
            if (e == EINTR) continue;
            *out_errno = e;
            return false;
        }
        if (rc == 0) {
            *out_errno = EIO;
            return false;
        }
        used += (size_t)rc;
    }
    return true;
}

static bool pwrite_all_raw(int fd, const uint8_t *data, size_t len, uint64_t offset, int *out_errno) {
    size_t used = 0u;
    while (used < len) {
        ssize_t rc = pwrite(fd, data + used, len - used, (off_t)(offset + (uint64_t)used));
        if (rc < 0) {
            int e = errno;
            if (e == EINTR) continue;
            *out_errno = e;
            return false;
        }
        if (rc == 0) {
            *out_errno = EIO;
            return false;
        }
        used += (size_t)rc;
    }
    return true;
}

typedef struct store_root {
    int fd;
    bool created;
    uint8_t _pad[3];
} store_root_t;

static void write_gitignore(int root_fd) {
    int e = 0;
    int fd = jev_sys_openat(root_fd, ".gitignore",
                            O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                            0600u, &e);
    if (fd >= 0) {
        static const uint8_t content[2] = { '*', '\n' };
        (void)write_all_raw(fd, content, sizeof(content), &e);
        jev_sys_close_quietly(fd);
    }
}

static bool open_root_at(const char *home, size_t home_len, bool has_home,
                         store_root_t *out, int *out_errno) {
    out->fd = -1;
    out->created = false;
    out->_pad[0] = out->_pad[1] = out->_pad[2] = 0u;

    const char *raw = has_home ? home : ".jev-fabric-native";
    size_t raw_len = has_home ? home_len : strlen(".jev-fabric-native");

    if (!raw || raw_len == 0u || raw_len >= STORE_PATH_MAX
        || memchr(raw, '\0', raw_len) != NULL) {
        *out_errno = EINVAL;
        return false;
    }

    char *path = jev_xstrndup(raw, raw_len);

    /* Check if any path segment is "." or "..". */
    bool has_dot_seg = false;
    {
        size_t i = 0u;
        while (i < raw_len) {
            while (i < raw_len && path[i] == '/') i++;
            size_t start = i;
            while (i < raw_len && path[i] != '/') i++;
            size_t plen = i - start;
            if ((plen == 1u && path[start] == '.')
                || (plen == 2u && path[start] == '.' && path[start + 1u] == '.')) {
                has_dot_seg = true;
                break;
            }
        }
    }

#if (defined(__APPLE__) && defined(O_NOFOLLOW_ANY)) || (defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__)))
    if (!has_dot_seg) {
        int fast_err = 0;
        int fast = jev_sys_open_no_symlinks(AT_FDCWD, path, STORE_DIR_FLAGS, &fast_err);
        if (fast >= 0) {
            int pe = 0;
            if (ensure_private(fast, true, NULL, &pe)) {
                free(path);
                out->fd = fast;
                out->created = false;
                return true;
            }
            jev_sys_close_quietly(fast);
            free(path);
            *out_errno = pe;
            return false;
        }
    }
#else
    (void)has_dot_seg;
#endif

    bool created = false;
    const char *start_dir = (path[0] == '/') ? "/" : ".";
    int fd = jev_sys_openat(AT_FDCWD, start_dir, STORE_DIR_FLAGS, 0u, out_errno);
    if (fd < 0) {
        free(path);
        return false;
    }

    size_t i = 0u;
    while (i < raw_len) {
        while (i < raw_len && path[i] == '/') i++;
        size_t seg_start = i;
        while (i < raw_len && path[i] != '/') i++;
        size_t seg_len = i - seg_start;
        if (seg_len == 0u) continue;

        if ((seg_len == 1u && path[seg_start] == '.')
            || (seg_len == 2u && path[seg_start] == '.' && path[seg_start + 1u] == '.')) {
            jev_sys_close_quietly(fd);
            free(path);
            *out_errno = EINVAL;
            return false;
        }

        char *part = jev_xstrndup(path + seg_start, seg_len);
        created = false;
        int oe = 0;
        int next = jev_sys_openat(fd, part, STORE_DIR_FLAGS, 0u, &oe);
        if (next < 0) {
            if (oe == ENOENT) {
                int me = 0;
                if (jev_sys_mkdirat(fd, part, (mode_t)0700, &me)) {
                    created = true;
                } else if (me != EEXIST) {
                    free(part);
                    jev_sys_close_quietly(fd);
                    free(path);
                    *out_errno = me;
                    return false;
                }
                int oe2 = 0;
                next = jev_sys_openat(fd, part, STORE_DIR_FLAGS, 0u, &oe2);
                if (next < 0) {
                    free(part);
                    jev_sys_close_quietly(fd);
                    free(path);
                    *out_errno = oe2;
                    return false;
                }
            } else {
                free(part);
                jev_sys_close_quietly(fd);
                free(path);
                *out_errno = oe;
                return false;
            }
        }
        free(part);
        jev_sys_close_quietly(fd);
        fd = next;
    }

    free(path);

    if (!ensure_private(fd, true, NULL, out_errno)) {
        jev_sys_close_quietly(fd);
        return false;
    }
    if (!has_home && created) {
        write_gitignore(fd);
    }
    out->fd = fd;
    out->created = created;
    return true;
}

static bool open_root_env(store_root_t *out, int *out_errno) {
    const char *env = getenv("JEV_FABRIC_HOME");
    if (env) {
        return open_root_at(env, strlen(env), true, out, out_errno);
    }
    return open_root_at(NULL, 0u, false, out, out_errno);
}

static int open_job_fd(const char *id, size_t id_len, int *out_errno) {
    if (!jev_store_is_id(id, id_len)) {
        *out_errno = EINVAL;
        return -1;
    }
    store_root_t root;
    if (!open_root_env(&root, out_errno)) {
        return -1;
    }
    char id_c[JEV_STORE_ID_LEN + 1u];
    memcpy(id_c, id, JEV_STORE_ID_LEN);
    id_c[JEV_STORE_ID_LEN] = '\0';

    int fd = jev_sys_openat(root.fd, id_c, STORE_DIR_FLAGS, 0u, out_errno);
    jev_sys_close_quietly(root.fd);
    if (fd < 0) return -1;

    if (!ensure_private(fd, true, NULL, out_errno)) {
        jev_sys_close_quietly(fd);
        return -1;
    }
    return fd;
}

/* Returns: 1 = read file (out_buf/out_len set), 0 = ENOENT, -1 = error (*out_errno set). */
static int read_file_fd(int dir_fd, const char *name, size_t limit,
                        uint8_t **out_buf, size_t *out_len, int *out_errno) {
    *out_buf = NULL;
    *out_len = 0u;
    int oe = 0;
    int fd = jev_sys_openat(dir_fd, name,
                            O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK,
                            0u, &oe);
    if (fd < 0) {
        if (oe == ENOENT) return 0;
        *out_errno = oe;
        return -1;
    }

    struct stat st;
    if (!ensure_private(fd, false, &st, out_errno)) {
        jev_sys_close_quietly(fd);
        return -1;
    }

    size_t hint = st.st_size > 0 ? (size_t)st.st_size : 0u;
    if (hint > limit) {
        jev_sys_close_quietly(fd);
        *out_errno = EFBIG;
        return -1;
    }

    jev_buf_t b;
    jev_buf_init_cap(&b, hint < limit ? hint + 1u : limit + 1u);
    uint8_t chunk[8192];
    for (;;) {
        size_t max_left = (limit + 1u) > b.len ? ((limit + 1u) - b.len) : 0u;
        size_t to_read = sizeof(chunk) < max_left ? sizeof(chunk) : max_left;
        if (to_read == 0u) break;
        ssize_t rc = read(fd, chunk, to_read);
        if (rc < 0) {
            int e = errno;
            if (e == EINTR) continue;
            jev_buf_free(&b);
            jev_sys_close_quietly(fd);
            *out_errno = e;
            return -1;
        }
        if (rc == 0) break;
        jev_buf_append(&b, chunk, (size_t)rc);
        if (b.len > limit) {
            jev_buf_free(&b);
            jev_sys_close_quietly(fd);
            *out_errno = EFBIG;
            return -1;
        }
    }
    jev_sys_close_quietly(fd);

    size_t len = 0u;
    char *taken = jev_buf_take(&b, &len);
    *out_buf = (uint8_t *)taken;
    *out_len = len;
    return 1;
}

static bool atomic_write_fd(int dir_fd, const char *name,
                            const uint8_t *data, size_t len, int *out_errno) {
    struct stat st;
    if (fstatat(dir_fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!S_ISREG(st.st_mode)
            || st.st_uid != geteuid()
            || (st.st_mode & 077) != 0
            || st.st_nlink != 1) {
            *out_errno = EPERM;
            return false;
        }
    }

    char hex[33];
    random_hex_buf(hex);
    char temp[40];
    snprintf(temp, sizeof(temp), ".%s.tmp", hex);

    int fd = jev_sys_openat(dir_fd, temp,
                            O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                            0600u, out_errno);
    if (fd < 0) return false;

    bool ok = write_all_raw(fd, data, len, out_errno)
        && jev_sys_fsync(fd, out_errno)
        && jev_sys_renameat(dir_fd, temp, dir_fd, name, out_errno)
        && jev_sys_fsync(dir_fd, out_errno);

    jev_sys_close_quietly(fd);
    int ign = 0;
    (void)jev_sys_unlinkat(dir_fd, temp, 0, &ign);
    return ok;
}

static int open_queue_fd(int dir_fd, int *out_errno) {
    int fd = jev_sys_openat(dir_fd, "input.queue",
                            O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC,
                            0600u, out_errno);
    if (fd < 0) return -1;
    if (!ensure_private(fd, false, NULL, out_errno)
        || jev_sys_flock(fd, LOCK_EX, out_errno) <= 0) {
        jev_sys_close_quietly(fd);
        return -1;
    }
    return fd;
}

static bool queue_closed_fd(int dir_fd) {
    int oe = 0;
    int fd = jev_sys_openat(dir_fd, "input.closed",
                            O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK,
                            0u, &oe);
    if (fd >= 0) {
        jev_sys_close_quietly(fd);
        return true;
    }
    return oe != ENOENT;
}

static DIR *open_dir_dup(int dir_fd, int *out_errno) {
    int dup_fd = fcntl(dir_fd, F_DUPFD_CLOEXEC, 0);
    if (dup_fd < 0) {
        *out_errno = errno;
        return NULL;
    }
    (void)lseek(dup_fd, 0, SEEK_SET);
    DIR *d = fdopendir(dup_fd);
    if (!d) {
        *out_errno = errno;
        jev_sys_close_quietly(dup_fd);
        return NULL;
    }
    rewinddir(d);
    return d;
}

/* ---- Public API --------------------------------------------------------- */

char *jev_store_clock_ms(size_t *out_len) {
    struct timespec ts;
    uint64_t ms = 0u;
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0 && ts.tv_sec >= 0) {
        ms = (uint64_t)ts.tv_sec * UINT64_C(1000) + (uint64_t)(ts.tv_nsec / 1000000L);
    }
    jev_buf_t b;
    jev_buf_init(&b);
    jev_buf_append_u64(&b, ms);
    return jev_buf_take(&b, out_len);
}

bool jev_store_self_path(char **out_path, size_t *out_len, jev_err_t *err) {
    if (out_path) *out_path = NULL;
    if (out_len) *out_len = 0u;
    if (!out_path) {
        return fail_store(err, EIO);
    }

    char *resolved = NULL;
#if defined(__APPLE__)
    uint32_t sz = 1024u;
    char *raw = (char *)jev_xmalloc((size_t)sz);
    int rc = _NSGetExecutablePath(raw, &sz);
    if (rc < 0) {
        free(raw);
        raw = (char *)jev_xmalloc((size_t)sz + 1u);
        rc = _NSGetExecutablePath(raw, &sz);
    }
    if (rc == 0) {
        resolved = realpath(raw, NULL);
    }
    free(raw);
#elif defined(__linux__)
    resolved = realpath("/proc/self/exe", NULL);
#else
    resolved = realpath("/proc/curproc/file", NULL);
#endif

    if (!resolved) {
        return fail_store(err, 5);
    }
    size_t len = strlen(resolved);
    *out_path = resolved;
    if (out_len) *out_len = len;
    return true;
}

char *jev_store_parent_pid(size_t *out_len) {
    jev_buf_t b;
    jev_buf_init(&b);
    jev_buf_append_i64(&b, (int64_t)getppid());
    return jev_buf_take(&b, out_len);
}

bool jev_store_answer_at(const char *home, size_t home_len, bool has_home,
                         char **out_answer, size_t *out_len, jev_err_t *err) {
    if (out_answer) *out_answer = NULL;
    if (out_len) *out_len = 0u;
    if (!out_answer) {
        return fail_store(err, EINVAL);
    }

    int e = 0;
    store_root_t root;
    if (!open_root_at(home, home_len, has_home, &root, &e)) {
        return fail_store(err, e);
    }

    uint8_t *bytes = NULL;
    size_t bytes_len = 0u;
    int read_rc = 0;
    for (int tries = 0; tries < 20; tries++) {
        e = 0;
        read_rc = read_file_fd(root.fd, JEV_STORE_NAME, JEV_STORE_MAX,
                               &bytes, &bytes_len, &e);
        if (read_rc >= 0) break;
        if (e == EPERM && tries < 19) {
            jev_sys_sleep_ms(1u);
            continue;
        }
        jev_sys_close_quietly(root.fd);
        return fail_store(err, e);
    }
    jev_sys_close_quietly(root.fd);

    jev_buf_t out;
    jev_buf_init(&out);
    jev_buf_push(&out, root.created ? '+' : '=');
    if (read_rc == 1 && bytes) {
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

    int e = 0;
    store_root_t root;
    if (!open_root_at(home, home_len, has_home, &root, &e)) {
        return fail_store(err, e);
    }

    char hex[33];
    random_hex_buf(hex);
    char temp[40];
    snprintf(temp, sizeof(temp), ".%s.tmp", hex);

    int fd = jev_sys_openat(root.fd, temp,
                            O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                            0600u, &e);
    if (fd < 0) {
        jev_sys_close_quietly(root.fd);
        return fail_store(err, e);
    }

    const char *status = NULL;
    bool ok = write_all_raw(fd, (const uint8_t *)text, text_len, &e)
        && jev_sys_fsync(fd, &e);
    if (ok) {
        int le = 0;
        if (jev_sys_linkat(root.fd, temp, root.fd, JEV_STORE_NAME, &le)) {
            if (jev_sys_fsync(root.fd, &e)) {
                status = "written";
            } else {
                ok = false;
            }
        } else if (le == EEXIST) {
            status = "exists";
        } else {
            e = le;
            ok = false;
        }
    }

    jev_sys_close_quietly(fd);
    int ign = 0;
    (void)jev_sys_unlinkat(root.fd, temp, 0, &ign);
    jev_sys_close_quietly(root.fd);

    if (!ok) {
        return fail_store(err, e);
    }
    if (out_status && status) {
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
    if (env) {
        return jev_store_attempt_at(env, strlen(env), true, mutating, err);
    }
    return jev_store_attempt_at(NULL, 0u, false, mutating, err);
}

bool jev_store_make(size_t max_jobs, char **out_id, size_t *out_len, jev_err_t *err) {
    if (out_id) *out_id = NULL;
    if (out_len) *out_len = 0u;
    if (!out_id) {
        return fail_store(err, EINVAL);
    }
    if (!jev_store_attempt(true, err)) {
        return false;
    }
    if (max_jobs == 0u || max_jobs > JEV_STORE_JOBS_MAX) {
        return fail_store(err, EINVAL);
    }

    int e = 0;
    store_root_t root;
    if (!open_root_env(&root, &e)) {
        return fail_store(err, e);
    }
    if (jev_sys_flock(root.fd, LOCK_EX, &e) <= 0) {
        jev_sys_close_quietly(root.fd);
        return fail_store(err, e);
    }

    DIR *d = open_dir_dup(root.fd, &e);
    if (!d) {
        jev_sys_close_quietly(root.fd);
        return fail_store(err, e);
    }
    size_t count = 0u;
    for (;;) {
        if (count >= max_jobs) break;
        struct dirent *ent = readdir(d);
        if (!ent) break;
        if (ent->d_name[0] != '.') {
            count++;
        }
    }
    closedir(d);

    if (count >= max_jobs) {
        jev_sys_close_quietly(root.fd);
        return fail_store(err, ENOSPC);
    }

    char id[33];
    random_hex_buf(id);
    if (!jev_sys_mkdirat(root.fd, id, (mode_t)0700, &e)
        || !jev_sys_fsync(root.fd, &e)) {
        jev_sys_close_quietly(root.fd);
        return fail_store(err, e);
    }
    jev_sys_close_quietly(root.fd);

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
        return fail_store(err, EINVAL);
    }
    int e = 0;
    int dir_fd = open_job_fd(id, id_len, &e);
    if (dir_fd < 0) {
        return fail_store(err, e);
    }
    char name_c[JEV_STORE_LEAF_MAX + 1u];
    memcpy(name_c, name, name_len);
    name_c[name_len] = '\0';

    bool ok = atomic_write_fd(dir_fd, name_c, (const uint8_t *)text, text_len, &e);
    jev_sys_close_quietly(dir_fd);
    if (!ok) return fail_store(err, e);
    return true;
}

bool jev_store_claim(const char *id, size_t id_len, jev_err_t *err) {
    if (!jev_store_is_id(id, id_len)) {
        return fail_store(err, EINVAL);
    }
    int e = 0;
    int dir_fd = open_job_fd(id, id_len, &e);
    if (dir_fd < 0) {
        return fail_store(err, e);
    }
    int fd = jev_sys_openat(dir_fd, ".lease",
                            O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK,
                            0600u, &e);
    jev_sys_close_quietly(dir_fd);
    if (fd < 0) {
        return fail_store(err, e);
    }

    if (!ensure_private(fd, false, NULL, &e)) {
        jev_sys_close_quietly(fd);
        return fail_store(err, e);
    }
    if (atomic_load_explicit(&g_claimed_lease, memory_order_seq_cst) >= 0) {
        jev_sys_close_quietly(fd);
        return fail_store(err, EBUSY);
    }
    int locked = jev_sys_flock(fd, LOCK_EX | LOCK_NB, &e);
    if (locked < 0) {
        jev_sys_close_quietly(fd);
        return fail_store(err, e);
    }
    if (locked == 0) {
        jev_sys_close_quietly(fd);
        return fail_store(err, EWOULDBLOCK);
    }
    if (setsid() < 0) {
        int se = errno;
        bool same_group = (getpgrp() == getpid());
        if (!(se == EPERM && same_group)) {
            jev_sys_close_quietly(fd);
            return fail_store(err, se);
        }
    }
    int expected = -1;
    if (!atomic_compare_exchange_strong_explicit(
            &g_claimed_lease, &expected, fd,
            memory_order_seq_cst, memory_order_seq_cst)) {
        jev_sys_close_quietly(fd);
        return fail_store(err, EBUSY);
    }
    return true;
}

bool jev_store_hold(const char *id, size_t id_len, jev_lease_t *out_lease, jev_err_t *err) {
    if (out_lease) out_lease->fd = JEV_INVALID_FD;
    if (!jev_store_is_id(id, id_len) || !out_lease) {
        return fail_store(err, EINVAL);
    }
    int e = 0;
    int dir_fd = open_job_fd(id, id_len, &e);
    if (dir_fd < 0) {
        return fail_store(err, e);
    }
    int fd = jev_sys_openat(dir_fd, ".lease",
                            O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK,
                            0600u, &e);
    jev_sys_close_quietly(dir_fd);
    if (fd < 0) {
        return fail_store(err, e);
    }
    if (!ensure_private(fd, false, NULL, &e)) {
        jev_sys_close_quietly(fd);
        return fail_store(err, e);
    }
    int locked = jev_sys_flock(fd, LOCK_EX | LOCK_NB, &e);
    if (locked < 0) {
        jev_sys_close_quietly(fd);
        return fail_store(err, e);
    }
    if (locked == 0) {
        jev_sys_close_quietly(fd);
        return fail_store(err, EWOULDBLOCK);
    }
    out_lease->fd = (jev_fd_t)fd;
    return true;
}

bool jev_store_open_spool(const char *id, size_t id_len,
                          const char *name, size_t name_len,
                          bool writing, jev_fd_t *out_fd, jev_err_t *err) {
    if (out_fd) *out_fd = JEV_INVALID_FD;
    if (!jev_store_is_id(id, id_len) || !is_leaf(name, name_len) || !out_fd) {
        return fail_store(err, EINVAL);
    }
    int e = 0;
    int dir_fd = open_job_fd(id, id_len, &e);
    if (dir_fd < 0) {
        return fail_store(err, e);
    }
    char name_c[JEV_STORE_LEAF_MAX + 1u];
    memcpy(name_c, name, name_len);
    name_c[name_len] = '\0';

    int mode_flags = writing ? (O_WRONLY | O_CREAT | O_EXCL) : O_RDONLY;
    int fd = jev_sys_openat(dir_fd, name_c,
                            O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK | mode_flags,
                            0600u, &e);
    jev_sys_close_quietly(dir_fd);
    if (fd < 0) {
        return fail_store(err, e);
    }
    if (!ensure_private(fd, false, NULL, &e)) {
        jev_sys_close_quietly(fd);
        return fail_store(err, e);
    }
    *out_fd = (jev_fd_t)fd;
    return true;
}

bool jev_store_reopen_spool_write(const char *id, size_t id_len,
                                  const char *name, size_t name_len,
                                  jev_fd_t *out_fd, jev_err_t *err) {
    if (out_fd) *out_fd = JEV_INVALID_FD;
    if (!jev_store_is_id(id, id_len) || !is_leaf(name, name_len) || !out_fd) {
        return fail_store(err, EINVAL);
    }
    int e = 0;
    int dir_fd = open_job_fd(id, id_len, &e);
    if (dir_fd < 0) {
        return fail_store(err, e);
    }
    char name_c[JEV_STORE_LEAF_MAX + 1u];
    memcpy(name_c, name, name_len);
    name_c[name_len] = '\0';

    int fd = jev_sys_openat(dir_fd, name_c,
                            O_WRONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK,
                            0600u, &e);
    jev_sys_close_quietly(dir_fd);
    if (fd < 0) {
        return fail_store(err, e);
    }
    if (!ensure_private(fd, false, NULL, &e)) {
        jev_sys_close_quietly(fd);
        return fail_store(err, e);
    }
    *out_fd = (jev_fd_t)fd;
    return true;
}

bool jev_store_present_in_job(const char *id, size_t id_len,
                              const char *name, size_t name_len) {
    if (!name || name_len == 0u || name_len > JEV_STORE_LEAF_MAX
        || memchr(name, '\0', name_len) != NULL) {
        return false;
    }
    int e = 0;
    int dir_fd = open_job_fd(id, id_len, &e);
    if (dir_fd < 0) return false;
    char name_c[JEV_STORE_LEAF_MAX + 1u];
    memcpy(name_c, name, name_len);
    name_c[name_len] = '\0';
    int oe = 0;
    int fd = jev_sys_openat(dir_fd, name_c,
                            O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK,
                            0u, &oe);
    jev_sys_close_quietly(dir_fd);
    if (fd >= 0) {
        jev_sys_close_quietly(fd);
        return true;
    }
    return oe != ENOENT;
}

bool jev_store_spawn_detached(const char *const *argv,
                              const size_t *arg_lens,
                              size_t argc,
                              jev_err_t *err) {
    if (argc == 0u || argc > STORE_ARGS_MAX || !argv || !argv[0]) {
        return fail_store(err, EINVAL);
    }
    size_t len0 = arg_lens ? arg_lens[0] : strlen(argv[0]);
    if (len0 == 0u || argv[0][0] != '/') {
        return fail_store(err, EINVAL);
    }
    for (size_t i = 0u; i < argc; i++) {
        if (!argv[i]) return fail_store(err, EINVAL);
        size_t l = arg_lens ? arg_lens[i] : strlen(argv[i]);
        if (l > STORE_ARG_BYTES_MAX) return fail_store(err, EINVAL);
        if (l > 0u && memchr(argv[i], '\0', l) != NULL) return fail_store(err, EINVAL);
    }

    char **ptrs = (char **)jev_xcalloc(argc + 1u, sizeof(char *));
    for (size_t i = 0u; i < argc; i++) {
        size_t l = arg_lens ? arg_lens[i] : strlen(argv[i]);
        ptrs[i] = jev_xstrndup(argv[i], l);
    }
    ptrs[argc] = NULL;

    int err_pipe[2] = { -1, -1 };
    int e = 0;
    if (!jev_sys_pipe_cloexec(err_pipe, &e)) {
        for (size_t i = 0u; i < argc; i++) free(ptrs[i]);
        free(ptrs);
        return fail_store(err, e);
    }
    if (err_pipe[1] <= 2) {
        int moved = fcntl(err_pipe[1], F_DUPFD_CLOEXEC, 3);
        if (moved < 0) {
            e = errno;
            jev_sys_close_quietly(err_pipe[0]);
            jev_sys_close_quietly(err_pipe[1]);
            for (size_t i = 0u; i < argc; i++) free(ptrs[i]);
            free(ptrs);
            return fail_store(err, e);
        }
        jev_sys_close_quietly(err_pipe[1]);
        err_pipe[1] = moved;
    }

    pid_t pid = fork();
    if (pid < 0) {
        e = errno;
        jev_sys_close_quietly(err_pipe[0]);
        jev_sys_close_quietly(err_pipe[1]);
        for (size_t i = 0u; i < argc; i++) free(ptrs[i]);
        free(ptrs);
        return fail_store(err, e);
    }

    if (pid == 0) {
        close(err_pipe[0]);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)dup2(devnull, 0);
            (void)dup2(devnull, 1);
            (void)dup2(devnull, 2);
            if (devnull > 2) close(devnull);
        }
        sigset_t empty;
        sigemptyset(&empty);
        (void)sigprocmask(SIG_SETMASK, &empty, NULL);
        (void)signal(SIGINT, SIG_DFL);
        (void)signal(SIGTERM, SIG_DFL);
        (void)signal(SIGPIPE, SIG_DFL);
        (void)signal(SIGCHLD, SIG_DFL);

        pid_t grand = fork();
        if (grand < 0) {
            int32_t ce = (int32_t)errno;
            ssize_t ignored = write(err_pipe[1], &ce, sizeof(ce));
            (void)ignored;
            _exit(127);
        }
        if (grand > 0) {
            _exit(0);
        }
        execv(ptrs[0], ptrs);
        int32_t ce = (int32_t)errno;
        ssize_t ignored = write(err_pipe[1], &ce, sizeof(ce));
        (void)ignored;
        _exit(127);
    }

    jev_sys_close_quietly(err_pipe[1]);
    int ws = 0;
    int we = 0;
    (void)jev_sys_waitpid(pid, true, &ws, &we);

    uint8_t buf[4] = { 0u, 0u, 0u, 0u };
    size_t got = 0u;
    while (got < sizeof(buf)) {
        ssize_t rc = read(err_pipe[0], buf + got, sizeof(buf) - got);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (rc == 0) break;
        got += (size_t)rc;
    }
    jev_sys_close_quietly(err_pipe[0]);

    for (size_t i = 0u; i < argc; i++) free(ptrs[i]);
    free(ptrs);

    if (got == sizeof(buf)) {
        int32_t child_errno = 0;
        memcpy(&child_errno, buf, sizeof(child_errno));
        return fail_store(err, (int)child_errno);
    }
    return true;
}

bool jev_store_enqueue(const char *id, size_t id_len,
                       const char *text, size_t text_len,
                       bool close_after, size_t limit,
                       size_t *out_queued, jev_err_t *err) {
    if (out_queued) *out_queued = 0u;
    if (!jev_store_is_id(id, id_len) || limit > JEV_STORE_TEXT_MAX
        || (text_len > 0u && !text)) {
        return fail_store(err, EINVAL);
    }

    int e = 0;
    int dir_fd = open_job_fd(id, id_len, &e);
    if (dir_fd < 0) {
        return fail_store(err, e);
    }
    int fd = open_queue_fd(dir_fd, &e);
    if (fd < 0) {
        jev_sys_close_quietly(dir_fd);
        return fail_store(err, e);
    }

    bool ok = false;
    size_t total = 0u;
    if (queue_closed_fd(dir_fd)) {
        e = EPIPE;
    } else {
        struct stat st;
        if (jev_sys_fstat(fd, &st, &e)) {
            size_t size = st.st_size > 0 ? (size_t)st.st_size : 0u;
            if (text_len > limit || size > limit - text_len) {
                e = ENOSPC;
            } else {
                ok = true;
                if (text_len > 0u) {
                    ok = pwrite_all_raw(fd, (const uint8_t *)text, text_len, (uint64_t)size, &e);
                }
                if (ok && close_after) {
                    int ce = 0;
                    int cfd = jev_sys_openat(dir_fd, "input.closed",
                                             O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                                             0600u, &ce);
                    if (cfd >= 0) {
                        jev_sys_close_quietly(cfd);
                    } else if (ce != EEXIST) {
                        e = ce;
                        ok = false;
                    }
                }
                if (ok) {
                    total = size + text_len;
                }
            }
        }
    }

    jev_sys_close_quietly(fd);
    jev_sys_close_quietly(dir_fd);
    if (!ok) return fail_store(err, e);
    if (out_queued) *out_queued = total;
    return true;
}

bool jev_store_dequeue(const char *id, size_t id_len,
                       size_t limit,
                       uint8_t **out_bytes, size_t *out_len,
                       jev_err_t *err) {
    if (out_bytes) *out_bytes = NULL;
    if (out_len) *out_len = 0u;
    if (!jev_store_is_id(id, id_len) || limit > JEV_STORE_TEXT_MAX || !out_bytes) {
        return fail_store(err, EINVAL);
    }

    int e = 0;
    int dir_fd = open_job_fd(id, id_len, &e);
    if (dir_fd < 0) {
        return fail_store(err, e);
    }
    int fd = open_queue_fd(dir_fd, &e);
    if (fd < 0) {
        jev_sys_close_quietly(dir_fd);
        return fail_store(err, e);
    }

    uint8_t *out = NULL;
    size_t size = 0u;
    bool ok = false;
    struct stat st;
    if (jev_sys_fstat(fd, &st, &e)) {
        size = st.st_size > 0 ? (size_t)st.st_size : 0u;
        if (size > limit) {
            e = EFBIG;
        } else {
            out = (uint8_t *)jev_xmalloc(size + 2u);
            out[0] = queue_closed_fd(dir_fd) ? (uint8_t)'C' : (uint8_t)'O';
            size_t used = 0u;
            ok = true;
            while (used < size) {
                ssize_t rc = pread(fd, out + 1u + used, size - used, (off_t)used);
                if (rc < 0) {
                    int re = errno;
                    if (re == EINTR) continue;
                    e = re;
                    ok = false;
                    break;
                }
                if (rc == 0) {
                    e = EIO;
                    ok = false;
                    break;
                }
                used += (size_t)rc;
            }
            if (ok && size > 0u) {
                if (ftruncate(fd, 0) < 0) {
                    e = errno;
                    ok = false;
                }
            }
            if (ok) {
                out[size + 1u] = 0u;
            }
        }
    }

    jev_sys_close_quietly(fd);
    jev_sys_close_quietly(dir_fd);
    if (!ok) {
        free(out);
        return fail_store(err, e);
    }
    *out_bytes = out;
    if (out_len) *out_len = size + 1u;
    return true;
}

bool jev_store_remove_job(const char *id, size_t id_len, jev_err_t *err) {
    if (!jev_store_is_id(id, id_len)) {
        return fail_store(err, EINVAL);
    }

    int e = 0;
    store_root_t root;
    if (!open_root_env(&root, &e)) {
        return fail_store(err, e);
    }
    char id_c[JEV_STORE_ID_LEN + 1u];
    memcpy(id_c, id, JEV_STORE_ID_LEN);
    id_c[JEV_STORE_ID_LEN] = '\0';

    int dir_fd = jev_sys_openat(root.fd, id_c, STORE_DIR_FLAGS, 0u, &e);
    if (dir_fd < 0) {
        jev_sys_close_quietly(root.fd);
        return fail_store(err, e);
    }

    bool ok = false;
    if (ensure_private(dir_fd, true, NULL, &e)) {
        int le = 0;
        int lfd = jev_sys_openat(dir_fd, ".lease",
                                 O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK,
                                 0u, &le);
        bool busy = false;
        if (lfd >= 0) {
            int fe = 0;
            int got = jev_sys_flock(lfd, LOCK_EX | LOCK_NB, &fe);
            jev_sys_close_quietly(lfd);
            if (got != 1) {
                busy = true;
            }
        }
        if (busy) {
            e = EBUSY;
        } else {
            int de = 0;
            DIR *d = open_dir_dup(dir_fd, &de);
            if (d) {
                for (;;) {
                    struct dirent *ent = readdir(d);
                    if (!ent) break;
                    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
                        continue;
                    }
                    struct stat st;
                    if (fstatat(dir_fd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0
                        && !S_ISDIR(st.st_mode)) {
                        int ue = 0;
                        (void)jev_sys_unlinkat(dir_fd, ent->d_name, 0, &ue);
                    }
                }
                closedir(d);
            }
            ok = jev_sys_unlinkat(root.fd, id_c, AT_REMOVEDIR, &e);
        }
    }

    jev_sys_close_quietly(dir_fd);
    jev_sys_close_quietly(root.fd);
    if (!ok) return fail_store(err, e);
    return true;
}

bool jev_store_directory(const char *path, size_t path_len, jev_err_t *err) {
    if (!path || path_len == 0u || path[0] != '/'
        || path_len > JEV_STORE_DIRECTORY_MAX
        || memchr(path, '\0', path_len) != NULL) {
        return fail_store(err, EINVAL);
    }
    char *cpath = jev_xstrndup(path, path_len);
    struct stat st;
    int rc = stat(cpath, &st);
    int e = errno;
    free(cpath);
    if (rc != 0) {
        return fail_store(err, e != 0 ? e : EIO);
    }
    if (!S_ISDIR(st.st_mode)) {
        return fail_store(err, ENOTDIR);
    }
    return true;
}

bool jev_store_list_ids(size_t max_ids,
                        jev_strvec_t *out_ids,
                        bool *out_truncated,
                        jev_err_t *err) {
    if (out_truncated) *out_truncated = false;
    if (!out_ids) {
        return fail_store(err, EINVAL);
    }
    if (!jev_store_attempt(false, err)) {
        return false;
    }

    int e = 0;
    store_root_t root;
    if (!open_root_env(&root, &e)) {
        return fail_store(err, e);
    }
    DIR *d = open_dir_dup(root.fd, &e);
    if (!d) {
        jev_sys_close_quietly(root.fd);
        return fail_store(err, e);
    }

    bool truncated = false;
    for (;;) {
        struct dirent *ent = readdir(d);
        if (!ent) break;
        size_t nlen = strlen(ent->d_name);
        if (!jev_store_is_id(ent->d_name, nlen)) continue;
        int oe = 0;
        int fd = jev_sys_openat(root.fd, ent->d_name, STORE_DIR_FLAGS, 0u, &oe);
        if (fd < 0) continue;
        int pe = 0;
        bool priv = ensure_private(fd, true, NULL, &pe);
        jev_sys_close_quietly(fd);
        if (!priv) continue;
        if (out_ids->len >= max_ids) {
            truncated = true;
            break;
        }
        jev_strvec_push_n(out_ids, ent->d_name, nlen);
    }
    closedir(d);
    jev_sys_close_quietly(root.fd);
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
        return fail_store(err, EINVAL);
    }
    int e = 0;
    int dir_fd = open_job_fd(id, id_len, &e);
    if (dir_fd < 0) {
        return fail_store(err, e);
    }
    char name_c[JEV_STORE_LEAF_MAX + 1u];
    memcpy(name_c, name, name_len);
    name_c[name_len] = '\0';

    uint8_t *bytes = NULL;
    size_t bytes_len = 0u;
    int rc = read_file_fd(dir_fd, name_c, limit, &bytes, &bytes_len, &e);
    jev_sys_close_quietly(dir_fd);
    if (rc < 0) {
        return fail_store(err, e);
    }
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
    if (!jev_store_is_id(id, id_len) || !out_locked) {
        return fail_store(err, EINVAL);
    }
    int e = 0;
    int dir_fd = open_job_fd(id, id_len, &e);
    if (dir_fd < 0) {
        return fail_store(err, e);
    }
    int fd = jev_sys_openat(dir_fd, ".lease",
                            O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK,
                            0600u, &e);
    jev_sys_close_quietly(dir_fd);
    if (fd < 0) {
        return fail_store(err, e);
    }
    if (!ensure_private(fd, false, NULL, &e)) {
        jev_sys_close_quietly(fd);
        return fail_store(err, e);
    }
    int locked = jev_sys_flock(fd, LOCK_EX | LOCK_NB, &e);
    jev_sys_close_quietly(fd);
    if (locked < 0) {
        return fail_store(err, e);
    }
    *out_locked = (locked == 0);
    return true;
}

#else
typedef int jev_store_unix_unused_tu_t;
#endif /* !defined(_WIN32) */
