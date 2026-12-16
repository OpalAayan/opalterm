#include "core/log.h"

#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static FILE *g_logfile = NULL;

static int verify_base_dir(const char *path, uid_t target_uid) {
  struct stat st;
  if (lstat(path, &st) < 0)
    return -errno;
  if (!S_ISDIR(st.st_mode))
    return -ENOTDIR;
  if (st.st_uid != target_uid)
    return -EACCES;
  if ((st.st_mode & 0077) != 0)
    return -EPERM;
  return 0;
}

static int ensure_dir_0700(const char *path, uid_t target_uid, gid_t target_gid,
                           bool allow_root_chown) {
  if (mkdir(path, 0700) < 0 && errno != EEXIST)
    return -errno;

  int dfd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (dfd < 0)
    return -errno;

  struct stat st;
  if (fstat(dfd, &st) < 0) {
    int err = -errno;
    close(dfd);
    return err;
  }
  if (!S_ISDIR(st.st_mode)) {
    close(dfd);
    return -ENOTDIR;
  }

  uid_t euid = geteuid();
  if (allow_root_chown && euid == 0 && target_uid != 0 && st.st_uid == 0) {
    if (fchown(dfd, target_uid, target_gid) < 0 || fchmod(dfd, 0700) < 0 ||
        fstat(dfd, &st) < 0) {
      int err = -errno;
      close(dfd);
      return err;
    }
  }

  if (st.st_uid != target_uid || (st.st_mode & 0077) != 0) {
    close(dfd);
    return -EACCES;
  }

  return dfd;
}

static int open_subdir_0700(const char *parent, const char *child,
                            uid_t target_uid, gid_t target_gid) {
  char full[512];
  int n = snprintf(full, sizeof(full), "%s/%s", parent, child);
  if (n < 0 || (size_t)n >= sizeof(full))
    return -ENAMETOOLONG;
  return ensure_dir_0700(full, target_uid, target_gid, true);
}

static int try_home_state_dir(uid_t target_uid, gid_t target_gid, char *out,
                              size_t out_sz) {
  struct passwd pwd;
  struct passwd *res = NULL;
  char buf[4096];

  if (getpwuid_r(target_uid, &pwd, buf, sizeof(buf), &res) != 0 || !res ||
      !pwd.pw_dir || pwd.pw_dir[0] != '/') {
    return -ENOENT;
  }

  struct stat st;
  if (lstat(pwd.pw_dir, &st) < 0)
    return -errno;
  if (!S_ISDIR(st.st_mode) || st.st_uid != target_uid ||
      (st.st_mode & 0022) != 0) {
    return -EACCES;
  }

  char p1[512];
  int n = snprintf(p1, sizeof(p1), "%s/.local", pwd.pw_dir);
  if (n < 0 || (size_t)n >= sizeof(p1))
    return -ENAMETOOLONG;
  int d1 = ensure_dir_0700(p1, target_uid, target_gid, true);
  if (d1 < 0)
    return d1;
  close(d1);

  char p2[512];
  n = snprintf(p2, sizeof(p2), "%s/state", p1);
  if (n < 0 || (size_t)n >= sizeof(p2))
    return -ENAMETOOLONG;
  int d2 = ensure_dir_0700(p2, target_uid, target_gid, true);
  if (d2 < 0)
    return d2;
  close(d2);

  char p3[512];
  n = snprintf(p3, sizeof(p3), "%s/opalterm", p2);
  if (n < 0 || (size_t)n >= sizeof(p3))
    return -ENAMETOOLONG;
  int d3 = ensure_dir_0700(p3, target_uid, target_gid, true);
  if (d3 < 0)
    return d3;

  if (out && out_sz > 0) {
    if (strlen(p3) >= out_sz) {
      close(d3);
      return -ENAMETOOLONG;
    }
    memcpy(out, p3, strlen(p3) + 1);
  }
  return d3;
}

int runtime_dir_open(uid_t target_uid, gid_t target_gid, char *out_path,
                     size_t out_sz) {
  const char *env_override = getenv("OPALTERM_RUNTIME_DIR");
  if (env_override && env_override[0] == '/') {
    int dfd = ensure_dir_0700(env_override, target_uid, target_gid, true);
    if (dfd >= 0) {
      if (out_path && out_sz > 0) {
        if (strlen(env_override) >= out_sz) {
          close(dfd);
          return -ENAMETOOLONG;
        }
        memcpy(out_path, env_override, strlen(env_override) + 1);
      }
      return dfd;
    }
  }

  const char *xdg = getenv("XDG_RUNTIME_DIR");
  if (xdg && xdg[0] == '/' && verify_base_dir(xdg, target_uid) == 0) {
    int dfd = open_subdir_0700(xdg, "opalterm", target_uid, target_gid);
    if (dfd >= 0) {
      if (out_path && out_sz > 0) {
        int n = snprintf(out_path, out_sz, "%s/opalterm", xdg);
        if (n < 0 || (size_t)n >= out_sz) {
          close(dfd);
          return -ENAMETOOLONG;
        }
      }
      return dfd;
    }
  }

  char run_user[128];
  snprintf(run_user, sizeof(run_user), "/run/user/%lu",
           (unsigned long)target_uid);
  if (verify_base_dir(run_user, target_uid) == 0) {
    int dfd = open_subdir_0700(run_user, "opalterm", target_uid, target_gid);
    if (dfd >= 0) {
      if (out_path && out_sz > 0) {
        int n = snprintf(out_path, out_sz, "%s/opalterm", run_user);
        if (n < 0 || (size_t)n >= out_sz) {
          close(dfd);
          return -ENAMETOOLONG;
        }
      }
      return dfd;
    }
  }

  return try_home_state_dir(target_uid, target_gid, out_path, out_sz);
}

void log_init_dirfd(int dir_fd, uid_t target_uid, gid_t target_gid) {
  log_close();

  if (dir_fd < 0) {
    g_logfile = stderr;
    return;
  }

  int fd = openat(dir_fd, "opalterm.log",
                  O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) {
    g_logfile = stderr;
    return;
  }

  if (geteuid() == 0 && target_uid != 0) {
    if (fchown(fd, target_uid, target_gid) < 0) {
      close(fd);
      g_logfile = stderr;
      return;
    }
  }

  FILE *fp = fdopen(fd, "w");
  if (!fp) {
    close(fd);
    g_logfile = stderr;
    return;
  }

  g_logfile = fp;
}

void log_close(void) {
  if (g_logfile && g_logfile != stderr) {
    fclose(g_logfile);
  }
  g_logfile = NULL;
}

void log_vmsg(const char *level, const char *fmt, va_list ap) {
  if (!g_logfile)
    return;

  time_t now = time(NULL);
  struct tm tm_buf;
  char tb[16];
  if (localtime_r(&now, &tm_buf))
    strftime(tb, sizeof(tb), "%H:%M:%S", &tm_buf);
  else
    snprintf(tb, sizeof(tb), "00:00:00");

  fprintf(g_logfile, "[%s][%s] ", tb, level);
  vfprintf(g_logfile, fmt, ap);
  fflush(g_logfile);
}

void log_msg(const char *level, const char *fmt, ...) {
  if (!g_logfile)
    return;
  va_list ap;
  va_start(ap, fmt);
  log_vmsg(level, fmt, ap);
  va_end(ap);
}
