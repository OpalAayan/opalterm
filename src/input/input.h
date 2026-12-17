#ifndef OPALTERM_INPUT_INPUT_H
#define OPALTERM_INPUT_INPUT_H

#include "core/eloop.h"

#include <stdbool.h>
#include <stdint.h>
#include <xkbcommon/xkbcommon.h>

enum {
  INPUT_MOD_SHIFT = 1U << 0,
  INPUT_MOD_CTRL = 1U << 1,
  INPUT_MOD_ALT = 1U << 2,
  INPUT_MOD_LOGO = 1U << 3,
  INPUT_MOD_LOCK = 1U << 4,
};

typedef struct {
  xkb_keycode_t keycode;
  xkb_keysym_t keysym;
  uint32_t codepoint;
  uint32_t mods;
  bool is_repeat;
} InputKeyEvent;

typedef void (*input_key_cb)(const InputKeyEvent *ev, void *userdata);

typedef enum {
  INPUT_PTR_MOVE = 0,
  INPUT_PTR_BUTTON,
  INPUT_PTR_WHEEL,
  INPUT_PTR_HIDE,
} InputPointerKind;

enum {
  INPUT_PTR_BTN_LEFT = 1,
  INPUT_PTR_BTN_MIDDLE = 2,
  INPUT_PTR_BTN_RIGHT = 3,
};

typedef struct {
  InputPointerKind kind;
  int x;
  int y;
  int button;            /* INPUT_PTR_BTN_* for INPUT_PTR_BUTTON */
  bool pressed;          /* true = press, false = release */
  int click_count;       /* 1 = single, 2 = double-click */
  int wheel_steps;       /* >0 scroll up, <0 scroll down */
  uint32_t mods;         /* active INPUT_MOD_* mask */
  uint32_t buttons_mask; /* bitmask of held buttons (1U << INPUT_PTR_BTN_*) */
} InputPointerEvent;

typedef void (*input_pointer_cb)(const InputPointerEvent *ev, void *userdata);

typedef struct {
  int (*open_dev)(const char *path, int *out_dev_id, void *userdata);
  void (*close_dev)(int fd, int dev_id, void *userdata);
  void *userdata;
  bool skip_probe;
} InputDeviceOps;

typedef struct Input Input;

Input *input_create(Eloop *el, const InputDeviceOps *ops, input_key_cb on_key,
                    void *userdata);
void input_destroy(Input *in);

void input_set_pointer_cb(Input *in, input_pointer_cb on_ptr, void *userdata);
void input_set_pointer_bounds(Input *in, uint32_t width, uint32_t height);
void input_set_natural_scroll(Input *in, bool natural);
void input_hide_pointer(Input *in);
uint32_t input_get_mods(const Input *in);

int input_add_device(Input *in, const char *path);
void input_remove_device(Input *in, const char *path);

void input_sleep(Input *in);
void input_wake(Input *in);

void input_set_repeat(Input *in, uint64_t delay_ms, uint64_t rate_ms);

#endif /* OPALTERM_INPUT_INPUT_H */
