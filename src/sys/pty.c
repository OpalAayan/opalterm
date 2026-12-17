#include "sys/pty.h"

#include "core/log.h"
#include "core/ring.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define PTY_WRITE_RING_INIT 4096U
#define PTY_WRITE_RING_MAX (1024U * 1024U)
#define PTY_READ_BUF_SIZE 4096U
#define PTY_MAX_READS_PER_TICK 32

struct Pty {
  int master_fd;
  pid_t child_pid;
  bool child_exited;
  int exit_status;
  bool eof_notified;

  Eloop *el;
  EloopSource *ev_src;
  RingBuf write_ring;

  pty_read_cb on_read;
  pty_eof_cb on_eof;
  void *userdata;
};

static void close_fds_from(unsigned int first_fd) {
  if (close_range(first_fd, ~0U, 0) == 0)
    return;

  long max_fd = sysconf(_SC_OPEN_MAX);
  if (max_fd < 0 || max_fd > 65536)
    max_fd = 4096;
  for (long fd = (long)first_fd; fd < max_fd; fd++)
    close((int)fd);
}

static void reset_child_signals(void) {
  sigset_t empty;
  sigemptyset(&empty);
  sigprocmask(SIG_SETMASK, &empty, NULL);

  static const int sigs[] = {SIGINT,  SIGTERM, SIGQUIT, SIGPIPE,
                             SIGCHLD, SIGHUP,  SIGUSR1, SIGUSR2,
                             SIGTSTP, SIGTTIN, SIGTTOU};
  for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
    signal(sigs[i], SIG_DFL);
}

static int pty_update_events(Pty *pty) {
  if (!pty->ev_src || pty->master_fd < 0)
    return 0;
  uint32_t ev = EPOLLIN;
  if (!ring_is_empty(&pty->write_ring))
    ev |= EPOLLOUT;
  return eloop_mod_fd(pty->el, pty->ev_src, ev);
}

static void pty_handle_eof(Pty *pty) {
  if (pty->ev_src) {
    eloop_del_fd(pty->el, pty->ev_src);
    pty->ev_src = NULL;
  }
  if (pty->master_fd >= 0) {
    close(pty->master_fd);
    pty->master_fd = -1;
  }
  if (!pty->eof_notified) {
    pty->eof_notified = true;
    if (pty->on_eof)
      pty->on_eof(pty, pty->userdata);
  }
}

static void pty_flush_write(Pty *pty) {
  while (!ring_is_empty(&pty->write_ring) && pty->master_fd >= 0) {
    const uint8_t *ptr = NULL;
    size_t avail = 0;
    ring_peek(&pty->write_ring, &ptr, &avail);
    if (!ptr || avail == 0)
      break;

    ssize_t n = write(pty->master_fd, ptr, avail);
    if (n > 0) {
      ring_consume(&pty->write_ring, (size_t)n);
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
      break;
    ring_clear(&pty->write_ring);
    break;
  }
  pty_update_events(pty);
}

static void pty_io_cb(int fd, uint32_t events, void *userdata) {
  Pty *pty = userdata;
  (void)fd;

  if (events & EPOLLOUT)
    pty_flush_write(pty);

  if (events & EPOLLIN) {
    char buf[PTY_READ_BUF_SIZE];
    for (int iter = 0; iter < PTY_MAX_READS_PER_TICK; iter++) {
      ssize_t n = read(pty->master_fd, buf, sizeof(buf));
      if (n > 0) {
        if (pty->on_read)
          pty->on_read(pty, buf, (size_t)n, pty->userdata);
        if (pty->master_fd < 0)
          return;
        continue;
      }
      if (n == 0 || (n < 0 && errno == EIO)) {
        pty_handle_eof(pty);
        return;
      }
      if (errno == EINTR)
        continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        break;
      pty_handle_eof(pty);
      return;
    }
  }

  if (events & (EPOLLHUP | EPOLLERR)) {
    /* Drain any final buffered bytes if EPOLLIN wasn't set with EPOLLHUP */
    char buf[PTY_READ_BUF_SIZE];
    for (int iter = 0; iter < PTY_MAX_READS_PER_TICK; iter++) {
      ssize_t n = read(pty->master_fd, buf, sizeof(buf));
      if (n > 0) {
        if (pty->on_read)
          pty->on_read(pty, buf, (size_t)n, pty->userdata);
        if (pty->master_fd < 0)
          return;
        continue;
      }
      if (n < 0 && errno == EINTR)
        continue;
      break;
    }
    pty_handle_eof(pty);
  }
}

static void __attribute__((noreturn))
exec_child_process(const char *slave_name, struct winsize ws,
                   const PtySpawnOpts *opts, bool drop_privs) {
  reset_child_signals();

  if (setsid() < 0)
    _exit(126);

  int slave = open(slave_name, O_RDWR | O_CLOEXEC);
  if (slave < 0)
    _exit(126);

  ioctl(slave, TIOCSCTTY, 0);
  ioctl(slave, TIOCSWINSZ, &ws);

  if (dup2(slave, STDIN_FILENO) < 0 || dup2(slave, STDOUT_FILENO) < 0 ||
      dup2(slave, STDERR_FILENO) < 0) {
    _exit(126);
  }
  if (slave > STDERR_FILENO)
    close(slave);

  close_fds_from(3);

  if (drop_privs) {
    if (!opts->user || initgroups(opts->user, opts->gid) < 0)
      _exit(126);
    if (setgid(opts->gid) < 0 || setuid(opts->uid) < 0)
      _exit(126);
    if (getuid() != opts->uid || geteuid() != opts->uid ||
        getgid() != opts->gid || getegid() != opts->gid)
      _exit(126);
  }

  unsetenv("DISPLAY");
  unsetenv("WAYLAND_DISPLAY");
  unsetenv("SUDO_COMMAND");
  unsetenv("SUDO_USER");
  unsetenv("SUDO_UID");
  unsetenv("SUDO_GID");

  setenv("TERM", "xterm-256color", 1);
  setenv("COLORTERM", "truecolor", 1);
  setenv("TERM_PROGRAM", "opalterm", 1);
  setenv("TERM_SESSION_TYPE", "kms", 1);

  if (opts->ipc_sock_path && opts->ipc_sock_path[0])
    setenv("OPALTERM_SOCK", opts->ipc_sock_path, 1);

  const char *shell =
      (opts->shell && opts->shell[0]) ? opts->shell : "/bin/sh";
  setenv("SHELL", shell, 1);

  if (drop_privs) {
    if (opts->user && opts->user[0]) {
      setenv("USER", opts->user, 1);
      setenv("LOGNAME", opts->user, 1);
    }
    if (opts->home && opts->home[0])
      setenv("HOME", opts->home, 1);
  } else {
    const char *cur_home = getenv("HOME");
    if ((!cur_home || !cur_home[0]) && opts->home && opts->home[0])
      setenv("HOME", opts->home, 1);
  }

  if (opts->cwd && opts->cwd[0] == '/' && chdir(opts->cwd) == 0) {
    /* Started in requested CWD */
  } else if (opts->home && opts->home[0] == '/' && chdir(opts->home) == 0) {
    /* Fallback to user $HOME so new tabs never inherit launch CWD */
  } else if (chdir("/") == 0) {
    /* Final fallback */
  }

  if (opts->shell_integration && opts->shell_integration[0] &&
      strcmp(opts->shell_integration, "disabled") != 0) {
    setenv("OPALTERM_SHELL_INTEGRATION", opts->shell_integration, 1);
    if (opts->datadir && opts->datadir[0]) {
      setenv("OPALTERM_INSTALLATION_DIR", opts->datadir, 1);
      char si_dir[512];
      int n = snprintf(si_dir, sizeof(si_dir), "%s/shell-integration",
                       opts->datadir);
      if (n > 0 && (size_t)n < sizeof(si_dir)) {
        setenv("OPALTERM_INJECTED_XDG_DIR", si_dir, 1);
        const char *old_xdg = getenv("XDG_DATA_DIRS");
        const char *base_xdg =
            (old_xdg && old_xdg[0]) ? old_xdg : "/usr/local/share:/usr/share";
        char new_xdg[2048];
        int xn = snprintf(new_xdg, sizeof(new_xdg), "%s:%s", si_dir, base_xdg);
        if (xn > 0 && (size_t)xn < sizeof(new_xdg))
          setenv("XDG_DATA_DIRS", new_xdg, 1);
      }
    }
  } else {
    unsetenv("OPALTERM_SHELL_INTEGRATION");
    unsetenv("OPALTERM_INSTALLATION_DIR");
    unsetenv("OPALTERM_INJECTED_XDG_DIR");
  }

  if (opts->argv && opts->argv[0]) {
    /* POSIX execvp takes char *const argv[] */
    size_t argc = 0;
    while (opts->argv[argc])
      argc++;
    char *exec_argv[64];
    if (argc >= sizeof(exec_argv) / sizeof(exec_argv[0]))
      _exit(126);
    for (size_t i = 0; i <= argc; i++) {
      union {
        const char *c;
        char *m;
      } u = {.c = opts->argv[i]};
      exec_argv[i] = u.m;
    }
    execvp(exec_argv[0], exec_argv);
    _exit(127);
  }

  union {
    const char *c;
    char *m;
  } sh_u = {.c = shell};
  char *default_argv[2] = {sh_u.m, NULL};
  execvp(default_argv[0], default_argv);
  _exit(127);
}

Pty *pty_spawn(Eloop *el, unsigned short rows, unsigned short cols,
               unsigned short xpixel, unsigned short ypixel,
               const PtySpawnOpts *opts, pty_read_cb on_read, pty_eof_cb on_eof,
               void *userdata) {
  if (!el || !opts)
    return NULL;

  int master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
  if (master < 0) {
    LOG_ERR("posix_openpt failed: %s\n", strerror(errno));
    return NULL;
  }

  if (grantpt(master) < 0 || unlockpt(master) < 0) {
    LOG_ERR("grantpt/unlockpt failed: %s\n", strerror(errno));
    close(master);
    return NULL;
  }

  char slave_name[128];
  if (ptsname_r(master, slave_name, sizeof(slave_name)) != 0) {
    LOG_ERR("ptsname_r failed: %s\n", strerror(errno));
    close(master);
    return NULL;
  }

  bool drop_privs = (geteuid() == 0 && opts->uid != 0);
  if (drop_privs) {
    if (chown(slave_name, opts->uid, opts->gid) < 0 ||
        chmod(slave_name, 0620) < 0) {
      LOG_ERR("chown/chmod %s failed: %s\n", slave_name, strerror(errno));
      close(master);
      return NULL;
    }
  }

  Pty *pty = calloc(1, sizeof(*pty));
  if (!pty) {
    close(master);
    return NULL;
  }

  if (ring_init(&pty->write_ring, PTY_WRITE_RING_INIT, PTY_WRITE_RING_MAX) <
      0) {
    free(pty);
    close(master);
    return NULL;
  }

  pty->master_fd = master;
  pty->child_pid = -1;
  pty->el = el;
  pty->on_read = on_read;
  pty->on_eof = on_eof;
  pty->userdata = userdata;

  struct winsize ws = {
      .ws_row = rows,
      .ws_col = cols,
      .ws_xpixel = xpixel,
      .ws_ypixel = ypixel,
  };

  pid_t pid = fork();
  if (pid < 0) {
    LOG_ERR("fork failed: %s\n", strerror(errno));
    ring_free(&pty->write_ring);
    free(pty);
    close(master);
    return NULL;
  }

  if (pid == 0) {
    exec_child_process(slave_name, ws, opts, drop_privs);
  }

  pty->child_pid = pid;
  pty->ev_src = eloop_add_fd(el, master, EPOLLIN, pty_io_cb, pty);
  if (!pty->ev_src) {
    LOG_ERR("eloop_add_fd failed for pty\n");
    kill(-pid, SIGHUP);
    waitpid(pid, NULL, 0);
    ring_free(&pty->write_ring);
    free(pty);
    close(master);
    return NULL;
  }

  return pty;
}

void pty_destroy(Pty *pty) {
  if (!pty)
    return;

  if (pty->ev_src) {
    eloop_del_fd(pty->el, pty->ev_src);
    pty->ev_src = NULL;
  }
  if (pty->master_fd >= 0) {
    close(pty->master_fd);
    pty->master_fd = -1;
  }
  if (!pty->child_exited && pty->child_pid > 0) {
    kill(-pty->child_pid, SIGHUP);
    waitpid(pty->child_pid, NULL, WNOHANG);
  }
  ring_free(&pty->write_ring);
  free(pty);
}

int pty_write(Pty *pty, const void *data, size_t len) {
  if (!pty || (!data && len > 0))
    return -EINVAL;
  if (len == 0)
    return 0;
  if (pty->master_fd < 0)
    return -EPIPE;

  const uint8_t *bytes = (const uint8_t *)data;
  if (ring_is_empty(&pty->write_ring)) {
    ssize_t n = write(pty->master_fd, bytes, len);
    if (n > 0) {
      if ((size_t)n >= len)
        return 0;
      bytes += (size_t)n;
      len -= (size_t)n;
    } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
               errno != EINTR) {
      return -errno;
    }
  }

  int rc = ring_write(&pty->write_ring, bytes, len);
  if (rc < 0)
    return rc;

  return pty_update_events(pty);
}

int pty_resize(Pty *pty, unsigned short rows, unsigned short cols,
               unsigned short xpixel, unsigned short ypixel) {
  if (!pty || pty->master_fd < 0)
    return -EINVAL;

  struct winsize ws = {
      .ws_row = rows,
      .ws_col = cols,
      .ws_xpixel = xpixel,
      .ws_ypixel = ypixel,
  };
  if (ioctl(pty->master_fd, TIOCSWINSZ, &ws) < 0)
    return -errno;
  return 0;
}

void pty_mark_exited(Pty *pty, int wait_status) {
  if (!pty)
    return;
  pty->child_exited = true;
  pty->exit_status = wait_status;
}

pid_t pty_child_pid(const Pty *pty) { return pty ? pty->child_pid : -1; }
int pty_master_fd(const Pty *pty) { return pty ? pty->master_fd : -1; }
bool pty_is_exited(const Pty *pty) { return pty && pty->child_exited; }
bool pty_is_eof(const Pty *pty) { return !pty || pty->eof_notified; }
