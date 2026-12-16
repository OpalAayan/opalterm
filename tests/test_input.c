#include "core/eloop.h"
#include "input/input.h"

#include <assert.h>
#include <linux/input-event-codes.h>
#include <linux/input.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

typedef struct {
  int pipe_fds[2];
  InputKeyEvent events[32];
  size_t count;
} InputTestCtx;

static int test_open_dev(const char *path, int *out_dev_id, void *ud) {
  (void)path;
  InputTestCtx *ctx = ud;
  *out_dev_id = 1;
  return dup(ctx->pipe_fds[0]);
}

static void test_close_dev(int fd, int dev_id, void *ud) {
  (void)dev_id;
  (void)ud;
  if (fd >= 0)
    close(fd);
}

static void on_key(const InputKeyEvent *ev, void *ud) {
  InputTestCtx *ctx = ud;
  if (ctx->count < 32)
    ctx->events[ctx->count++] = *ev;
}

static void emit_ev(int wfd, uint16_t code, int32_t value) {
  struct input_event ev = {0};
  ev.type = EV_KEY;
  ev.code = code;
  ev.value = value;
  assert(write(wfd, &ev, sizeof(ev)) == sizeof(ev));
}

int main(void) {
  InputTestCtx ctx = {0};
  assert(pipe(ctx.pipe_fds) == 0);

  Eloop *el = eloop_create();
  assert(el != NULL);

  InputDeviceOps ops = {
      .open_dev = test_open_dev,
      .close_dev = test_close_dev,
      .userdata = &ctx,
      .skip_probe = true,
  };
  Input *in = input_create(el, &ops, on_key, &ctx);
  assert(in != NULL);
  input_set_repeat(in, 25, 15);
  assert(input_add_device(in, "/dev/input/event99") == 0);

  /* 1. Press Shift, press 'A', inject bogus kernel repeat (value=2), release */
  emit_ev(ctx.pipe_fds[1], KEY_LEFTSHIFT, 1);
  emit_ev(ctx.pipe_fds[1], KEY_A, 1);
  emit_ev(ctx.pipe_fds[1], KEY_A, 2); /* must be ignored */
  emit_ev(ctx.pipe_fds[1], KEY_A, 0);
  emit_ev(ctx.pipe_fds[1], KEY_LEFTSHIFT, 0);

  for (int i = 0; i < 5 && ctx.count < 2; i++)
    eloop_dispatch_once(el, 20);

  assert(ctx.count == 2); /* Shift_L press + 'A' press; no repeat yet */
  assert(ctx.events[0].keysym == XKB_KEY_Shift_L);
  assert(ctx.events[1].keysym == XKB_KEY_A);
  assert(ctx.events[1].codepoint == 'A');
  assert((ctx.events[1].mods & INPUT_MOD_SHIFT) != 0);

  /* 2. Test timerfd repeat: hold 'b' down for ~90ms, then release */
  ctx.count = 0;
  emit_ev(ctx.pipe_fds[1], KEY_B, 1);
  for (int i = 0; i < 6; i++)
    eloop_dispatch_once(el, 25);
  assert(ctx.count >= 3);
  for (size_t i = 0; i < ctx.count; i++)
    assert(ctx.events[i].codepoint == 'b');

  emit_ev(ctx.pipe_fds[1], KEY_B, 0);
  eloop_dispatch_once(el, 15);
  size_t count_after_release = ctx.count;
  eloop_dispatch_once(el, 40);
  assert(ctx.count == count_after_release);

  /* 3. Test input_sleep resets stuck Ctrl modifier before wake */
  ctx.count = 0;
  emit_ev(ctx.pipe_fds[1], KEY_LEFTCTRL, 1);
  eloop_dispatch_once(el, 15);
  input_sleep(in);
  input_wake(in);

  emit_ev(ctx.pipe_fds[1], KEY_C, 1);
  emit_ev(ctx.pipe_fds[1], KEY_C, 0);
  for (int i = 0; i < 5 && ctx.count < 2; i++)
    eloop_dispatch_once(el, 20);

  bool saw_plain_c = false;
  for (size_t i = 0; i < ctx.count; i++) {
    if (ctx.events[i].keysym == XKB_KEY_c) {
      assert((ctx.events[i].mods & INPUT_MOD_CTRL) == 0);
      saw_plain_c = true;
    }
  }
  assert(saw_plain_c);

  input_destroy(in);
  eloop_destroy(el);
  close(ctx.pipe_fds[0]);
  close(ctx.pipe_fds[1]);
  printf("test_input: PASS\n");
  return 0;
}
