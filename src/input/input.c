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
#include <time.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-compose.h>

#define NLONGS(n) (((n) + LONG_BIT - 1) / LONG_BIT)
#define PTR_HIDE_DELAY_MS 15000U
#define PTR_DBLCLICK_MS 400U
#define PTR_DBLCLICK_PX 5

typedef struct InputDev {
  char *path;
  int fd;
  int dev_id;
  EloopSource *src;
  Input *in;

  bool has_kbd;
  bool has_rel;
  bool has_abs;
  bool is_touchpad;
  bool has_wheel_hi_res;

  int32_t abs_min_x;
  int32_t abs_max_x;
  int32_t abs_min_y;
  int32_t abs_max_y;

  bool touch_down;
  bool touch_has_prev;
  int32_t touch_prev_x;
  int32_t touch_prev_y;

  int32_t pending_dx;
  int32_t pending_dy;
  bool pending_abs_x_valid;
  bool pending_abs_y_valid;
  int32_t pending_abs_x;
  int32_t pending_abs_y;
  int32_t pending_wheel;
  int32_t pending_wheel_hi;
  bool saw_hi_res;
  int32_t wheel_hi_accum;

  struct InputDev *next;
} InputDev;

struct Input {
  Eloop *el;
  InputDeviceOps ops;
  input_key_cb on_key;
  void *cb_userdata;

  input_pointer_cb on_ptr;
  void *ptr_userdata;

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

  EloopTimer *ptr_hide_timer;
  uint32_t ptr_w;
  uint32_t ptr_h;
  int ptr_x;
  int ptr_y;
  bool ptr_visible;
  bool natural_scroll;
  uint32_t buttons_mask;
  uint64_t last_left_press_ms;
  int last_click_x;
  int last_click_y;
  int last_click_count;

  bool awake;
  InputDev *devs;
};

static inline bool test_bit(const unsigned long *bits, unsigned int bit) {
  return (bits[bit / LONG_BIT] & (1UL << (bit % LONG_BIT))) != 0;
}

static uint64_t monotonic_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    return 0;
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static bool probe_device(int fd, InputDev *dev) {
  unsigned long evbits[NLONGS(EV_CNT)] = {0};
  unsigned long keybits[NLONGS(KEY_CNT)] = {0};
  unsigned long relbits[NLONGS(REL_CNT)] = {0};
  unsigned long absbits[NLONGS(ABS_CNT)] = {0};

  dev->has_kbd = false;
  dev->has_rel = false;
  dev->has_abs = false;
  dev->is_touchpad = false;
  dev->has_wheel_hi_res = false;

  if (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0)
    return false;

  bool has_key_ev = test_bit(evbits, EV_KEY) &&
                    ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) >= 0;
  if (has_key_ev) {
    for (unsigned int code = KEY_ESC; code <= KEY_MIN_INTERESTING; code++) {
      if (test_bit(keybits, code)) {
        dev->has_kbd = true;
        break;
      }
    }
    if (test_bit(keybits, BTN_LEFT) || test_bit(keybits, BTN_RIGHT) ||
        test_bit(keybits, BTN_MIDDLE)) {
      dev->has_rel = true;
    }
    if (test_bit(keybits, BTN_TOOL_FINGER))
      dev->is_touchpad = true;
  }

  if (test_bit(evbits, EV_REL) &&
      ioctl(fd, EVIOCGBIT(EV_REL, sizeof(relbits)), relbits) >= 0) {
    if (test_bit(relbits, REL_X) || test_bit(relbits, REL_Y) ||
        test_bit(relbits, REL_WHEEL) || test_bit(relbits, REL_WHEEL_HI_RES)) {
      dev->has_rel = true;
    }
    dev->has_wheel_hi_res = test_bit(relbits, REL_WHEEL_HI_RES);
  }

  if (test_bit(evbits, EV_ABS) &&
      ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits) >= 0) {
    if (test_bit(absbits, ABS_X) && test_bit(absbits, ABS_Y)) {
      struct input_absinfo ax;
      struct input_absinfo ay;
      if (ioctl(fd, EVIOCGABS(ABS_X), &ax) >= 0 &&
          ioctl(fd, EVIOCGABS(ABS_Y), &ay) >= 0 && ax.maximum > ax.minimum &&
          ay.maximum > ay.minimum) {
        dev->has_abs = true;
        dev->abs_min_x = ax.minimum;
        dev->abs_max_x = ax.maximum;
        dev->abs_min_y = ay.minimum;
        dev->abs_max_y = ay.maximum;
      }
    }
  }

  return dev->has_kbd || dev->has_rel || dev->has_abs;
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

static void emit_pointer_event(Input *in, const InputPointerEvent *ev) {
  if (!in->awake)
    return;
  if (ev->kind != INPUT_PTR_HIDE) {
    in->ptr_visible = true;
    if (in->ptr_hide_timer)
      eloop_timer_update(in->ptr_hide_timer, PTR_HIDE_DELAY_MS, 0);
  }
  if (in->on_ptr)
    in->on_ptr(ev, in->ptr_userdata);
}

static void on_ptr_hide_timer(EloopTimer *timer, uint64_t exp, void *userdata) {
  (void)timer;
  (void)exp;
  input_hide_pointer((Input *)userdata);
}

static void clamp_pointer(Input *in) {
  int max_x = (in->ptr_w > 0) ? (int)(in->ptr_w - 1U) : 0;
  int max_y = (in->ptr_h > 0) ? (int)(in->ptr_h - 1U) : 0;
  if (in->ptr_x < 0)
    in->ptr_x = 0;
  else if (in->ptr_x > max_x)
    in->ptr_x = max_x;
  if (in->ptr_y < 0)
    in->ptr_y = 0;
  else if (in->ptr_y > max_y)
    in->ptr_y = max_y;
}

static int map_abs_coord(int32_t val, int32_t min_v, int32_t max_v,
                         uint32_t extent) {
  if (max_v <= min_v || extent <= 1U)
    return 0;
  if (val <= min_v)
    return 0;
  if (val >= max_v)
    return (int)(extent - 1U);
  int64_t num = (int64_t)(val - min_v) * (int64_t)(extent - 1U);
  int64_t den = (int64_t)(max_v - min_v);
  return (int)(num / den);
}

static void flush_pointer_frame(Input *in, InputDev *dev) {
  bool moved = false;
  int old_x = in->ptr_x;
  int old_y = in->ptr_y;

  if (dev->pending_dx != 0 || dev->pending_dy != 0) {
    in->ptr_x += dev->pending_dx;
    in->ptr_y += dev->pending_dy;
    dev->pending_dx = 0;
    dev->pending_dy = 0;
    moved = true;
  }

  if (dev->has_abs && (dev->pending_abs_x_valid || dev->pending_abs_y_valid)) {
    if (dev->is_touchpad) {
      if (dev->touch_down) {
        int32_t cur_x =
            dev->pending_abs_x_valid ? dev->pending_abs_x : dev->touch_prev_x;
        int32_t cur_y =
            dev->pending_abs_y_valid ? dev->pending_abs_y : dev->touch_prev_y;
        if (dev->touch_has_prev) {
          int64_t span_x = (int64_t)(dev->abs_max_x - dev->abs_min_x);
          int64_t span_y = (int64_t)(dev->abs_max_y - dev->abs_min_y);
          if (span_x > 0)
            in->ptr_x +=
                (int)(((int64_t)(cur_x - dev->touch_prev_x) * (int64_t)in->ptr_w) /
                      span_x);
          if (span_y > 0)
            in->ptr_y +=
                (int)(((int64_t)(cur_y - dev->touch_prev_y) * (int64_t)in->ptr_h) /
                      span_y);
          moved = true;
        }
        dev->touch_prev_x = cur_x;
        dev->touch_prev_y = cur_y;
        dev->touch_has_prev = true;
      }
    } else {
      if (dev->pending_abs_x_valid) {
        in->ptr_x = map_abs_coord(dev->pending_abs_x, dev->abs_min_x,
                                  dev->abs_max_x, in->ptr_w);
        moved = true;
      }
      if (dev->pending_abs_y_valid) {
        in->ptr_y = map_abs_coord(dev->pending_abs_y, dev->abs_min_y,
                                  dev->abs_max_y, in->ptr_h);
        moved = true;
      }
    }
    dev->pending_abs_x_valid = false;
    dev->pending_abs_y_valid = false;
  }

  if (moved) {
    clamp_pointer(in);
    if (in->ptr_x != old_x || in->ptr_y != old_y || !in->ptr_visible) {
      InputPointerEvent pev = {
          .kind = INPUT_PTR_MOVE,
          .x = in->ptr_x,
          .y = in->ptr_y,
          .mods = query_xkb_mods(in->xkb_state),
          .buttons_mask = in->buttons_mask,
      };
      emit_pointer_event(in, &pev);
    }
  }

  int steps = 0;
  if (dev->pending_wheel_hi != 0) {
    dev->has_wheel_hi_res = true;
    dev->wheel_hi_accum += dev->pending_wheel_hi;
    dev->pending_wheel_hi = 0;
    steps = dev->wheel_hi_accum / 120;
    dev->wheel_hi_accum %= 120;
  } else if (dev->pending_wheel != 0 && !dev->has_wheel_hi_res &&
             !dev->saw_hi_res) {
    steps = dev->pending_wheel;
  }
  dev->pending_wheel = 0;
  dev->saw_hi_res = false;

  if (steps != 0) {
    if (in->natural_scroll)
      steps = -steps;
    InputPointerEvent wev = {
        .kind = INPUT_PTR_WHEEL,
        .x = in->ptr_x,
        .y = in->ptr_y,
        .wheel_steps = steps,
        .mods = query_xkb_mods(in->xkb_state),
        .buttons_mask = in->buttons_mask,
    };
    emit_pointer_event(in, &wev);
  }
}

static int map_ptr_button(uint16_t code) {
  switch (code) {
  case BTN_LEFT:
    return INPUT_PTR_BTN_LEFT;
  case BTN_MIDDLE:
    return INPUT_PTR_BTN_MIDDLE;
  case BTN_RIGHT:
    return INPUT_PTR_BTN_RIGHT;
  default:
    return 0;
  }
}

static void process_button_event(Input *in, InputDev *dev, uint16_t code,
                                 int32_t value) {
  if (value == 2)
    return;

  if (code == BTN_TOUCH && dev->is_touchpad) {
    dev->touch_down = (value != 0);
    if (!dev->touch_down)
      dev->touch_has_prev = false;
    return;
  }

  int btn = map_ptr_button(code);
  if (btn == 0)
    return;

  /* Flush any preceding REL/ABS coordinates in the same frame first. */
  flush_pointer_frame(in, dev);

  bool pressed = (value != 0);
  if (pressed)
    in->buttons_mask |= (1U << (unsigned)btn);
  else
    in->buttons_mask &= ~(1U << (unsigned)btn);

  int click_count = 1;
  if (pressed && btn == INPUT_PTR_BTN_LEFT) {
    uint64_t now = monotonic_ms();
    int dx = abs(in->ptr_x - in->last_click_x);
    int dy = abs(in->ptr_y - in->last_click_y);
    if (in->last_left_press_ms > 0 &&
        now - in->last_left_press_ms <= PTR_DBLCLICK_MS &&
        dx <= PTR_DBLCLICK_PX && dy <= PTR_DBLCLICK_PX &&
        in->last_click_count == 1) {
      click_count = 2;
    }
    in->last_left_press_ms = now;
    in->last_click_x = in->ptr_x;
    in->last_click_y = in->ptr_y;
    in->last_click_count = click_count;
  }

  InputPointerEvent pev = {
      .kind = INPUT_PTR_BUTTON,
      .x = in->ptr_x,
      .y = in->ptr_y,
      .button = btn,
      .pressed = pressed,
      .click_count = click_count,
      .mods = query_xkb_mods(in->xkb_state),
      .buttons_mask = in->buttons_mask,
  };
  emit_pointer_event(in, &pev);
}

static void on_repeat_timer(EloopTimer *timer, uint64_t exp, void *userdata) {
  (void)timer;
  (void)exp;
  Input *in = userdata;
  if (!in->awake || !in->repeating || !in->on_key)
    return;
  in->repeat_ev.is_repeat = true;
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
      .is_repeat = false,
  };

  if (in->on_key) {
    input_hide_pointer(in);
    in->on_key(&kev, in->cb_userdata);
  }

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
    struct input_event ev[32];
    for (;;) {
      ssize_t n = read(fd, ev, sizeof(ev));
      if (n > 0) {
        size_t count = (size_t)n / sizeof(ev[0]);
        for (size_t i = 0; i < count; i++) {
          if (!in->awake || dev->fd < 0)
            return;
          switch (ev[i].type) {
          case EV_KEY:
            if (ev[i].code >= BTN_MISC && ev[i].code < KEY_OK)
              process_button_event(in, dev, ev[i].code, ev[i].value);
            else
              process_key_event(in, ev[i].code, ev[i].value);
            break;
          case EV_REL:
            if (ev[i].code == REL_X)
              dev->pending_dx += ev[i].value;
            else if (ev[i].code == REL_Y)
              dev->pending_dy += ev[i].value;
            else if (ev[i].code == REL_WHEEL)
              dev->pending_wheel += ev[i].value;
            else if (ev[i].code == REL_WHEEL_HI_RES) {
              dev->pending_wheel_hi += ev[i].value;
              dev->saw_hi_res = true;
            }
            break;
          case EV_ABS:
            if (ev[i].code == ABS_X) {
              dev->pending_abs_x = ev[i].value;
              dev->pending_abs_x_valid = true;
            } else if (ev[i].code == ABS_Y) {
              dev->pending_abs_y = ev[i].value;
              dev->pending_abs_y_valid = true;
            }
            break;
          case EV_SYN:
            if (ev[i].code == SYN_REPORT)
              flush_pointer_frame(in, dev);
            break;
          default:
            break;
          }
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

  if (!in->ops.skip_probe && !probe_device(fd, dev)) {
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
  in->ptr_w = 1920;
  in->ptr_h = 1200;
  in->ptr_x = 960;
  in->ptr_y = 600;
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

  in->ptr_hide_timer = eloop_add_timer(el, 0, 0, on_ptr_hide_timer, in);
  if (!in->ptr_hide_timer) {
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
  if (in->ptr_hide_timer) {
    eloop_del_timer(in->el, in->ptr_hide_timer);
    in->ptr_hide_timer = NULL;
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
  LOG_INFO("Input device registered: %s (kbd=%d rel=%d abs=%d)\n", path,
           dev->has_kbd ? 1 : 0, dev->has_rel ? 1 : 0, dev->has_abs ? 1 : 0);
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
  in->buttons_mask = 0;
  in->ptr_visible = false;
  eloop_timer_update(in->repeat_timer, 0, 0);
  if (in->ptr_hide_timer)
    eloop_timer_update(in->ptr_hide_timer, 0, 0);

  for (InputDev *d = in->devs; d; d = d->next) {
    d->pending_dx = 0;
    d->pending_dy = 0;
    d->pending_abs_x_valid = false;
    d->pending_abs_y_valid = false;
    d->pending_wheel = 0;
    d->pending_wheel_hi = 0;
    d->saw_hi_res = false;
    d->wheel_hi_accum = 0;
    d->touch_down = false;
    d->touch_has_prev = false;
    dev_close_fd(d);
  }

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

void input_set_pointer_cb(Input *in, input_pointer_cb on_ptr, void *userdata) {
  if (!in)
    return;
  in->on_ptr = on_ptr;
  in->ptr_userdata = userdata;
}

void input_set_pointer_bounds(Input *in, uint32_t width, uint32_t height) {
  if (!in)
    return;
  in->ptr_w = (width > 0) ? width : 1U;
  in->ptr_h = (height > 0) ? height : 1U;
  clamp_pointer(in);
}

void input_set_natural_scroll(Input *in, bool natural) {
  if (!in)
    return;
  in->natural_scroll = natural;
}

void input_hide_pointer(Input *in) {
  if (!in)
    return;
  if (in->ptr_hide_timer)
    eloop_timer_update(in->ptr_hide_timer, 0, 0);
  if (!in->ptr_visible)
    return;
  in->ptr_visible = false;
  if (in->on_ptr) {
    InputPointerEvent pev = {
        .kind = INPUT_PTR_HIDE,
        .x = in->ptr_x,
        .y = in->ptr_y,
        .mods = in->xkb_state ? query_xkb_mods(in->xkb_state) : 0,
        .buttons_mask = in->buttons_mask,
    };
    in->on_ptr(&pev, in->ptr_userdata);
  }
}

uint32_t input_get_mods(const Input *in) {
  if (!in || !in->xkb_state)
    return 0;
  return query_xkb_mods(in->xkb_state);
}
