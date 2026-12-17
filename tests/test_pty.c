#include "core/eloop.h"
#include "sys/pty.h"

#include <assert.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
  Eloop *el;
  Pty *pty;
  char output[65536];
  size_t out_len;
  bool eof_seen;
  bool timer_fired_during_flood;
  size_t flood_bytes;
} PtyTestCtx;

static void on_pty_read(Pty *pty, const char *data, size_t len, void *ud) {
  (void)pty;
  PtyTestCtx *ctx = ud;
  ctx->flood_bytes += len;
  size_t space = sizeof(ctx->output) - 1 - ctx->out_len;
  size_t copy = len < space ? len : space;
  if (copy > 0) {
    memcpy(ctx->output + ctx->out_len, data, copy);
    ctx->out_len += copy;
    ctx->output[ctx->out_len] = '\0';
  }
}

static void on_pty_eof(Pty *pty, void *ud) {
  (void)pty;
  PtyTestCtx *ctx = ud;
  ctx->eof_seen = true;
  eloop_stop(ctx->el);
}

static void on_child_exit(pid_t pid, int status, void *ud) {
  PtyTestCtx *ctx = ud;
  if (ctx->pty && pty_child_pid(ctx->pty) == pid)
    pty_mark_exited(ctx->pty, status);
}

static void on_flood_timer(EloopTimer *t, uint64_t exp, void *ud) {
  (void)t;
  (void)exp;
  PtyTestCtx *ctx = ud;
  ctx->timer_fired_during_flood = true;
}

static void test_env_and_fd_isolation(void) {
  Eloop *el = eloop_create();
  assert(el != NULL);

  PtyTestCtx ctx = {.el = el};
  eloop_set_child_cb(el, on_child_exit, &ctx);

  /* Deliberately leak an open pipe WITHOUT O_CLOEXEC in parent */
  int leaked_pipe[2];
  assert(pipe(leaked_pipe) == 0);
  int leaked_fd = leaked_pipe[0];
  assert(leaked_fd >= 3);

  char cmd[256];
  snprintf(cmd, sizeof(cmd),
           "printf \"TERM=%%s COLORTERM=%%s TYPE=%%s \" \"$TERM\" \"$COLORTERM\" \"$TERM_SESSION_TYPE\"; "
           "if [ -e /proc/$$/fd/%d ]; then echo LEAKED; else echo CLEAN; fi",
           leaked_fd);

  const char *const argv[] = {"/bin/sh", "-c", cmd, NULL};
  PtySpawnOpts opts = {
      .uid = getuid(),
      .gid = getgid(),
      .user = "test",
      .home = "/tmp",
      .shell = "/bin/sh",
      .ipc_sock_path = NULL,
      .argv = argv,
  };

  ctx.pty = pty_spawn(el, 24, 80, 640, 480, &opts, on_pty_read, on_pty_eof,
                      &ctx);
  assert(ctx.pty != NULL);

  assert(eloop_run(el) == 0);
  assert(ctx.eof_seen);
  assert(strstr(ctx.output, "TERM=xterm-256color") != NULL);
  assert(strstr(ctx.output, "COLORTERM=truecolor") != NULL);
  assert(strstr(ctx.output, "TYPE=kms") != NULL);
  assert(strstr(ctx.output, "CLEAN") != NULL);
  assert(strstr(ctx.output, "LEAKED") == NULL);

  close(leaked_pipe[0]);
  close(leaked_pipe[1]);
  pty_destroy(ctx.pty);
  eloop_destroy(el);
}

static void test_flood_fairness(void) {
  Eloop *el = eloop_create();
  assert(el != NULL);

  PtyTestCtx ctx = {.el = el};
  eloop_set_child_cb(el, on_child_exit, &ctx);

  /* Emit ~600 KiB of output so epoll runs multiple ticks without starving timers */
  const char *const argv[] = {
      "/bin/sh", "-c",
      "i=0; while [ $i -lt 600 ]; do "
      "printf '0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
      "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
      "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\\n'; "
      "i=$((i+1)); done",
      NULL};
  PtySpawnOpts opts = {
      .uid = getuid(),
      .gid = getgid(),
      .user = "test",
      .home = "/tmp",
      .shell = "/bin/sh",
      .ipc_sock_path = NULL,
      .argv = argv,
  };

  ctx.pty = pty_spawn(el, 24, 80, 640, 480, &opts, on_pty_read, on_pty_eof,
                      &ctx);
  assert(ctx.pty != NULL);

  EloopTimer *t = eloop_add_timer(el, 1, 0, on_flood_timer, &ctx);
  assert(t != NULL);

  assert(eloop_run(el) == 0);
  assert(ctx.eof_seen);
  assert(ctx.flood_bytes >= 60000);
  assert(ctx.timer_fired_during_flood);

  eloop_del_timer(el, t);
  pty_destroy(ctx.pty);
  eloop_destroy(el);
}

static void test_cwd_and_shell_integration(void) {
  Eloop *el = eloop_create();
  assert(el != NULL);

  PtyTestCtx ctx = {.el = el};
  eloop_set_child_cb(el, on_child_exit, &ctx);

  /* Case A: cwd=NULL must fall back to home ("/tmp"), not parent's cwd */
  const char *const argv_a[] = {
      "/bin/sh", "-c",
      "printf \"PWD=%s|PROG=%s|SI=%s|XDG=%s|INJ=%s\\n\" "
      "\"$(pwd -P)\" \"$TERM_PROGRAM\" \"$OPALTERM_SHELL_INTEGRATION\" "
      "\"$XDG_DATA_DIRS\" \"$OPALTERM_INJECTED_XDG_DIR\"",
      NULL};
  PtySpawnOpts opts_a = {
      .uid = getuid(),
      .gid = getgid(),
      .user = "test",
      .home = "/tmp",
      .shell = "/bin/sh",
      .cwd = NULL,
      .shell_integration = "enabled",
      .datadir = "/usr/local/share/opalterm",
      .argv = argv_a,
  };
  ctx.pty = pty_spawn(el, 24, 80, 640, 480, &opts_a, on_pty_read, on_pty_eof,
                      &ctx);
  assert(ctx.pty != NULL);
  assert(eloop_run(el) == 0);
  assert(strstr(ctx.output, "PWD=/tmp|") != NULL);
  assert(strstr(ctx.output, "PROG=opalterm|") != NULL);
  assert(strstr(ctx.output, "SI=enabled|") != NULL);
  assert(strstr(ctx.output, "XDG=/usr/local/share/opalterm/shell-integration:") !=
         NULL);
  assert(strstr(ctx.output, "INJ=/usr/local/share/opalterm/shell-integration") !=
         NULL);
  pty_destroy(ctx.pty);
  eloop_destroy(el);

  /* Case B: explicit cwd="/var/tmp" + shell_integration="disabled" */
  el = eloop_create();
  assert(el != NULL);
  memset(&ctx, 0, sizeof(ctx));
  ctx.el = el;
  eloop_set_child_cb(el, on_child_exit, &ctx);
  const char *const argv_b[] = {
      "/bin/sh", "-c",
      "printf \"PWD=%s|SI=%s\\n\" \"$(pwd -P)\" \"$OPALTERM_SHELL_INTEGRATION\"",
      NULL};
  PtySpawnOpts opts_b = {
      .uid = getuid(),
      .gid = getgid(),
      .user = "test",
      .home = "/tmp",
      .shell = "/bin/sh",
      .cwd = "/var/tmp",
      .shell_integration = "disabled",
      .datadir = "/usr/local/share/opalterm",
      .argv = argv_b,
  };
  ctx.pty = pty_spawn(el, 24, 80, 640, 480, &opts_b, on_pty_read, on_pty_eof,
                      &ctx);
  assert(ctx.pty != NULL);
  assert(eloop_run(el) == 0);
  assert(strstr(ctx.output, "PWD=/var/tmp|") != NULL);
  assert(strstr(ctx.output, "|SI=\r\n") != NULL ||
         strstr(ctx.output, "|SI=\n") != NULL);
  pty_destroy(ctx.pty);

  eloop_destroy(el);
}

int main(void) {
  test_env_and_fd_isolation();
  test_flood_fairness();
  test_cwd_and_shell_integration();
  printf("test_pty: PASS\n");
  return 0;
}
