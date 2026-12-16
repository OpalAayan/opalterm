#include "input/input.h"

#include "core/log.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-compose.h>

#define NLONGS(n) (((n) + LONG_BIT - 1) / LONG_BIT)

typedef struct InputDev {
  char *path;
  int fd;
  int dev_id;
  EloopSource *src;
  Input *in;
  struct InputDev *next;
} InputDev;

struct Input {
  Eloop *el;
  InputDeviceOps ops;
  input_key_cb on_key;
  void *cb_userdata;

  struct xkb_context *xkb_ctx;
  struct xkb_keymap *xkb_keymap;
  struct xkb_state *xkb_state;
  struct xkb_compose_table *compose_table;
  struct xkb_compose_state *compose_state;

  EloopTimer *repeat_timer;
  bool repeating;
  InputKeyEvent repeat_ev;
  uint64_t repeat_delay_ms;
  uint64_t repeat_rate_ms;

  bool awake;
  InputDev *devs;
};

static inline bool test_bit(const unsigned long *bits, unsigned int bit) {
  return (bits[bit / LONG_BIT] & (1UL << (bit % LONG_BIT))) != 0;
}

static bool probe_has_keys(int fd) {
  unsigned long evbits[NLONGS(EV_CNT)] = {0};
  unsigned long keybits[NLONGS(KEY_CNT)] = {0};

  if (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0)
    return false;
  if (!test_bit(evbits, EV_KEY))
    return false;
  if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) < 0)
    return false;

  for (unsigned int code = KEY_RESERVED; code <= KEY_MIN_INTERESTING; code++) {
    if (test_bit(keybits, code))
      return true;
  }
  return false;
}

static uint32_t query_xkb_mods(struct xkb_state *state) {
  uint32_t mods = 0;
  if (xkb_state_mod_name_is_active(state, XKB_MOD_NAME_SHIFT,
                                   XKB_STATE_MODS_EFFECTIVE) > 0)
    mods |= INPUT_MOD_SHIFT;
  if (xkb_state_mod_name_is_active(state, XKB_MOD_NAME_CTRL,
                                   XKB_STATE_MODS_EFFECTIVE) > 0)
    mods |= INPUT_MOD_CTRL;
  if (xkb_state_mod_name_is_active(state, XKB_MOD_NAME_ALT,
                                   XKB_STATE_MODS_EFFECTIVE) > 0)
    mods |= INPUT_MOD_ALT;
  if (xkb_state_mod_name_is_active(state, XKB_MOD_NAME_LOGO,
                                   XKB_STATE_MODS_EFFECTIVE) > 0)
    mods |= INPUT_MOD_LOGO;
  if (xkb_state_mod_name_is_active(state, XKB_MOD_NAME_CAPS,
                                   XKB_STATE_MODS_EFFECTIVE) > 0)
    mods |= INPUT_MOD_LOCK;
  return mods;
}

static const char *find_locale(void) {
  const char *loc = getenv("LC_ALL");
  if (!loc || !loc[0])
    loc = getenv("LC_CTYPE");
  if (!loc || !loc[0])
    loc = getenv("LANG");
  if (!loc || !loc[0])
    loc = "C";
  return loc;
}

static int init_xkb(Input *in) {
  in->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  if (!in->xkb_ctx)
    return -ENOMEM;

  struct xkb_rule_names rmlvo = {
      .rules = "evdev",
      .model = getenv("XKB_DEFAULT_MODEL"),
      .layout = getenv("XKB_DEFAULT_LAYOUT"),
      .variant = getenv("XKB_DEFAULT_VARIANT"),
      .options = getenv("XKB_DEFAULT_OPTIONS"),
  };

  in->xkb_keymap = xkb_keymap_new_from_names(in->xkb_ctx, &rmlvo,
                                             XKB_KEYMAP_COMPILE_NO_FLAGS);
  if (!in->xkb_keymap) {
    struct xkb_rule_names fallback = {.rules = "evdev", .layout = "us"};
    in->xkb_keymap = xkb_keymap_new_from_names(in->xkb_ctx, &fallback,
                                               XKB_KEYMAP_COMPILE_NO_FLAGS);
  }
  if (!in->xkb_keymap) {
    LOG_FATAL("xkb_keymap_new_from_names failed.\n");
    return -EFAULT;
  }

  in->xkb_state = xkb_state_new(in->xkb_keymap);
  if (!in->xkb_state)
    return -ENOMEM;

  in->compose_table = xkb_compose_table_new_from_locale(
      in->xkb_ctx, find_locale(), XKB_COMPOSE_COMPILE_NO_FLAGS);
  if (in->compose_table) {
    in->compose_state =
        xkb_compose_state_new(in->compose_table, XKB_COMPOSE_STATE_NO_FLAGS);
  }

  return 0;
}

static void dev_close_fd(InputDev *dev) {
  Input *in = dev->in;
  if (dev->src) {
    eloop_del_fd(in->el, dev->src);
    dev->src = NULL;
  }
  if (dev->fd >= 0) {
    if (in->ops.close_dev)
      in->ops.close_dev(dev->fd, dev->dev_id, in->ops.userdata);
    else
      close(dev->fd);
    dev->fd = -1;
    dev->dev_id = -1;
  }
}

static void on_repeat_timer(EloopTimer *timer, uint64_t exp, void *userdata) {
  (void)timer;
  (void)exp;
  Input *in = userdata;
  if (!in->awake || !in->repeating || !in->on_key)
    return;
  in->on_key(&in->repeat_ev, in->cb_userdata);
}

static void process_key_event(Input *in, uint16_t code, int32_t value) {
  /* Never feed kernel EV_KEY repeat (value == 2) to xkb_state */
  if (value == 2)
    return;

  xkb_keycode_t kc = (xkb_keycode_t)(code + 8U);
  xkb_keysym_t sym = xkb_state_key_get_one_sym(in->xkb_state, kc);
  uint32_t mods = query_xkb_mods(in->xkb_state);

  bool emit = (value == 1);
  if (emit && in->compose_state && sym != XKB_KEY_NoSymbol) {
    xkb_compose_state_feed(in->compose_state, sym);
    enum xkb_compose_status st = xkb_compose_state_get_status(in->compose_state);
    if (st == XKB_COMPOSE_COMPOSING) {
      emit = false;
    } else if (st == XKB_COMPOSE_CANCELLED) {
      xkb_compose_state_reset(in->compose_state);
      emit = false;
    } else if (st == XKB_COMPOSE_COMPOSED) {
      xkb_keysym_t composed = xkb_compose_state_get_one_sym(in->compose_state);
      xkb_compose_state_reset(in->compose_state);
      if (composed == XKB_KEY_NoSymbol)
        emit = false;
      else
        sym = composed;
    }
  }

  xkb_state_update_key(in->xkb_state, kc, value ? XKB_KEY_DOWN : XKB_KEY_UP);

  if (value == 0) {
    if (in->repeating && in->repeat_ev.keycode == kc) {
      in->repeating = false;
      eloop_timer_update(in->repeat_timer, 0, 0);
    }
    return;
  }

  if (!emit)
    return;

  InputKeyEvent kev = {
      .keycode = kc,
      .keysym = sym,
      .codepoint = xkb_keysym_to_utf32(sym),
      .mods = mods,
  };

  if (in->on_key)
    in->on_key(&kev, in->cb_userdata);

  if (in->awake && xkb_keymap_key_repeats(in->xkb_keymap, kc)) {
    in->repeat_ev = kev;
    in->repeating = true;
    eloop_timer_update(in->repeat_timer, in->repeat_delay_ms,
                       in->repeat_rate_ms);
  }
}

static void on_dev_readable(int fd, uint32_t events, void *userdata) {
  InputDev *dev = userdata;
  Input *in = dev->in;

  if (events & EPOLLIN) {
    struct input_event ev[16];
    for (;;) {
      ssize_t n = read(fd, ev, sizeof(ev));
      if (n > 0) {
        size_t count = (size_t)n / sizeof(ev[0]);
        for (size_t i = 0; i < count; i++) {
          if (!in->awake || dev->fd < 0)
            return;
          if (ev[i].type == EV_KEY)
            process_key_event(in, ev[i].code, ev[i].value);
        }
        continue;
      }
      if (n == 0) {
        dev_close_fd(dev);
        return;
      }
      if (errno == EINTR)
        continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        break;
      dev_close_fd(dev);
      return;
    }
  }

  if (events & (EPOLLHUP | EPOLLERR))
    dev_close_fd(dev);
}

static int dev_open_fd(InputDev *dev) {
  Input *in = dev->in;
  if (dev->fd >= 0)
    return 0;

  int dev_id = -1;
  int fd = -1;
  if (in->ops.open_dev) {
    fd = in->ops.open_dev(dev->path, &dev_id, in->ops.userdata);
  } else {
    fd = open(dev->path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
      fd = -errno;
  }

  if (fd < 0)
    return fd;

  int flags = fcntl(fd, F_GETFL);
  if (flags >= 0)
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  fcntl(fd, F_SETFD, FD_CLOEXEC);

  if (!in->ops.skip_probe && !probe_has_keys(fd)) {
    if (in->ops.close_dev)
      in->ops.close_dev(fd, dev_id, in->ops.userdata);
    else
      close(fd);
    return -ENOTSUP;
  }

  dev->fd = fd;
  dev->dev_id = dev_id;
  dev->src = eloop_add_fd(in->el, fd, EPOLLIN, on_dev_readable, dev);
  if (!dev->src) {
    dev_close_fd(dev);
    return -ENOMEM;
  }

  return 0;
}

static InputDev *find_dev(Input *in, const char *path) {
  for (InputDev *d = in->devs; d; d = d->next) {
    if (strcmp(d->path, path) == 0)
      return d;
  }
  return NULL;
}

Input *input_create(Eloop *el, const InputDeviceOps *ops, input_key_cb on_key,
                    void *userdata) {
  if (!el)
    return NULL;

  Input *in = calloc(1, sizeof(*in));
  if (!in)
    return NULL;

  in->el = el;
  if (ops)
    in->ops = *ops;
  in->on_key = on_key;
  in->cb_userdata = userdata;
  in->repeat_delay_ms = 300;
  in->repeat_rate_ms = 30;
  in->awake = true;

  if (init_xkb(in) < 0) {
    input_destroy(in);
    return NULL;
  }

  in->repeat_timer = eloop_add_timer(el, 0, 0, on_repeat_timer, in);
  if (!in->repeat_timer) {
    input_destroy(in);
    return NULL;
  }

  return in;
}

void input_destroy(Input *in) {
  if (!in)
    return;

  while (in->devs) {
    InputDev *d = in->devs;
    in->devs = d->next;
    dev_close_fd(d);
    free(d->path);
    free(d);
  }

  if (in->repeat_timer) {
    eloop_del_timer(in->el, in->repeat_timer);
    in->repeat_timer = NULL;
  }
  if (in->compose_state)
    xkb_compose_state_unref(in->compose_state);
  if (in->compose_table)
    xkb_compose_table_unref(in->compose_table);
  if (in->xkb_state)
    xkb_state_unref(in->xkb_state);
  if (in->xkb_keymap)
    xkb_keymap_unref(in->xkb_keymap);
  if (in->xkb_ctx)
    xkb_context_unref(in->xkb_ctx);
  free(in);
}

int input_add_device(Input *in, const char *path) {
  if (!in || !path || !path[0])
    return -EINVAL;
  if (find_dev(in, path))
    return 0;

  InputDev *dev = calloc(1, sizeof(*dev));
  if (!dev)
    return -ENOMEM;

  dev->path = strdup(path);
  if (!dev->path) {
    free(dev);
    return -ENOMEM;
  }
  dev->fd = -1;
  dev->dev_id = -1;
  dev->in = in;

  if (in->awake) {
    int rc = dev_open_fd(dev);
    if (rc < 0) {
      free(dev->path);
      free(dev);
      return rc;
    }
  }

  dev->next = in->devs;
  in->devs = dev;
  LOG_INFO("Input keyboard registered: %s\n", path);
  return 0;
}

void input_remove_device(Input *in, const char *path) {
  if (!in || !path)
    return;

  InputDev **pp = &in->devs;
  while (*pp) {
    InputDev *d = *pp;
    if (strcmp(d->path, path) == 0) {
      *pp = d->next;
      dev_close_fd(d);
      free(d->path);
      free(d);
      LOG_INFO("Input device removed: %s\n", path);
      return;
    }
    pp = &(*pp)->next;
  }
}

void input_sleep(Input *in) {
  if (!in)
    return;

  in->awake = false;
  in->repeating = false;
  eloop_timer_update(in->repeat_timer, 0, 0);

  for (InputDev *d = in->devs; d; d = d->next)
    dev_close_fd(d);

  if (in->xkb_state && in->xkb_keymap) {
    xkb_state_unref(in->xkb_state);
    in->xkb_state = xkb_state_new(in->xkb_keymap);
  }
  if (in->compose_state)
    xkb_compose_state_reset(in->compose_state);
}

void input_wake(Input *in) {
  if (!in)
    return;

  in->awake = true;
  InputDev **pp = &in->devs;
  while (*pp) {
    InputDev *d = *pp;
    int rc = dev_open_fd(d);
    if (rc == -ENOENT || rc == -ENOTSUP) {
      *pp = d->next;
      free(d->path);
      free(d);
      continue;
    }
    pp = &(*pp)->next;
  }
}

void input_set_repeat(Input *in, uint64_t delay_ms, uint64_t rate_ms) {
  if (!in)
    return;
  in->repeat_delay_ms = delay_ms;
  in->repeat_rate_ms = rate_ms;
}
