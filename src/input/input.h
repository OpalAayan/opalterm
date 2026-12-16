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
} InputKeyEvent;

typedef void (*input_key_cb)(const InputKeyEvent *ev, void *userdata);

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

int input_add_device(Input *in, const char *path);
void input_remove_device(Input *in, const char *path);

void input_sleep(Input *in);
void input_wake(Input *in);

void input_set_repeat(Input *in, uint64_t delay_ms, uint64_t rate_ms);

#endif /* OPALTERM_INPUT_INPUT_H */
