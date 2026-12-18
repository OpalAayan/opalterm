#include "app.h"
#include "core/config.h"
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

#ifndef OPALTERM_DATADIR
#define OPALTERM_DATADIR "/usr/local/share/opalterm"
#endif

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
  Renderer *renderer;
  bool pending_redraw;

  IpcServer *ipc;
  Mux *mux;

  EloopTimer *resume_timer;
  EloopTimer *dpms_timer;
  EloopTimer *cursor_blink_timer;
  EloopTimer *anim_timer;
  bool cursor_blink_on;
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

  if (getuid() == tu->uid) {
    const char *env_shell = getenv("SHELL");
    if (env_shell && env_shell[0] == '/' && access(env_shell, X_OK) == 0)
      snprintf(tu->shell, sizeof(tu->shell), "%s", env_shell);
  }
}

static void resolve_datadir(char *buf, size_t cap) {
  if (!buf || cap == 0)
    return;
  buf[0] = '\0';

  char probe[512];
  int n = snprintf(probe, sizeof(probe), "%s/shell-integration", OPALTERM_DATADIR);
  if (n > 0 && (size_t)n < sizeof(probe) && access(probe, R_OK | X_OK) == 0) {
    snprintf(buf, cap, "%s", OPALTERM_DATADIR);
    return;
  }

  char exe[512];
  ssize_t rl = readlink("/proc/self/exe", exe, sizeof(exe) - 1U);
  if (rl > 0) {
    exe[(size_t)rl] = '\0';
    char *slash = strrchr(exe, '/');
    if (slash) {
      *slash = '\0';
      n = snprintf(probe, sizeof(probe), "%s/shell-integration", exe);
      if (n > 0 && (size_t)n < sizeof(probe) &&
          access(probe, R_OK | X_OK) == 0) {
        snprintf(buf, cap, "%s", exe);
        return;
      }
    }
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

static void app_try_render(App *app) {
  if (!app || app->gui_active || !app->drm_ready || !app->renderer ||
      !app->mux || !seat_is_active(app->seat) || drm_is_dpms_off(&app->drm))
    return;
  if (!mux_needs_render(app->mux) && !app->pending_redraw)
    return;
  if (drm_is_flipping(&app->drm)) {
    app->pending_redraw = true;
    return;
  }

  RenderRect damage[64];
  size_t n_damage = 0;
  uint32_t *fb = drm_back_pixels(&app->drm);
  uint32_t stride_px = drm_back_stride_px(&app->drm);

  if (render_frame_for_buf(app->renderer, drm_back_index(&app->drm), fb,
                           stride_px, &app->font, app->mux, &app->cfg, damage,
                           64, &n_damage) < 0)
    return;

  mux_clear_render_flag(app->mux);
  app->pending_redraw = render_has_dirty(app->renderer);
  if (app->anim_timer) {
    if (render_needs_anim_tick(app->renderer))
      eloop_timer_update(app->anim_timer, 16, 16);
    else
      eloop_timer_update(app->anim_timer, 0, 0);
  }

  if (n_damage == 0)
    return;

  if (drm_swap(&app->drm, damage, n_damage) < 0) {
    render_invalidate(app->renderer);
    app->pending_redraw = true;
  }
}

static void on_drm_pflip(void *userdata) {
  App *app = userdata;
  app_try_render(app);
}

static void on_cursor_blink_timer(EloopTimer *timer, uint64_t exp,
                                  void *userdata) {
  (void)timer;
  (void)exp;
  App *app = userdata;
  if (!app || app->gui_active || !app->drm_ready || !seat_is_active(app->seat) ||
      drm_is_dpms_off(&app->drm) || !app->cfg.cursor_blink)
    return;
  const Pane *ap = app->mux ? mux_active_pane(app->mux) : NULL;
  if (!ap || !ap->cursor_visible || ap->scroll_offset > 0 || ap->copy.active ||
      !ap->cursor_blink)
    return;
  app->cursor_blink_on = !app->cursor_blink_on;
  if (app->renderer) {
    render_set_cursor_blink_phase(app->renderer, app->cursor_blink_on);
    app->pending_redraw = true;
  }
}

static void on_anim_timer(EloopTimer *timer, uint64_t exp, void *userdata) {
  (void)timer;
  (void)exp;
  App *app = userdata;
  if (!app || app->gui_active || !app->drm_ready || !seat_is_active(app->seat) ||
      drm_is_dpms_off(&app->drm))
    return;
  app->pending_redraw = true;
}

static void app_reset_idle_timer(App *app, bool wake_display) {
  if (!app)
    return;
  if (wake_display && app->drm_ready && drm_is_dpms_off(&app->drm)) {
    if (drm_set_dpms(&app->drm, true) == 0) {
      if (app->renderer) {
        app->cursor_blink_on = true;
        render_set_cursor_blink_phase(app->renderer, true);
        render_invalidate(app->renderer);
      }
      if (app->cursor_blink_timer && app->cfg.cursor_blink &&
          app->cfg.cursor_blink_ms > 0) {
        eloop_timer_update(app->cursor_blink_timer, app->cfg.cursor_blink_ms,
                           app->cfg.cursor_blink_ms);
      }
      app->pending_redraw = true;
      app_try_render(app);
    }
  }
  if (app->dpms_timer && !app->gui_active && seat_is_active(app->seat) &&
      app->cfg.dpms_timeout_sec > 0) {
    uint64_t ms = (uint64_t)app->cfg.dpms_timeout_sec * 1000U;
    eloop_timer_update(app->dpms_timer, ms, 0);
  }
}

static void on_dpms_timer(EloopTimer *timer, uint64_t exp, void *userdata) {
  (void)timer;
  (void)exp;
  App *app = userdata;
  if (!app || app->gui_active || !app->drm_ready || !seat_is_active(app->seat))
    return;
  if (app->cursor_blink_timer)
    eloop_timer_update(app->cursor_blink_timer, 0, 0);
  if (app->anim_timer)
    eloop_timer_update(app->anim_timer, 0, 0);
  drm_set_dpms(&app->drm, false);
}

static int app_zoom_font(App *app, int delta, bool reset) {
  if (!app->font_ready || !app->mux)
    return -EINVAL;
  int target = reset ? app->cfg.font_size : (app->font.px_size + delta);
  if (font_resize(&app->font, target) < 0)
    return -EINVAL;
  if (app->renderer) {
    render_resize(app->renderer, app->drm.width, app->drm.height, &app->font,
                  &app->cfg);
    app->pending_redraw = true;
  }
  return mux_resize(app->mux, app->drm.width, app->drm.height,
                    app->font.cell_w, app->font.cell_h);
}

static void app_finish_resume(App *app) {
  if (app->input) {
    input_wake(app->input);
    input_set_pointer_bounds(app->input, app->drm.width, app->drm.height);
  }
  if (app->renderer && app->font_ready) {
    render_set_sw_pointer(app->renderer, false, 0, 0);
    render_resize(app->renderer, app->drm.width, app->drm.height, &app->font,
                  &app->cfg);
    app->pending_redraw = true;
  }
  if (app->mux && app->font_ready) {
    mux_resize(app->mux, app->drm.width, app->drm.height, app->font.cell_w,
               app->font.cell_h);
    mux_request_render(app->mux);
  }
  app_reset_idle_timer(app, false);
  if (app->cursor_blink_timer && app->cfg.cursor_blink &&
      app->cfg.cursor_blink_ms > 0) {
    app->cursor_blink_on = true;
    if (app->renderer)
      render_set_cursor_blink_phase(app->renderer, true);
    eloop_timer_update(app->cursor_blink_timer, app->cfg.cursor_blink_ms,
                       app->cfg.cursor_blink_ms);
  }
  app_try_render(app);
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
  app_finish_resume(app);
  LOG_INFO("Resumed DRM and input cleanly.\n");
}

static void on_seat_disable(void *userdata) {
  App *app = userdata;
  if (app->resume_timer)
    eloop_timer_update(app->resume_timer, 0, 0);
  if (app->dpms_timer)
    eloop_timer_update(app->dpms_timer, 0, 0);
  if (app->cursor_blink_timer)
    eloop_timer_update(app->cursor_blink_timer, 0, 0);
  if (app->anim_timer)
    eloop_timer_update(app->anim_timer, 0, 0);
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

  app_finish_resume(app);
}

static int on_gui_acquire(char *err_buf, size_t err_sz, void *userdata) {
  App *app = userdata;
  if (app->gui_active) {
    snprintf(err_buf, err_sz, "gui session already active");
    return -EBUSY;
  }

  if (app->resume_timer)
    eloop_timer_update(app->resume_timer, 0, 0);
  if (app->dpms_timer)
    eloop_timer_update(app->dpms_timer, 0, 0);
  if (app->cursor_blink_timer)
    eloop_timer_update(app->cursor_blink_timer, 0, 0);
  if (app->anim_timer)
    eloop_timer_update(app->anim_timer, 0, 0);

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

static void on_udev_drm_change(void *userdata) {
  App *app = userdata;
  if (!app || app->gui_active || !app->drm_ready || !seat_is_active(app->seat))
    return;

  int changed = drm_reprobe(&app->drm);
  if (changed > 0) {
    if (app->input)
      input_set_pointer_bounds(app->input, app->drm.width, app->drm.height);
    if (app->renderer && app->font_ready) {
      render_set_sw_pointer(app->renderer, false, 0, 0);
      render_resize(app->renderer, app->drm.width, app->drm.height, &app->font,
                    &app->cfg);
      app->pending_redraw = true;
    }
    if (app->mux && app->font_ready) {
      mux_resize(app->mux, app->drm.width, app->drm.height, app->font.cell_w,
                 app->font.cell_h);
      mux_request_render(app->mux);
    }
    app_reset_idle_timer(app, true);
    app_try_render(app);
  }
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

  if (app->drm_ready && drm_is_dpms_off(&app->drm)) {
    app_reset_idle_timer(app, true);
    return;
  }
  app_reset_idle_timer(app, false);
  if (app->cfg.cursor_blink && app->cursor_blink_timer &&
      app->cfg.cursor_blink_ms > 0) {
    app->cursor_blink_on = true;
    if (app->renderer)
      render_set_cursor_blink_phase(app->renderer, true);
    eloop_timer_update(app->cursor_blink_timer, app->cfg.cursor_blink_ms,
                       app->cfg.cursor_blink_ms);
  }

  int param = 0;
  KeyAction act = keymap_match_table(&app->cfg.keybinds, ev, &param);
  if (act != KEY_ACTION_NONE && ev->is_repeat) {
    switch (act) {
    case KEY_ACTION_VT_SWITCH:
    case KEY_ACTION_NEW_TAB:
    case KEY_ACTION_CLOSE_PANE:
    case KEY_ACTION_CLOSE_TAB:
    case KEY_ACTION_SPLIT_V:
    case KEY_ACTION_SPLIT_H:
    case KEY_ACTION_COPY_MODE:
    case KEY_ACTION_COPY_YANK:
    case KEY_ACTION_TAB_SELECT:
      return;
    default:
      break;
    }
  }

  switch (act) {
  case KEY_ACTION_VT_SWITCH:
    seat_switch_vt(app->seat, param);
    return;
  case KEY_ACTION_NEW_TAB:
    mux_new_tab(app->mux);
    return;
  case KEY_ACTION_CLOSE_PANE:
    mux_close_active_pane(app->mux);
    return;
  case KEY_ACTION_CLOSE_TAB:
    mux_close_active_tab(app->mux);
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
  case KEY_ACTION_SCROLL_UP: {
    Pane *ap = mux_active_pane(app->mux);
    int half = (ap && ap->term_rows > 2) ? (ap->term_rows / 2) : 12;
    mux_scroll_up(app->mux, half);
    return;
  }
  case KEY_ACTION_SCROLL_DOWN: {
    Pane *ap = mux_active_pane(app->mux);
    int half = (ap && ap->term_rows > 2) ? (ap->term_rows / 2) : 12;
    mux_scroll_down(app->mux, half);
    return;
  }
  case KEY_ACTION_SCROLL_LINE_UP:
    mux_scroll_up(app->mux, 1);
    return;
  case KEY_ACTION_SCROLL_LINE_DOWN:
    mux_scroll_down(app->mux, 1);
    return;
  case KEY_ACTION_SCROLL_TOP:
    mux_scroll_top(app->mux);
    return;
  case KEY_ACTION_SCROLL_BOTTOM:
    mux_scroll_bottom(app->mux);
    return;
  case KEY_ACTION_COPY_MODE:
    if (mux_in_copy_mode(app->mux))
      mux_exit_copy_mode(app->mux);
    else
      mux_enter_copy_mode(app->mux);
    return;
  case KEY_ACTION_COPY_YANK: {
    Pane *ap = mux_active_pane(app->mux);
    if (mux_in_copy_mode(app->mux) || (ap && ap->mouse_sel.active))
      mux_copy_yank(app->mux);
    else
      mux_enter_copy_mode(app->mux);
    return;
  }
  case KEY_ACTION_PASTE:
    mux_paste(app->mux);
    return;
  case KEY_ACTION_RESIZE_LEFT:
    mux_resize_pane(app->mux, MUX_DIR_LEFT);
    return;
  case KEY_ACTION_RESIZE_RIGHT:
    mux_resize_pane(app->mux, MUX_DIR_RIGHT);
    return;
  case KEY_ACTION_RESIZE_UP:
    mux_resize_pane(app->mux, MUX_DIR_UP);
    return;
  case KEY_ACTION_RESIZE_DOWN:
    mux_resize_pane(app->mux, MUX_DIR_DOWN);
    return;
  case KEY_ACTION_TAB_SELECT:
    if (param >= 1)
      mux_select_tab(app->mux, (size_t)(param - 1));
    return;
  case KEY_ACTION_PROMPT_PREV:
    mux_jump_prompt(app->mux, -1);
    return;
  case KEY_ACTION_PROMPT_NEXT:
    mux_jump_prompt(app->mux, 1);
    return;
  case KEY_ACTION_NONE:
    break;
  }

  mux_handle_key(app->mux, ev);
}

static void on_pointer_event(const InputPointerEvent *ev, void *userdata) {
  App *app = userdata;
  if (!app || !app->mux || app->gui_active || !seat_is_active(app->seat))
    return;

  if (app->drm_ready && drm_is_dpms_off(&app->drm)) {
    app_reset_idle_timer(app, true);
    return;
  }
  app_reset_idle_timer(app, false);

  if (app->cfg.mouse_enabled && app->drm_ready) {
    bool vis = (ev->kind != INPUT_PTR_HIDE);
    if (drm_cursor_update(&app->drm, vis, ev->x, ev->y) == -ENOTSUP ||
        !drm_has_hw_cursor(&app->drm)) {
      if (app->renderer)
        render_set_sw_pointer(app->renderer, vis, ev->x, ev->y);
    } else if (app->renderer) {
      render_set_sw_pointer(app->renderer, false, 0, 0);
    }
  }

  mux_handle_pointer(app->mux, ev);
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
  } else if (strcmp(cmd, "--resize-left") == 0) {
    rc = mux_resize_pane(app->mux, MUX_DIR_LEFT);
    if (rc < 0)
      snprintf(err_buf, err_sz, "cannot resize split left");
  } else if (strcmp(cmd, "--resize-right") == 0) {
    rc = mux_resize_pane(app->mux, MUX_DIR_RIGHT);
    if (rc < 0)
      snprintf(err_buf, err_sz, "cannot resize split right");
  } else if (strcmp(cmd, "--resize-up") == 0) {
    rc = mux_resize_pane(app->mux, MUX_DIR_UP);
    if (rc < 0)
      snprintf(err_buf, err_sz, "cannot resize split up");
  } else if (strcmp(cmd, "--resize-down") == 0) {
    rc = mux_resize_pane(app->mux, MUX_DIR_DOWN);
    if (rc < 0)
      snprintf(err_buf, err_sz, "cannot resize split down");
  } else if (strcmp(cmd, "--scroll-up") == 0) {
    Pane *ap = mux_active_pane(app->mux);
    int half = (ap && ap->term_rows > 2) ? (ap->term_rows / 2) : 12;
    rc = mux_scroll_up(app->mux, half);
    if (rc < 0)
      snprintf(err_buf, err_sz, "cannot scroll up");
  } else if (strcmp(cmd, "--scroll-down") == 0) {
    Pane *ap = mux_active_pane(app->mux);
    int half = (ap && ap->term_rows > 2) ? (ap->term_rows / 2) : 12;
    rc = mux_scroll_down(app->mux, half);
    if (rc < 0)
      snprintf(err_buf, err_sz, "cannot scroll down");
  } else if (strcmp(cmd, "--copy-mode") == 0) {
    rc = mux_in_copy_mode(app->mux) ? (mux_exit_copy_mode(app->mux), 0)
                                    : mux_enter_copy_mode(app->mux);
    if (rc < 0)
      snprintf(err_buf, err_sz, "cannot toggle copy mode");
  } else if (strcmp(cmd, "--paste") == 0) {
    rc = mux_paste(app->mux);
    if (rc < 0)
      snprintf(err_buf, err_sz, "cannot paste");
  } else {
    snprintf(err_buf, err_sz, "unknown command '%s'", cmd);
    return -EINVAL;
  }

  return rc;
}

static void on_post_dispatch(void *userdata) {
  App *app = userdata;
  app_try_render(app);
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
  app.drm.seat_dev_id = -1;

  TargetUser tu;
  resolve_target_user(&tu);

  app.runtime_dir_fd = runtime_dir_open(tu.uid, tu.gid, app.runtime_dir_path,
                                        sizeof(app.runtime_dir_path));
  log_init_dirfd(app.runtime_dir_fd, tu.uid, tu.gid);
  config_load_default(&app.cfg, tu.home, tu.uid);
  if (app.cfg.shell[0] != '\0') {
    if (access(app.cfg.shell, X_OK) == 0)
      snprintf(tu.shell, sizeof(tu.shell), "%s", app.cfg.shell);
    else
      LOG_WARN("Configured shell '%s' not executable; keeping '%s'\n",
               app.cfg.shell, tu.shell);
  }
  char datadir[512];
  resolve_datadir(datadir, sizeof(datadir));
  LOG_INFO("opalterm starting (uid=%lu, shell=%s, cwd=%s, si=%s)...\n",
           (unsigned long)tu.uid, tu.shell, app.cfg.working_dir,
           app.cfg.shell_integration);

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

  if (drm_init(&app.drm, app.seat, app.el, on_drm_pflip, &app) < 0)
    goto cleanup;
  app.drm_ready = true;

  if (font_init(&app.font, app.cfg.font_family, app.cfg.font_size,
                app.cfg.line_spacing) < 0)
    goto cleanup;
  app.font_ready = true;

  app.renderer =
      render_create(app.drm.width, app.drm.height, &app.font, &app.cfg);
  if (!app.renderer)
    goto cleanup;

  InputDeviceOps in_ops = {
      .open_dev = seat_open_dev_cb,
      .close_dev = seat_close_dev_cb,
      .userdata = &app,
      .skip_probe = false,
  };
  app.input = input_create(app.el, &in_ops, on_key_event, &app);
  if (!app.input)
    goto cleanup;
  if (app.cfg.mouse_enabled) {
    input_set_pointer_cb(app.input, on_pointer_event, &app);
    input_set_pointer_bounds(app.input, app.drm.width, app.drm.height);
    input_set_natural_scroll(app.input, app.cfg.natural_scrolling);
  }

  app.udev_mon =
      udev_mon_create(app.el, seat_name(app.seat), on_udev_input_add,
                      on_udev_input_remove, &app);
  if (!app.udev_mon)
    goto cleanup;
  udev_mon_set_drm_cb(app.udev_mon, on_udev_drm_change);
  udev_mon_scan_inputs(app.udev_mon);

  app.resume_timer = eloop_add_timer(app.el, 0, 0, on_resume_timer, &app);
  if (!app.resume_timer)
    goto cleanup;

  uint64_t dpms_ms = (uint64_t)app.cfg.dpms_timeout_sec * 1000U;
  app.dpms_timer = eloop_add_timer(app.el, dpms_ms, 0, on_dpms_timer, &app);
  if (!app.dpms_timer)
    goto cleanup;

  app.cursor_blink_on = true;
  uint64_t blink_ms =
      app.cfg.cursor_blink ? (uint64_t)app.cfg.cursor_blink_ms : 0U;
  app.cursor_blink_timer = eloop_add_timer(app.el, blink_ms, blink_ms,
                                           on_cursor_blink_timer, &app);
  if (!app.cursor_blink_timer)
    goto cleanup;

  app.anim_timer = eloop_add_timer(app.el, 0, 0, on_anim_timer, &app);
  if (!app.anim_timer)
    goto cleanup;

  PtySpawnOpts spawn_opts = {
      .uid = tu.uid,
      .gid = tu.gid,
      .user = tu.user,
      .home = tu.home,
      .shell = tu.shell,
      .cwd = NULL,
      .shell_integration = app.cfg.shell_integration,
      .datadir = datadir[0] ? datadir : NULL,
      .ipc_sock_path = ipc_server_socket_path(app.ipc),
      .argv = NULL,
  };

  app.mux = mux_create(app.el, &app.cfg, app.drm.width, app.drm.height,
                       app.font.cell_w, app.font.cell_h, &spawn_opts,
                       on_mux_empty, &app);
  if (!app.mux)
    goto cleanup;

  eloop_set_post_cb(app.el, on_post_dispatch, &app);

  if (seat_is_active(app.seat))
    app_try_render(&app);

  LOG_INFO("Interactive (rootless libseat + evdev/xkb). Entering epoll loop.\n");
  if (eloop_run(app.el) == 0)
    exit_code = EXIT_SUCCESS;

cleanup:
  if (app.mux) {
    mux_destroy(app.mux);
    app.mux = NULL;
  }
  if (app.anim_timer) {
    eloop_del_timer(app.el, app.anim_timer);
    app.anim_timer = NULL;
  }
  if (app.cursor_blink_timer) {
    eloop_del_timer(app.el, app.cursor_blink_timer);
    app.cursor_blink_timer = NULL;
  }
  if (app.dpms_timer) {
    eloop_del_timer(app.el, app.dpms_timer);
    app.dpms_timer = NULL;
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
  if (app.renderer) {
    render_destroy(app.renderer);
    app.renderer = NULL;
  }
  if (app.font_ready)
    font_destroy(&app.font);
  font_shutdown_global();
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
