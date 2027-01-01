#ifndef JEV_SYS_H
#define JEV_SYS_H

#include "jev_base.h"

#if !defined(_WIN32)
#include <sys/stat.h>
#include <sys/types.h>

void jev_sys_close_quietly(int fd);
int jev_sys_openat(int dir, const char *name, int flags, unsigned int mode, int *out_errno);
int jev_sys_open_no_symlinks(int dir, const char *path, int flags, int *out_errno);
bool jev_sys_mkdirat(int dir, const char *name, mode_t mode, int *out_errno);
bool jev_sys_unlinkat(int dir, const char *name, int flags, int *out_errno);
bool jev_sys_renameat(int from, const char *a, int to, const char *b, int *out_errno);
bool jev_sys_linkat(int from, const char *a, int to, const char *b, int *out_errno);
/* Returns 1 if locked, 0 if LOCK_NB would block, -1 on error (setting *out_errno). */
int jev_sys_flock(int fd, int how, int *out_errno);
bool jev_sys_fstat(int fd, struct stat *out_st, int *out_errno);
bool jev_sys_fsync(int fd, int *out_errno);
bool jev_sys_set_cloexec(int fd, int *out_errno);
bool jev_sys_set_nonblock(int fd, int *out_errno);
bool jev_sys_pipe_cloexec(int out_fds[2], int *out_errno);
void jev_sys_kill_group(pid_t pid, int sig);
pid_t jev_sys_waitpid(pid_t pid, bool block, int *out_status, int *out_errno);
int32_t jev_sys_exit_code(int status);
#endif

/* Cross-platform monotonic milliseconds and sleep helper */
uint64_t jev_sys_now_ms(void);
void jev_sys_sleep_ms(uint64_t ms);

#endif /* JEV_SYS_H */
