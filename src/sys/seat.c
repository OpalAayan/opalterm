#include "sys/seat.h"

#include "core/log.h"

#include <errno.h>
#include <fcntl.h>
#include <libseat.h>
#include <linux/kd.h>
#include <linux/major.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <termios.h>
#include <unistd.h>

struct Seat {
  Eloop *el;
  struct libseat *libseat;
  EloopSource *seat_src;

  int tty_fd;
  int tty_num;
  bool kd_saved;
  long orig_kd_mode;
  bool kb_saved;
  int orig_kb_mode;

  bool seat_enabled;
  bool gui_suspended;
  bool active;
  char name[64];

  seat_state_cb on_enable;
  seat_state_cb on_disable;
  void *userdata;
};

static void libseat_log_cb(enum libseat_log_level level, const char *fmt,
                           va_list args) {
  char buf[512];
  vsnprintf(buf, sizeof(buf), fmt, args);
  const char *lvl = "INFO";
  if (level == LIBSEAT_LOG_LEVEL_ERROR)
    lvl = "ERR";
  else if (level == LIBSEAT_LOG_LEVEL_DEBUG)
    return;
  log_msg(lvl, "libseat: %s\n", buf);
}

static void seat_tty_open(Seat *s) {
  s->tty_fd = -1;
  s->tty_num = -1;

  char path[64] = "/dev/tty";
  int probe_fds[2] = {STDIN_FILENO, STDERR_FILENO};
  for (size_t i = 0; i < 2; i++) {
    struct stat st;
    if (fstat(probe_fds[i], &st) == 0 && S_ISCHR(st.st_mode) &&
        major(st.st_rdev) == TTY_MAJOR && minor(st.st_rdev) > 0) {
      s->tty_num = (int)minor(st.st_rdev);
      snprintf(path, sizeof(path), "/dev/tty%d", s->tty_num);
      break;
    }
  }

  s->tty_fd = open(path, O_RDWR | O_NOCTTY | O_CLOEXEC);
  if (s->tty_fd < 0) {
    LOG_WARN("Cannot open VT %s (%s); KD_GRAPHICS/K_OFF skipped.\n", path,
             strerror(errno));
    return;
  }

  long kd = 0;
  if (ioctl(s->tty_fd, KDGETMODE, &kd) == 0) {
    s->orig_kd_mode = kd;
    s->kd_saved = true;
  }

  int kb = 0;
  if (ioctl(s->tty_fd, KDGKBMODE, &kb) == 0) {
    if (kb == K_OFF)
      kb = K_UNICODE;
    s->orig_kb_mode = kb;
    s->kb_saved = true;
  }

  LOG_INFO("Opened VT %s (tty_fd=%d).\n", path, s->tty_fd);
}

static void seat_tty_activate(Seat *s) {
  if (s->tty_fd < 0)
    return;
  if (ioctl(s->tty_fd, KDSETMODE, KD_GRAPHICS) < 0)
    LOG_WARN("KDSETMODE(KD_GRAPHICS) failed: %s\n", strerror(errno));
  if (ioctl(s->tty_fd, KDSKBMODE, K_OFF) < 0)
    LOG_WARN("KDSKBMODE(K_OFF) failed: %s\n", strerror(errno));
  tcflush(s->tty_fd, TCIFLUSH);
}

static void seat_tty_deactivate(Seat *s) {
  if (s->tty_fd < 0)
    return;
  if (s->kb_saved) {
    if (ioctl(s->tty_fd, KDSKBMODE, s->orig_kb_mode) < 0)
      LOG_WARN("Restore KDSKBMODE failed: %s\n", strerror(errno));
  }
  if (s->kd_saved) {
    if (ioctl(s->tty_fd, KDSETMODE, s->orig_kd_mode) < 0)
      LOG_WARN("Restore KDSETMODE failed: %s\n", strerror(errno));
  } else {
    ioctl(s->tty_fd, KDSETMODE, KD_TEXT);
  }
}

static void on_libseat_enable(struct libseat *libseat, void *userdata) {
  (void)libseat;
  Seat *s = userdata;
  s->seat_enabled = true;
  if (s->gui_suspended)
    return;

  seat_tty_activate(s);
  s->active = true;
  if (s->on_enable)
    s->on_enable(s->userdata);
  LOG_INFO("Seat enabled (%s).\n", s->name);
}

static void on_libseat_disable(struct libseat *libseat, void *userdata) {
  Seat *s = userdata;
  s->seat_enabled = false;
  s->active = false;

  if (s->on_disable)
    s->on_disable(s->userdata);

  seat_tty_deactivate(s);

  if (libseat_disable_seat(libseat) < 0)
    LOG_WARN("libseat_disable_seat failed: %s\n", strerror(errno));
  LOG_INFO("Seat disabled (%s).\n", s->name);
}

static const struct libseat_seat_listener g_seat_listener = {
    .enable_seat = on_libseat_enable,
    .disable_seat = on_libseat_disable,
};

static void on_seat_fd(int fd, uint32_t events, void *userdata) {
  (void)fd;
  Seat *s = userdata;
  if (events & (EPOLLHUP | EPOLLERR)) {
    if (!(events & EPOLLIN)) {
      LOG_WARN("libseat fd hangup/error.\n");
      if (s->seat_src) {
        eloop_del_fd(s->el, s->seat_src);
        s->seat_src = NULL;
      }
      return;
    }
  }
  if (s->libseat && libseat_dispatch(s->libseat, 0) < 0)
    LOG_WARN("libseat_dispatch failed: %s\n", strerror(errno));
}

static int seat_open_libseat(Seat *s) {
  s->libseat = libseat_open_seat(&g_seat_listener, s);
  if (!s->libseat)
    return (errno != 0) ? -errno : -EACCES;

  const char *sname = libseat_seat_name(s->libseat);
  snprintf(s->name, sizeof(s->name), "%s",
           (sname && sname[0]) ? sname : "seat0");

  int sfd = libseat_get_fd(s->libseat);
  if (sfd < 0) {
    int err = (errno != 0) ? -errno : -EINVAL;
    libseat_close_seat(s->libseat);
    s->libseat = NULL;
    return err;
  }

  s->seat_src = eloop_add_fd(s->el, sfd, EPOLLIN, on_seat_fd, s);
  if (!s->seat_src) {
    libseat_close_seat(s->libseat);
    s->libseat = NULL;
    return -ENOMEM;
  }

  return 0;
}

Seat *seat_create(Eloop *el, seat_state_cb on_enable, seat_state_cb on_disable,
                  void *userdata) {
  if (!el)
    return NULL;

  Seat *s = calloc(1, sizeof(*s));
  if (!s)
    return NULL;

  s->el = el;
  s->tty_fd = -1;
  s->on_enable = on_enable;
  s->on_disable = on_disable;
  s->userdata = userdata;
  snprintf(s->name, sizeof(s->name), "seat0");

  libseat_set_log_handler(libseat_log_cb);
  libseat_set_log_level(LIBSEAT_LOG_LEVEL_INFO);

  seat_tty_open(s);

  int rc = seat_open_libseat(s);
  if (rc < 0) {
    LOG_FATAL("libseat_open_seat failed: %s\n", strerror(-rc));
    seat_destroy(s);
    return NULL;
  }

  for (int i = 0; i < 5 && !s->seat_enabled; i++) {
    if (libseat_dispatch(s->libseat, 50) < 0)
      break;
  }

  return s;
}

void seat_destroy(Seat *s) {
  if (!s)
    return;

  if (s->seat_src) {
    eloop_del_fd(s->el, s->seat_src);
    s->seat_src = NULL;
  }
  if (s->libseat) {
    libseat_close_seat(s->libseat);
    s->libseat = NULL;
  }
  seat_tty_deactivate(s);
  if (s->tty_fd >= 0) {
    close(s->tty_fd);
    s->tty_fd = -1;
  }
  free(s);
}

int seat_open_device(Seat *seat, const char *path, int *out_dev_id) {
  if (!seat || !seat->libseat || !path || !out_dev_id)
    return -EINVAL;

  for (int attempt = 0; attempt < 5; attempt++) {
    int fd = -1;
    int dev_id = libseat_open_device(seat->libseat, path, &fd);
    if (dev_id >= 0 && fd >= 0) {
      fcntl(fd, F_SETFD, FD_CLOEXEC);
      *out_dev_id = dev_id;
      return fd;
    }
    int err = errno;
    if (err != EBUSY && err != EACCES && err != ENODEV)
      return (err != 0) ? -err : -EIO;
    usleep(20000);
  }
  return (errno != 0) ? -errno : -EBUSY;
}

void seat_close_device(Seat *seat, int fd, int dev_id) {
  if (seat && seat->libseat && dev_id >= 0)
    libseat_close_device(seat->libseat, dev_id);
  if (fd >= 0)
    close(fd);
}

int seat_switch_vt(Seat *seat, int vt_num) {
  if (!seat || !seat->libseat || vt_num <= 0)
    return -EINVAL;
  if (libseat_switch_session(seat->libseat, vt_num) < 0)
    return (errno != 0) ? -errno : -EIO;
  return 0;
}

void seat_suspend_for_gui(Seat *seat) {
  if (!seat)
    return;
  seat->gui_suspended = true;
  seat->active = false;
  seat->seat_enabled = false;
  seat_tty_deactivate(seat);
  if (seat->seat_src) {
    eloop_del_fd(seat->el, seat->seat_src);
    seat->seat_src = NULL;
  }
  if (seat->libseat) {
    libseat_close_seat(seat->libseat);
    seat->libseat = NULL;
  }
  LOG_INFO("Seat suspended for GUI handoff.\n");
}

int seat_try_resume_from_gui(Seat *seat) {
  if (!seat)
    return -EINVAL;

  if (!seat->libseat) {
    int rc = seat_open_libseat(seat);
    if (rc < 0)
      return rc;
  }

  if (libseat_dispatch(seat->libseat, 0) < 0)
    return (errno != 0) ? -errno : -EIO;

  if (!seat->seat_enabled)
    return -EAGAIN;

  seat->gui_suspended = false;
  seat->active = true;
  seat_tty_activate(seat);
  LOG_INFO("Seat resumed from GUI handoff.\n");
  return 0;
}

bool seat_is_gui_suspended(const Seat *seat) {
  return seat ? seat->gui_suspended : false;
}

bool seat_is_active(const Seat *seat) { return seat ? seat->active : false; }

const char *seat_name(const Seat *seat) {
  return (seat && seat->name[0]) ? seat->name : "seat0";
}
