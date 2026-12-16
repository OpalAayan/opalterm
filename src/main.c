#include "app.h"
#include "core/eloop.h"
#include "core/log.h"
#include "ipc/ipc.h"
#include "mux/mux.h"
#include "sys/pty.h"
#include "sys/vt.h"
#include "video/drm.h"
#include "video/font.h"
#include "video/render.h"

#include <errno.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
  AppConfig cfg;
  Eloop *el;
  int runtime_dir_fd;
  char runtime_dir_path[256];

  DrmState drm;
  bool drm_ready;

  FontState font;
  bool font_ready;

  VtState vt;
  bool vt_ready;

  IpcServer *ipc;
  Mux *mux;
  EloopSource *stdin_src;
} App;

typedef struct {
  uid_t uid;
  gid_t gid;
  char user[64];
  char home[256];
  char shell[256];
} TargetUser;

static void resolve_target_user(TargetUser *tu) {
  memset(tu, 0, sizeof(*tu));
  uid_t uid = getuid();
  gid_t gid = getgid();

  if (geteuid() == 0 && uid == 0) {
    const char *sudo_uid = getenv("SUDO_UID");
    if (sudo_uid && sudo_uid[0]) {
      char *end = NULL;
      unsigned long parsed = strtoul(sudo_uid, &end, 10);
      if (end != sudo_uid && *end == '\0' && parsed > 0 && parsed <= UINT_MAX)
        uid = (uid_t)parsed;
    }
    const char *sudo_gid = getenv("SUDO_GID");
    if (sudo_gid && sudo_gid[0]) {
      char *end = NULL;
      unsigned long parsed = strtoul(sudo_gid, &end, 10);
      if (end != sudo_gid && *end == '\0' && parsed <= UINT_MAX)
        gid = (gid_t)parsed;
    }
  }

  tu->uid = uid;
  tu->gid = gid;
  snprintf(tu->user, sizeof(tu->user), "user");
  snprintf(tu->home, sizeof(tu->home), "/");
  snprintf(tu->shell, sizeof(tu->shell), "/bin/sh");

  struct passwd pwd;
  struct passwd *res = NULL;
  char buf[4096];
  if (getpwuid_r(uid, &pwd, buf, sizeof(buf), &res) == 0 && res) {
    tu->gid = pwd.pw_gid;
    if (pwd.pw_name)
      snprintf(tu->user, sizeof(tu->user), "%s", pwd.pw_name);
    if (pwd.pw_dir)
      snprintf(tu->home, sizeof(tu->home), "%s", pwd.pw_dir);
    if (pwd.pw_shell && pwd.pw_shell[0])
      snprintf(tu->shell, sizeof(tu->shell), "%s", pwd.pw_shell);
  }
}

static void on_stop_signal(int signo, void *userdata) {
  App *app = userdata;
  LOG_INFO("Received signal %d, stopping.\n", signo);
  eloop_stop(app->el);
}

static void on_child_exit(pid_t pid, int status, void *userdata) {
  App *app = userdata;
  if (app->mux)
    mux_handle_child_exit(app->mux, pid, status);
}

static void on_mux_empty(void *userdata) {
  App *app = userdata;
  LOG_INFO("All tabs closed; exiting.\n");
  eloop_stop(app->el);
}

static void on_vt_release(void *userdata) {
  App *app = userdata;
  drm_suspend(&app->drm);
}

static void on_vt_acquire(void *userdata) {
  App *app = userdata;
  drm_resume(&app->drm);
  if (app->mux)
    mux_request_render(app->mux);
}

static void on_stdin_ready(int fd, uint32_t events, void *userdata) {
  App *app = userdata;
  if (!(events & EPOLLIN))
    return;

  char buf[4096];
  ssize_t n = read(fd, buf, sizeof(buf));
  if (n > 0 && app->vt.active && app->mux)
    mux_feed_input(app->mux, buf, (size_t)n);
}

static int on_ipc_command(const char *cmd, char *err_buf, size_t err_sz,
                          void *userdata) {
  App *app = userdata;
  int rc = -EINVAL;

  if (strcmp(cmd, "--new-tab") == 0) {
    rc = mux_new_tab(app->mux);
    if (rc < 0)
      snprintf(err_buf, err_sz, "cannot create new tab (%s)", strerror(-rc));
  } else if (strcmp(cmd, "--next") == 0) {
    rc = mux_next_tab(app->mux);
    if (rc < 0)
      snprintf(err_buf, err_sz, "cannot switch tab");
  } else if (strcmp(cmd, "--prev") == 0) {
    rc = mux_prev_tab(app->mux);
    if (rc < 0)
      snprintf(err_buf, err_sz, "cannot switch tab");
  } else if (strcmp(cmd, "--split-v") == 0) {
    rc = mux_split_v(app->mux);
    if (rc < 0)
      snprintf(err_buf, err_sz, "cannot split pane (%s)", strerror(-rc));
  } else if (strcmp(cmd, "--left") == 0) {
    rc = mux_focus_pane(app->mux, 0);
    if (rc < 0)
      snprintf(err_buf, err_sz, "no left pane");
  } else if (strcmp(cmd, "--right") == 0) {
    rc = mux_focus_pane(app->mux, 1);
    if (rc < 0)
      snprintf(err_buf, err_sz, "no right pane");
  } else if (strcmp(cmd, "--close") == 0) {
    rc = mux_close_active_pane(app->mux);
    if (rc < 0)
      snprintf(err_buf, err_sz, "cannot close pane");
  } else {
    snprintf(err_buf, err_sz, "unknown command '%s'", cmd);
    return -EINVAL;
  }

  return rc;
}

static void on_post_dispatch(void *userdata) {
  App *app = userdata;
  if (!app->vt.active || !app->mux || !mux_needs_render(app->mux))
    return;

  render_screen(&app->drm, &app->font, app->mux, &app->cfg);
  drm_present(&app->drm);
  mux_clear_render_flag(app->mux);
}

int main(int argc, char **argv) {
  int client_rc = ipc_try_client(argc, argv);
  if (client_rc == 0)
    return EXIT_SUCCESS;
  if (client_rc == 1)
    return EXIT_FAILURE;

  int exit_code = EXIT_FAILURE;
  App app;
  memset(&app, 0, sizeof(app));
  app.cfg = app_config_defaults();
  app.runtime_dir_fd = -1;
  app.drm.fd = -1;
  app.vt.tty_fd = -1;

  TargetUser tu;
  resolve_target_user(&tu);

  app.runtime_dir_fd = runtime_dir_open(tu.uid, tu.gid, app.runtime_dir_path,
                                        sizeof(app.runtime_dir_path));
  log_init_dirfd(app.runtime_dir_fd, tu.uid, tu.gid);
  LOG_INFO("opalterm starting (target uid=%lu)...\n", (unsigned long)tu.uid);

  app.el = eloop_create();
  if (!app.el) {
    LOG_FATAL("eloop_create failed.\n");
    goto cleanup;
  }

  eloop_add_signal(app.el, SIGINT, on_stop_signal, &app);
  eloop_add_signal(app.el, SIGTERM, on_stop_signal, &app);
  eloop_ignore_signal(app.el, SIGPIPE);
  eloop_set_child_cb(app.el, on_child_exit, &app);

  if (app.runtime_dir_fd >= 0) {
    app.ipc = ipc_server_create(app.el, app.runtime_dir_fd,
                                app.runtime_dir_path, tu.uid, tu.gid,
                                on_ipc_command, &app);
    if (!app.ipc)
      goto cleanup;
  } else {
    LOG_WARN("No secure runtime dir; IPC server disabled.\n");
  }

  if (drm_init(&app.drm) < 0)
    goto cleanup;
  app.drm_ready = true;

  if (font_init(&app.font, &app.cfg) < 0)
    goto cleanup;
  app.font_ready = true;

  if (vt_init(&app.vt, app.el, on_vt_release, on_vt_acquire, &app) < 0)
    goto cleanup;
  app.vt_ready = true;

  app.stdin_src = eloop_add_fd(app.el, STDIN_FILENO, EPOLLIN, on_stdin_ready, &app);
  if (!app.stdin_src) {
    LOG_FATAL("Failed to watch STDIN.\n");
    goto cleanup;
  }

  PtySpawnOpts spawn_opts = {
      .uid = tu.uid,
      .gid = tu.gid,
      .user = tu.user,
      .home = tu.home,
      .shell = tu.shell,
      .ipc_sock_path = ipc_server_socket_path(app.ipc),
      .argv = NULL,
  };

  app.mux = mux_create(app.el, &app.cfg, app.drm.width, app.drm.height,
                       app.font.cell_w, app.font.cell_h, &spawn_opts,
                       on_mux_empty, &app);
  if (!app.mux)
    goto cleanup;

  eloop_set_post_cb(app.el, on_post_dispatch, &app);

  render_screen(&app.drm, &app.font, app.mux, &app.cfg);
  drm_present(&app.drm);
  mux_clear_render_flag(app.mux);

  LOG_INFO("Interactive. Entering epoll main loop.\n");
  if (eloop_run(app.el) == 0)
    exit_code = EXIT_SUCCESS;

cleanup:
  if (app.mux) {
    mux_destroy(app.mux);
    app.mux = NULL;
  }
  if (app.stdin_src) {
    eloop_del_fd(app.el, app.stdin_src);
    app.stdin_src = NULL;
  }
  if (app.vt_ready)
    vt_cleanup(&app.vt);
  if (app.font_ready)
    font_destroy(&app.font);
  if (app.drm_ready)
    drm_destroy(&app.drm);
  if (app.ipc) {
    ipc_server_destroy(app.ipc);
    app.ipc = NULL;
  }
  if (app.el) {
    eloop_destroy(app.el);
    app.el = NULL;
  }
  LOG_INFO("Goodbye.\n");
  log_close();
  if (app.runtime_dir_fd >= 0) {
    close(app.runtime_dir_fd);
    app.runtime_dir_fd = -1;
  }
  return exit_code;
}
