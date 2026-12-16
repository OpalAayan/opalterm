#ifndef OPALTERM_CORE_LOG_H
#define OPALTERM_CORE_LOG_H

#include <stdarg.h>
#include <stddef.h>
#include <sys/types.h>

/*
 * Open (and create if needed) a private 0700 runtime directory owned by
 * target_uid. Never uses /tmp.
 *
 * Returns an open O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC fd on success,
 * or -errno on failure. If out_path is non-NULL, writes the directory path.
 */
int runtime_dir_open(uid_t target_uid, gid_t target_gid, char *out_path,
                     size_t out_sz);

/*
 * Initialize logging inside an already-verified runtime directory fd.
 * Falls back to stderr if log file creation fails.
 */
void log_init_dirfd(int dir_fd, uid_t target_uid, gid_t target_gid);
void log_close(void);

__attribute__((format(printf, 2, 0))) void
log_vmsg(const char *level, const char *fmt, va_list ap);

__attribute__((format(printf, 2, 3))) void
log_msg(const char *level, const char *fmt, ...);

#define LOG_INFO(...) log_msg("INFO", __VA_ARGS__)
#define LOG_WARN(...) log_msg("WARN", __VA_ARGS__)
#define LOG_ERR(...) log_msg("ERR", __VA_ARGS__)
#define LOG_FATAL(...) log_msg("FATAL", __VA_ARGS__)

#endif /* OPALTERM_CORE_LOG_H */
