#include "ipc/ipc.h"

#include "core/log.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define IPC_MAX_CLIENTS 16
#define IPC_CMD_BUF_SIZE 256
#define IPC_CLIENT_TIMEOUT_MS 500
#define IPC_REPLY_TIMEOUT_MS 2000

typedef struct IpcClient {
  int fd;
  IpcServer *srv;
  EloopSource *ev_src;
  EloopTimer *timer;
  char buf[IPC_CMD_BUF_SIZE];
  size_t len;
  struct IpcClient *next;
} IpcClient;

struct IpcServer {
  Eloop *el;
  int listen_fd;
  int runtime_dir_fd;
  EloopSource *accept_src;
  uid_t allowed_uid;
  ipc_cmd_cb on_cmd;
  ipc_gui_acquire_cb on_gui_acquire;
  ipc_gui_release_cb on_gui_release;
  void *userdata;
  char sock_path[108];
  IpcClient *clients;
  IpcClient *gui_lease_client;
  size_t num_clients;
  bool destroying;
};

static const char *ipc_normalize_cmd(const char *arg) {
  if (strcmp(arg, "--new-tab") == 0 || strcmp(arg, "-nt") == 0)
    return "--new-tab";
  if (strcmp(arg, "--next") == 0 || strcmp(arg, "-n") == 0)
    return "--next";
  if (strcmp(arg, "--prev") == 0 || strcmp(arg, "-p") == 0)
    return "--prev";
  if (strcmp(arg, "--split-v") == 0 || strcmp(arg, "-s") == 0)
    return "--split-v";
  if (strcmp(arg, "--split-h") == 0 || strcmp(arg, "-sh") == 0)
    return "--split-h";
  if (strcmp(arg, "--left") == 0 || strcmp(arg, "-l") == 0)
    return "--left";
  if (strcmp(arg, "--right") == 0 || strcmp(arg, "-r") == 0)
    return "--right";
  if (strcmp(arg, "--up") == 0 || strcmp(arg, "-u") == 0)
    return "--up";
  if (strcmp(arg, "--down") == 0 || strcmp(arg, "-d") == 0)
    return "--down";
  if (strcmp(arg, "--close") == 0 || strcmp(arg, "-c") == 0)
    return "--close";
  if (strcmp(arg, "--zoom-in") == 0)
    return "--zoom-in";
  if (strcmp(arg, "--zoom-out") == 0)
    return "--zoom-out";
  if (strcmp(arg, "--zoom-reset") == 0)
    return "--zoom-reset";
  if (strcmp(arg, "--resize-left") == 0)
    return "--resize-left";
  if (strcmp(arg, "--resize-right") == 0)
    return "--resize-right";
  if (strcmp(arg, "--resize-up") == 0)
    return "--resize-up";
  if (strcmp(arg, "--resize-down") == 0)
    return "--resize-down";
  if (strcmp(arg, "--scroll-up") == 0)
    return "--scroll-up";
  if (strcmp(arg, "--scroll-down") == 0)
    return "--scroll-down";
  if (strcmp(arg, "--copy-mode") == 0)
    return "--copy-mode";
  if (strcmp(arg, "--paste") == 0)
    return "--paste";
  return NULL;
}

static int resolve_client_sock_path(char *out, size_t out_sz) {
  const char *env_sock = getenv("OPALTERM_SOCK");
  if (env_sock && env_sock[0]) {
    if (strlen(env_sock) >= out_sz)
      return -ENAMETOOLONG;
    memcpy(out, env_sock, strlen(env_sock) + 1);
    return 0;
  }

  char dir[256];
  int dfd = runtime_dir_open(getuid(), getgid(), dir, sizeof(dir));
  if (dfd >= 0) {
    close(dfd);
    int n = snprintf(out, out_sz, "%s/ipc.sock", dir);
    if (n < 0 || (size_t)n >= out_sz)
      return -ENAMETOOLONG;
    return 0;
  }

  return dfd;
}

static void print_help(void) {
  char sock_path[108];
  if (resolve_client_sock_path(sock_path, sizeof(sock_path)) < 0)
    snprintf(sock_path, sizeof(sock_path), "$XDG_RUNTIME_DIR/opalterm/ipc.sock");

  fprintf(stdout,
          "opalterm -- Bare-metal DRM terminal multiplexer\n"
          "\n"
          "Usage:\n"
          "  opalterm                     Start the terminal (server mode)\n"
          "  opalterm <command>           Send IPC command to running server\n"
          "  opalterm --run-gui <cmd...>  Suspend DRM/input, run GUI, resume\n"
          "\n"
          "IPC Commands:\n"
          "  --new-tab,  -nt              Open a new tab\n"
          "  --next,     -n               Switch to the next tab\n"
          "  --prev,     -p               Switch to the previous tab\n"
          "  --split-v,  -s               Split active tab vertically\n"
          "  --split-h,  -sh              Split active tab horizontally\n"
          "  --left,     -l               Focus left pane\n"
          "  --right,    -r               Focus right pane\n"
          "  --up,       -u               Focus top pane\n"
          "  --down,     -d               Focus bottom pane\n"
          "  --close,    -c               Close active pane/tab\n"
          "  --zoom-in                    Increase font size\n"
          "  --zoom-out                   Decrease font size\n"
          "  --zoom-reset                 Reset font size\n"
          "  --resize-left                Resize split divider left\n"
          "  --resize-right               Resize split divider right\n"
          "  --resize-up                  Resize split divider up\n"
          "  --resize-down                Resize split divider down\n"
          "  --scroll-up                  Scroll active pane up\n"
          "  --scroll-down                Scroll active pane down\n"
          "  --copy-mode                  Toggle copy mode\n"
          "  --paste                      Paste clipboard into active pane\n"
          "  --run-gui,  -g <cmd...>      Launch compositor cleanly\n"
          "  --help,     -h               Show this help message\n"
          "\n"
          "IPC: %s\n",
          sock_path);
}

static int send_all_nosignal(int fd, const char *buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return -errno;
    }
    off += (size_t)n;
  }
  return 0;
}

static int client_send_and_wait(int sock, const char *line, char *reply,
                                size_t reply_sz) {
  if (send_all_nosignal(sock, line, strlen(line)) < 0)
    return -1;

  struct pollfd pfd = {.fd = sock, .events = POLLIN};
  int pret = poll(&pfd, 1, IPC_REPLY_TIMEOUT_MS);
  if (pret <= 0)
    return -ETIMEDOUT;

  ssize_t rlen = read(sock, reply, reply_sz - 1);
  if (rlen <= 0)
    return -EIO;
  reply[rlen] = '\0';
  return (strncmp(reply, "OK", 2) == 0) ? 0 : 1;
}

static int client_run_gui(int sock, int argc, char **argv) {
  if (argc < 3 || !argv[2][0]) {
    fprintf(stderr, "opalterm: --run-gui requires a command to execute.\n");
    close(sock);
    return 1;
  }

  char reply[256] = {0};
  int rc = client_send_and_wait(sock, "--gui-acquire\n", reply, sizeof(reply));
  if (rc != 0) {
    if (rc == -ETIMEDOUT)
      fprintf(stderr, "opalterm: timed out acquiring GUI lease.\n");
    else if (reply[0])
      fprintf(stderr, "opalterm: %s", reply);
    else
      fprintf(stderr, "opalterm: failed to acquire GUI lease.\n");
    close(sock);
    return 1;
  }

  pid_t pid = fork();
  if (pid < 0) {
    perror("fork");
    (void)client_send_and_wait(sock, "--gui-release\n", reply, sizeof(reply));
    close(sock);
    return 1;
  }

  if (pid == 0) {
    /* sock has SOCK_CLOEXEC so the compositor never inherits the lease */
    execvp(argv[2], &argv[2]);
    perror("execvp");
    _exit(127);
  }

  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }

  (void)client_send_and_wait(sock, "--gui-release\n", reply, sizeof(reply));
  close(sock);

  return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 1;
}

int ipc_try_client(int argc, char **argv) {
  if (argc >= 2 &&
      (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
    print_help();
    return 0;
  }

  bool is_run_gui = false;
  const char *cmd = NULL;
  if (argc >= 2) {
    if (strcmp(argv[1], "--run-gui") == 0 || strcmp(argv[1], "-g") == 0) {
      is_run_gui = true;
      if (argc < 3) {
        fprintf(stderr, "opalterm: --run-gui requires a command.\n");
        return 1;
      }
    } else {
      cmd = ipc_normalize_cmd(argv[1]);
      if (!cmd) {
        fprintf(stderr,
                "opalterm: unknown command '%s'\n"
                "Use --help (-h) to see available commands.\n",
                argv[1]);
        return 1;
      }
    }
  }

  char sock_path[108];
  if (resolve_client_sock_path(sock_path, sizeof(sock_path)) < 0) {
    if (argc >= 2) {
      fprintf(stderr, "opalterm: cannot resolve runtime IPC socket path.\n");
      return 1;
    }
    return -1;
  }

  int sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (sock < 0)
    return (argc >= 2) ? 1 : -1;

  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  if (strlen(sock_path) >= sizeof(addr.sun_path)) {
    close(sock);
    return (argc >= 2) ? 1 : -1;
  }
  memcpy(addr.sun_path, sock_path, strlen(sock_path) + 1);

  if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    int err = errno;
    close(sock);
    if (argc >= 2) {
      fprintf(stderr, "opalterm: server not running (%s: %s)\n", sock_path,
              strerror(err));
      return 1;
    }
    return -1;
  }

  if (argc < 2) {
    fprintf(stderr,
            "opalterm: server already running.\n"
            "Use --new-tab (-nt), --next (-n), --prev (-p),\n"
            "    --split-v (-s), --split-h (-sh), --left (-l),\n"
            "    --right (-r), --up (-u), --down (-d),\n"
            "    --close (-c), --run-gui (-g), or --help (-h).\n");
    close(sock);
    return 1;
  }

  if (is_run_gui)
    return client_run_gui(sock, argc, argv);

  char msg[64];
  snprintf(msg, sizeof(msg), "%s\n", cmd);
  char reply[256] = {0};
  int rc = client_send_and_wait(sock, msg, reply, sizeof(reply));
  close(sock);

  if (rc == 0)
    return 0;

  if (rc == -ETIMEDOUT)
    fprintf(stderr, "opalterm: timed out waiting for server reply.\n");
  else if (reply[0])
    fprintf(stderr, "opalterm: %s%s", reply,
            (reply[strlen(reply) - 1] == '\n') ? "" : "\n");
  else
    fprintf(stderr, "opalterm: failed to communicate with server.\n");
  return 1;
}

static void client_destroy(IpcClient *c) {
  if (!c)
    return;

  IpcServer *srv = c->srv;
  if (srv) {
    if (srv->gui_lease_client == c) {
      srv->gui_lease_client = NULL;
      if (srv->on_gui_release && !srv->destroying) {
        LOG_WARN("IPC: GUI lease client disconnected; releasing lease.\n");
        srv->on_gui_release(srv->userdata);
      }
    }

    IpcClient **pp = &srv->clients;
    while (*pp) {
      if (*pp == c) {
        *pp = c->next;
        srv->num_clients--;
        break;
      }
      pp = &(*pp)->next;
    }
  }

  if (c->timer && srv) {
    eloop_del_timer(srv->el, c->timer);
    c->timer = NULL;
  }
  if (c->ev_src && srv) {
    eloop_del_fd(srv->el, c->ev_src);
    c->ev_src = NULL;
  }
  if (c->fd >= 0) {
    close(c->fd);
    c->fd = -1;
  }
  free(c);
}

static void client_reply_and_close(IpcClient *c, const char *reply) {
  if (c->fd >= 0 && reply)
    send_all_nosignal(c->fd, reply, strlen(reply));
  client_destroy(c);
}

static void client_timeout_cb(EloopTimer *timer, uint64_t exp, void *userdata) {
  (void)timer;
  (void)exp;
  IpcClient *c = userdata;
  LOG_WARN("IPC: Client timed out.\n");
  client_reply_and_close(c, "ERR timeout\n");
}

static void client_dispatch_cmd(IpcClient *c) {
  IpcServer *srv = c->srv;
  while (c->len > 0 &&
         (c->buf[c->len - 1] == '\n' || c->buf[c->len - 1] == '\r')) {
    c->len--;
  }
  c->buf[c->len] = '\0';

  if (c->len == 0) {
    if (srv->gui_lease_client == c) {
      c->len = 0;
      send_all_nosignal(c->fd, "ERR empty command\n", 18);
    } else {
      client_reply_and_close(c, "ERR empty command\n");
    }
    return;
  }

  if (srv->gui_lease_client == c) {
    if (strcmp(c->buf, "--gui-release") == 0) {
      srv->gui_lease_client = NULL;
      if (srv->on_gui_release)
        srv->on_gui_release(srv->userdata);
      client_reply_and_close(c, "OK\n");
      return;
    }
    c->len = 0;
    c->buf[0] = '\0';
    send_all_nosignal(c->fd, "ERR gui lease active\n", 21);
    return;
  }

  if (strcmp(c->buf, "--gui-acquire") == 0) {
    if (!srv->on_gui_acquire || !srv->on_gui_release) {
      client_reply_and_close(c, "ERR gui handoff not supported\n");
      return;
    }
    if (srv->gui_lease_client != NULL) {
      client_reply_and_close(c, "ERR gui session already active\n");
      return;
    }
    char err_buf[192] = "cannot acquire gui lease";
    int rc = srv->on_gui_acquire(err_buf, sizeof(err_buf), srv->userdata);
    if (rc < 0) {
      char reply[256];
      snprintf(reply, sizeof(reply), "ERR %s\n", err_buf);
      client_reply_and_close(c, reply);
      return;
    }

    if (c->timer) {
      eloop_del_timer(srv->el, c->timer);
      c->timer = NULL;
    }
    c->len = 0;
    c->buf[0] = '\0';
    srv->gui_lease_client = c;
    send_all_nosignal(c->fd, "OK\n", 3);
    return;
  }

  char err_buf[192] = "command failed";
  int rc = srv->on_cmd(c->buf, err_buf, sizeof(err_buf), srv->userdata);
  if (rc == 0) {
    client_reply_and_close(c, "OK\n");
  } else {
    char reply[256];
    snprintf(reply, sizeof(reply), "ERR %s\n", err_buf);
    client_reply_and_close(c, reply);
  }
}

static void client_io_cb(int fd, uint32_t events, void *userdata) {
  IpcClient *c = userdata;
  if (events & (EPOLLERR | EPOLLHUP)) {
    if (!(events & EPOLLIN)) {
      client_destroy(c);
      return;
    }
  }

  for (;;) {
    if (c->len >= sizeof(c->buf) - 1) {
      client_reply_and_close(c, "ERR command too long\n");
      return;
    }
    ssize_t n = read(fd, c->buf + c->len, sizeof(c->buf) - 1 - c->len);
    if (n > 0) {
      c->len += (size_t)n;
      c->buf[c->len] = '\0';
      if (memchr(c->buf, '\n', c->len)) {
        client_dispatch_cmd(c);
        return;
      }
      continue;
    }
    if (n == 0) {
      if (c->len > 0 && c->srv->gui_lease_client != c)
        client_dispatch_cmd(c);
      else
        client_destroy(c);
      return;
    }
    if (errno == EINTR)
      continue;
    if (errno == EAGAIN || errno == EWOULDBLOCK)
      return;
    client_destroy(c);
    return;
  }
}

static void accept_cb(int fd, uint32_t events, void *userdata) {
  IpcServer *srv = userdata;
  (void)events;

  for (;;) {
    int cfd = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (cfd < 0) {
      if (errno == EINTR)
        continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        break;
      LOG_WARN("IPC accept4 failed: %s\n", strerror(errno));
      break;
    }

    struct ucred cred;
    socklen_t clen = sizeof(cred);
    if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) < 0 ||
        (cred.uid != srv->allowed_uid && cred.uid != 0)) {
      LOG_WARN("IPC rejected unauthorized peer UID.\n");
      send_all_nosignal(cfd, "ERR unauthorized\n", 17);
      close(cfd);
      continue;
    }

    if (srv->num_clients >= IPC_MAX_CLIENTS) {
      send_all_nosignal(cfd, "ERR server busy\n", 16);
      close(cfd);
      continue;
    }

    IpcClient *c = calloc(1, sizeof(*c));
    if (!c) {
      close(cfd);
      continue;
    }
    c->fd = cfd;
    c->srv = srv;

    c->ev_src = eloop_add_fd(srv->el, cfd, EPOLLIN, client_io_cb, c);
    c->timer = eloop_add_timer(srv->el, IPC_CLIENT_TIMEOUT_MS, 0,
                               client_timeout_cb, c);
    if (!c->ev_src || !c->timer) {
      if (c->timer)
        eloop_del_timer(srv->el, c->timer);
      if (c->ev_src)
        eloop_del_fd(srv->el, c->ev_src);
      close(cfd);
      free(c);
      continue;
    }

    c->next = srv->clients;
    srv->clients = c;
    srv->num_clients++;
  }
}

IpcServer *ipc_server_create(Eloop *el, int runtime_dir_fd,
                             const char *runtime_dir_path, uid_t allowed_uid,
                             gid_t allowed_gid, ipc_cmd_cb on_cmd,
                             void *userdata) {
  if (!el || runtime_dir_fd < 0 || !runtime_dir_path || !on_cmd)
    return NULL;

  IpcServer *srv = calloc(1, sizeof(*srv));
  if (!srv)
    return NULL;

  srv->el = el;
  srv->listen_fd = -1;
  srv->runtime_dir_fd = runtime_dir_fd;
  srv->allowed_uid = allowed_uid;
  srv->on_cmd = on_cmd;
  srv->userdata = userdata;

  int n = snprintf(srv->sock_path, sizeof(srv->sock_path), "%s/ipc.sock",
                   runtime_dir_path);
  if (n < 0 || (size_t)n >= sizeof(srv->sock_path)) {
    LOG_FATAL("IPC socket path too long.\n");
    free(srv);
    return NULL;
  }

  unlinkat(runtime_dir_fd, "ipc.sock", 0);

  srv->listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (srv->listen_fd < 0) {
    LOG_FATAL("socket() failed: %s\n", strerror(errno));
    free(srv);
    return NULL;
  }

  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  memcpy(addr.sun_path, srv->sock_path, (size_t)n + 1);

  if (bind(srv->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    LOG_FATAL("bind(%s) failed: %s\n", srv->sock_path, strerror(errno));
    close(srv->listen_fd);
    free(srv);
    return NULL;
  }

  chmod(srv->sock_path, 0600);
  if (geteuid() == 0 && allowed_uid != 0) {
    if (chown(srv->sock_path, allowed_uid, allowed_gid) < 0)
      LOG_WARN("chown(%s) failed: %s\n", srv->sock_path, strerror(errno));
  }

  if (listen(srv->listen_fd, 16) < 0) {
    LOG_FATAL("listen() failed: %s\n", strerror(errno));
    unlinkat(runtime_dir_fd, "ipc.sock", 0);
    close(srv->listen_fd);
    free(srv);
    return NULL;
  }

  srv->accept_src = eloop_add_fd(el, srv->listen_fd, EPOLLIN, accept_cb, srv);
  if (!srv->accept_src) {
    unlinkat(runtime_dir_fd, "ipc.sock", 0);
    close(srv->listen_fd);
    free(srv);
    return NULL;
  }

  LOG_INFO("IPC server listening on %s\n", srv->sock_path);
  return srv;
}

void ipc_server_set_gui_cbs(IpcServer *srv, ipc_gui_acquire_cb on_acquire,
                            ipc_gui_release_cb on_release) {
  if (!srv)
    return;
  srv->on_gui_acquire = on_acquire;
  srv->on_gui_release = on_release;
}

void ipc_server_destroy(IpcServer *srv) {
  if (!srv)
    return;

  srv->destroying = true;
  while (srv->clients)
    client_destroy(srv->clients);

  if (srv->accept_src) {
    eloop_del_fd(srv->el, srv->accept_src);
    srv->accept_src = NULL;
  }
  if (srv->listen_fd >= 0) {
    close(srv->listen_fd);
    srv->listen_fd = -1;
  }
  if (srv->runtime_dir_fd >= 0)
    unlinkat(srv->runtime_dir_fd, "ipc.sock", 0);
  free(srv);
}

const char *ipc_server_socket_path(const IpcServer *srv) {
  return srv ? srv->sock_path : NULL;
}
