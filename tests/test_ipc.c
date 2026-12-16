#include "core/eloop.h"
#include "core/log.h"
#include "ipc/ipc.h"

#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

typedef struct {
  Eloop *el;
  int cmd_count;
  bool saw_new_tab;
  int gui_acquire_count;
  int gui_release_count;
} IpcTestCtx;

static int on_gui_acquire(char *err_buf, size_t err_sz, void *ud) {
  (void)err_buf;
  (void)err_sz;
  IpcTestCtx *ctx = ud;
  ctx->gui_acquire_count++;
  return 0;
}

static void on_gui_release(void *ud) {
  IpcTestCtx *ctx = ud;
  ctx->gui_release_count++;
}

static int on_cmd(const char *cmd, char *err_buf, size_t err_sz, void *ud) {
  IpcTestCtx *ctx = ud;
  ctx->cmd_count++;
  if (strcmp(cmd, "--new-tab") == 0) {
    ctx->saw_new_tab = true;
    return 0;
  }
  snprintf(err_buf, err_sz, "unknown cmd %s", cmd);
  return -1;
}

static int connect_unix(const char *path) {
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  assert(fd >= 0);
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  assert(strlen(path) < sizeof(addr.sun_path));
  memcpy(addr.sun_path, path, strlen(path) + 1);
  assert(connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
  return fd;
}

static void on_stop_timer(EloopTimer *t, uint64_t exp, void *ud) {
  (void)t;
  (void)exp;
  Eloop *el = ud;
  eloop_stop(el);
}

int main(void) {
  char tmpl[] = "/tmp/opalterm_test_ipc_XXXXXX";
  char *dir = mkdtemp(tmpl);
  assert(dir != NULL);
  assert(chmod(dir, 0700) == 0);

  int dir_fd = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  assert(dir_fd >= 0);

  Eloop *el = eloop_create();
  assert(el != NULL);

  IpcTestCtx ctx = {.el = el};
  IpcServer *srv = ipc_server_create(el, dir_fd, dir, getuid(), getgid(),
                                     on_cmd, &ctx);
  assert(srv != NULL);
  ipc_server_set_gui_cbs(srv, on_gui_acquire, on_gui_release);

  const char *sock_path = ipc_server_socket_path(srv);
  struct stat st;
  assert(stat(sock_path, &st) == 0);
  assert((st.st_mode & 0777) == 0600);

  /* 1. Open a stalled client that sends nothing and holds open */
  int stalled_fd = connect_unix(sock_path);

  /* 2. Open a fast client and ensure it gets OK immediately without stalling */
  int fast_fd = connect_unix(sock_path);
  assert(write(fast_fd, "--new-tab\n", 10) == 10);

  /* Dispatch epoll until fast_fd receives reply */
  for (int i = 0; i < 20; i++) {
    eloop_dispatch_once(el, 20);
    if (ctx.saw_new_tab)
      break;
  }
  assert(ctx.saw_new_tab);

  char reply[64] = {0};
  ssize_t n = read(fast_fd, reply, sizeof(reply) - 1);
  assert(n > 0 && strcmp(reply, "OK\n") == 0);
  close(fast_fd);

  /* 3. Bad command returns ERR */
  int bad_fd = connect_unix(sock_path);
  assert(write(bad_fd, "--bogus\n", 8) == 8);
  for (int i = 0; i < 20 && ctx.cmd_count < 2; i++)
    eloop_dispatch_once(el, 20);
  memset(reply, 0, sizeof(reply));
  n = read(bad_fd, reply, sizeof(reply) - 1);
  assert(n > 0 && strncmp(reply, "ERR ", 4) == 0);
  close(bad_fd);

  /* 4. Wait past 500ms client timeout to verify stalled_fd gets timed out */
  EloopTimer *stop_t = eloop_add_timer(el, 650, 0, on_stop_timer, el);
  assert(stop_t != NULL);
  assert(eloop_run(el) == 0);

  memset(reply, 0, sizeof(reply));
  n = read(stalled_fd, reply, sizeof(reply) - 1);
  assert(n > 0 && strcmp(reply, "ERR timeout\n") == 0);
  close(stalled_fd);

  /* 5. GUI lease acquire/reject-second/explicit-release */
  int gui1 = connect_unix(sock_path);
  assert(write(gui1, "--gui-acquire\n", 14) == 14);
  for (int i = 0; i < 20 && ctx.gui_acquire_count < 1; i++)
    eloop_dispatch_once(el, 20);
  assert(ctx.gui_acquire_count == 1);
  memset(reply, 0, sizeof(reply));
  n = read(gui1, reply, sizeof(reply) - 1);
  assert(n > 0 && strcmp(reply, "OK\n") == 0);

  int gui2 = connect_unix(sock_path);
  assert(write(gui2, "--gui-acquire\n", 14) == 14);
  for (int i = 0; i < 10; i++)
    eloop_dispatch_once(el, 10);
  memset(reply, 0, sizeof(reply));
  n = read(gui2, reply, sizeof(reply) - 1);
  assert(n > 0 && strncmp(reply, "ERR ", 4) == 0);
  close(gui2);

  assert(write(gui1, "--gui-release\n", 14) == 14);
  for (int i = 0; i < 20 && ctx.gui_release_count < 1; i++)
    eloop_dispatch_once(el, 20);
  assert(ctx.gui_release_count == 1);
  memset(reply, 0, sizeof(reply));
  n = read(gui1, reply, sizeof(reply) - 1);
  assert(n > 0 && strcmp(reply, "OK\n") == 0);
  close(gui1);

  /* 6. GUI lease crash fail-safe: closing lease fd without release triggers release cb */
  int gui3 = connect_unix(sock_path);
  assert(write(gui3, "--gui-acquire\n", 14) == 14);
  for (int i = 0; i < 20 && ctx.gui_acquire_count < 2; i++)
    eloop_dispatch_once(el, 20);
  memset(reply, 0, sizeof(reply));
  n = read(gui3, reply, sizeof(reply) - 1);
  assert(n > 0 && strcmp(reply, "OK\n") == 0);
  close(gui3);
  for (int i = 0; i < 20 && ctx.gui_release_count < 2; i++)
    eloop_dispatch_once(el, 20);
  assert(ctx.gui_release_count == 2);

  eloop_del_timer(el, stop_t);
  ipc_server_destroy(srv);
  eloop_destroy(el);
  close(dir_fd);
  rmdir(dir);

  printf("test_ipc: PASS\n");
  return 0;
}
