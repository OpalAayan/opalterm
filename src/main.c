#include "app.h"
#include "core/eloop.h"
#include "core/log.h"
#include "input/input.h"
#include "input/keymap.h"
#include "ipc/ipc.h"
#include "mux/mux.h"
#include "sys/pty.h"
#include "sys/seat.h"
#include "sys/udev_mon.h"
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

#define RESUME_RETRY_INTERVAL_MS 50U
#define RESUME_MAX_RETRIES 40

typedef struct {
  AppConfig cfg;
  Eloop *el;
  int runtime_dir_fd;
  char runtime_dir_path[256];

  Seat *seat;
  UdevMon *udev_mon;
  Input *input;

  DrmState drm;
  bool drm_ready;

  FontState font;
  bool font_ready;

  IpcServer *ipc;
  Mux *mux;

  EloopTimer *resume_timer;
  int resume_retries;
  bool gui_active;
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

static int app_zoom_font(App *app, int delta, bool reset) {
  if (!app->font_ready || !app->mux)
    return -EINVAL;
  int target = reset ? app->cfg.font_size : (app->font.px_size + delta);
  if (font_resize(&app->font, target) < 0)
    return -EINVAL;
  return mux_resize(app->mux, app->drm.width, app->drm.height,
                    app->font.cell_w, app->font.cell_h);
}

static void on_resume_timer(EloopTimer *timer, uint64_t exp, void *userdata) {
  (void)timer;
  (void)exp;
  App *app = userdata;

  if (app->gui_active) {
    eloop_timer_update(app->resume_timer, 0, 0);
    return;
  }

  if (seat_is_gui_suspended(app->seat)) {
    int src = seat_try_resume_from_gui(app->seat);
    if (src < 0) {
      if (++app->resume_retries >= RESUME_MAX_RETRIES) {
        LOG_ERR("Timed out resuming seat after GUI exit.\n");
        eloop_timer_update(app->resume_timer, 0, 0);
      }
      return;
    }
  }

  int drc = drm_resume(&app->drm, app->seat);
  if (drc < 0) {
    if (++app->resume_retries >= RESUME_MAX_RETRIES) {
      LOG_ERR("Timed out resuming DRM master (%s).\n", strerror(-drc));
      eloop_timer_update(app->resume_timer, 0, 0);
    }
    return;
  }

  eloop_timer_update(app->resume_timer, 0, 0);
  app->resume_retries = 0;
  input_wake(app->input);
  if (app->mux)
    mux_request_render(app->mux);
  LOG_INFO("Resumed DRM and input cleanly.\n");
}

static void on_seat_disable(void *userdata) {
  App *app = userdata;
  if (app->resume_timer)
    eloop_timer_update(app->resume_timer, 0, 0);
  if (app->input)
    input_sleep(app->input);
  if (app->drm_ready)
    drm_suspend(&app->drm, app->seat, false);
}

static void on_seat_enable(void *userdata) {
  App *app = userdata;
  if (app->gui_active || !app->drm_ready)
    return;

  if (drm_resume(&app->drm, app->seat) < 0) {
    app->resume_retries = 0;
    if (app->resume_timer)
      eloop_timer_update(app->resume_timer, RESUME_RETRY_INTERVAL_MS,
                         RESUME_RETRY_INTERVAL_MS);
    return;
  }

  if (app->input)
    input_wake(app->input);
  if (app->mux)
    mux_request_render(app->mux);
}

static int on_gui_acquire(char *err_buf, size_t err_sz, void *userdata) {
  App *app = userdata;
  if (app->gui_active) {
    snprintf(err_buf, err_sz, "gui session already active");
    return -EBUSY;
  }

  if (app->resume_timer)
    eloop_timer_update(app->resume_timer, 0, 0);

  app->gui_active = true;
  if (app->input)
    input_sleep(app->input);
  if (app->drm_ready)
    drm_suspend(&app->drm, app->seat, true);
  if (app->seat)
    seat_suspend_for_gui(app->seat);
  return 0;
}

static void on_gui_release(void *userdata) {
  App *app = userdata;
  app->gui_active = false;
  app->resume_retries = 0;
  if (app->resume_timer)
    eloop_timer_update(app->resume_timer, RESUME_RETRY_INTERVAL_MS,
                       RESUME_RETRY_INTERVAL_MS);
}

static void on_udev_input_add(const char *devnode, void *userdata) {
  App *app = userdata;
  if (app->input)
    input_add_device(app->input, devnode);
}

static void on_udev_input_remove(const char *devnode, void *userdata) {
  App *app = userdata;
  if (app->input)
    input_remove_device(app->input, devnode);
}

static int seat_open_dev_cb(const char *path, int *out_dev_id, void *userdata) {
  App *app = userdata;
  return seat_open_device(app->seat, path, out_dev_id);
}

static void seat_close_dev_cb(int fd, int dev_id, void *userdata) {
  App *app = userdata;
  seat_close_device(app->seat, fd, dev_id);
}

static void on_key_event(const InputKeyEvent *ev, void *userdata) {
  App *app = userdata;
  if (!app->mux || app->gui_active || !seat_is_active(app->seat))
    return;

  int vt_num = 0;
  switch (keymap_match_action(ev, &vt_num)) {
  case KEY_ACTION_VT_SWITCH:
    seat_switch_vt(app->seat, vt_num);
    return;
  case KEY_ACTION_NEW_TAB:
    mux_new_tab(app->mux);
    return;
  case KEY_ACTION_CLOSE_PANE:
    mux_close_active_pane(app->mux);
    return;
  case KEY_ACTION_NEXT_TAB:
    mux_next_tab(app->mux);
    return;
  case KEY_ACTION_PREV_TAB:
    mux_prev_tab(app->mux);
    return;
  case KEY_ACTION_SPLIT_V:
    mux_split_v(app->mux);
    return;
  case KEY_ACTION_SPLIT_H:
    mux_split_h(app->mux);
    return;
  case KEY_ACTION_FOCUS_LEFT:
    mux_focus_dir(app->mux, MUX_DIR_LEFT);
    return;
  case KEY_ACTION_FOCUS_RIGHT:
    mux_focus_dir(app->mux, MUX_DIR_RIGHT);
    return;
  case KEY_ACTION_FOCUS_UP:
    mux_focus_dir(app->mux, MUX_DIR_UP);
    return;
  case KEY_ACTION_FOCUS_DOWN:
    mux_focus_dir(app->mux, MUX_DIR_DOWN);
    return;
  case KEY_ACTION_ZOOM_IN:
    app_zoom_font(app, 2, false);
    return;
  case KEY_ACTION_ZOOM_OUT:
    app_zoom_font(app, -2, false);
    return;
  case KEY_ACTION_ZOOM_RESET:
    app_zoom_font(app, 0, true);
    return;
  case KEY_ACTION_NONE:
    break;
  }

  mux_handle_key(app->mux, ev);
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
  } else if (strcmp(cmd, "--split-h") == 0) {
    rc = mux_split_h(app->mux);
    if (rc < 0)
      snprintf(err_buf, err_sz, "cannot split pane (%s)", strerror(-rc));
  } else if (strcmp(cmd, "--left") == 0) {
    rc = mux_focus_dir(app->mux, MUX_DIR_LEFT);
    if (rc < 0)
      snprintf(err_buf, err_sz, "no left pane");
  } else if (strcmp(cmd, "--right") == 0) {
    rc = mux_focus_dir(app->mux, MUX_DIR_RIGHT);
    if (rc < 0)
      snprintf(err_buf, err_sz, "no right pane");
  } else if (strcmp(cmd, "--up") == 0) {
    rc = mux_focus_dir(app->mux, MUX_DIR_UP);
    if (rc < 0)
      snprintf(err_buf, err_sz, "no top pane");
  } else if (strcmp(cmd, "--down") == 0) {
    rc = mux_focus_dir(app->mux, MUX_DIR_DOWN);
    if (rc < 0)
      snprintf(err_buf, err_sz, "no bottom pane");
  } else if (strcmp(cmd, "--close") == 0) {
    rc = mux_close_active_pane(app->mux);
    if (rc < 0)
      snprintf(err_buf, err_sz, "cannot close pane");
  } else if (strcmp(cmd, "--zoom-in") == 0) {
    rc = app_zoom_font(app, 2, false);
    if (rc < 0)
      snprintf(err_buf, err_sz, "cannot zoom in");
  } else if (strcmp(cmd, "--zoom-out") == 0) {
    rc = app_zoom_font(app, -2, false);
    if (rc < 0)
      snprintf(err_buf, err_sz, "cannot zoom out");
  } else if (strcmp(cmd, "--zoom-reset") == 0) {
    rc = app_zoom_font(app, 0, true);
    if (rc < 0)
      snprintf(err_buf, err_sz, "cannot reset zoom");
  } else {
    snprintf(err_buf, err_sz, "unknown command '%s'", cmd);
    return -EINVAL;
  }

  return rc;
}

static void on_post_dispatch(void *userdata) {
  App *app = userdata;
  if (app->gui_active || !seat_is_active(app->seat) || !app->mux ||
      !mux_needs_render(app->mux))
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
  app.drm.dev_id = -1;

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
    ipc_server_set_gui_cbs(app.ipc, on_gui_acquire, on_gui_release);
  } else {
    LOG_WARN("No secure runtime dir; IPC server disabled.\n");
  }

  app.seat = seat_create(app.el, on_seat_enable, on_seat_disable, &app);
  if (!app.seat)
    goto cleanup;

  if (drm_init(&app.drm, app.seat) < 0)
    goto cleanup;
  app.drm_ready = true;

  if (font_init(&app.font, &app.cfg) < 0)
    goto cleanup;
  app.font_ready = true;

  InputDeviceOps in_ops = {
      .open_dev = seat_open_dev_cb,
      .close_dev = seat_close_dev_cb,
      .userdata = &app,
      .skip_probe = false,
  };
  app.input = input_create(app.el, &in_ops, on_key_event, &app);
  if (!app.input)
    goto cleanup;

  app.udev_mon =
      udev_mon_create(app.el, seat_name(app.seat), on_udev_input_add,
                      on_udev_input_remove, &app);
  if (!app.udev_mon)
    goto cleanup;
  udev_mon_scan_inputs(app.udev_mon);

  app.resume_timer = eloop_add_timer(app.el, 0, 0, on_resume_timer, &app);
  if (!app.resume_timer)
    goto cleanup;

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

  if (seat_is_active(app.seat)) {
    render_screen(&app.drm, &app.font, app.mux, &app.cfg);
    drm_present(&app.drm);
    mux_clear_render_flag(app.mux);
  }

  LOG_INFO("Interactive (rootless libseat + evdev/xkb). Entering epoll loop.\n");
  if (eloop_run(app.el) == 0)
    exit_code = EXIT_SUCCESS;

cleanup:
  if (app.mux) {
    mux_destroy(app.mux);
    app.mux = NULL;
  }
  if (app.resume_timer) {
    eloop_del_timer(app.el, app.resume_timer);
    app.resume_timer = NULL;
  }
  if (app.udev_mon) {
    udev_mon_destroy(app.udev_mon);
    app.udev_mon = NULL;
  }
  if (app.input) {
    input_destroy(app.input);
    app.input = NULL;
  }
  if (app.font_ready)
    font_destroy(&app.font);
  if (app.drm_ready)
    drm_destroy(&app.drm, app.seat);
  if (app.seat) {
    seat_destroy(app.seat);
    app.seat = NULL;
  }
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
