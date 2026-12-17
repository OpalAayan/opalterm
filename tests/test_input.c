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
  InputPointerEvent ptr_events[32];
  size_t ptr_count;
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

static void on_ptr(const InputPointerEvent *ev, void *ud) {
  InputTestCtx *ctx = ud;
  if (ctx->ptr_count < 32)
    ctx->ptr_events[ctx->ptr_count++] = *ev;
}

static void emit_raw(int wfd, uint16_t type, uint16_t code, int32_t value) {
  struct input_event ev = {0};
  ev.type = type;
  ev.code = code;
  ev.value = value;
  assert(write(wfd, &ev, sizeof(ev)) == sizeof(ev));
}

static void emit_ev(int wfd, uint16_t code, int32_t value) {
  emit_raw(wfd, EV_KEY, code, value);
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

  /* 4. Pointer motion batching, clamping, hi-res wheel dedup, dblclick, hide */
  input_set_pointer_cb(in, on_ptr, &ctx);
  input_set_pointer_bounds(in, 800, 600);
  input_set_natural_scroll(in, false);

  ctx.ptr_count = 0;
  emit_raw(ctx.pipe_fds[1], EV_REL, REL_X, 5000);
  emit_raw(ctx.pipe_fds[1], EV_REL, REL_Y, -5000);
  emit_raw(ctx.pipe_fds[1], EV_SYN, SYN_REPORT, 0);
  for (int i = 0; i < 5 && ctx.ptr_count < 1; i++)
    eloop_dispatch_once(el, 15);
  assert(ctx.ptr_count == 1);
  assert(ctx.ptr_events[0].kind == INPUT_PTR_MOVE);
  assert(ctx.ptr_events[0].x == 799 && ctx.ptr_events[0].y == 0);

  /* Single frame containing both REL_WHEEL and REL_WHEEL_HI_RES -> 1 step only */
  ctx.ptr_count = 0;
  emit_raw(ctx.pipe_fds[1], EV_REL, REL_WHEEL, 1);
  emit_raw(ctx.pipe_fds[1], EV_REL, REL_WHEEL_HI_RES, 120);
  emit_raw(ctx.pipe_fds[1], EV_SYN, SYN_REPORT, 0);
  /* Fractional hi-res accumulation: 60 + 60 = 120 -> 1 step */
  emit_raw(ctx.pipe_fds[1], EV_REL, REL_WHEEL_HI_RES, 60);
  emit_raw(ctx.pipe_fds[1], EV_SYN, SYN_REPORT, 0);
  emit_raw(ctx.pipe_fds[1], EV_REL, REL_WHEEL_HI_RES, 60);
  emit_raw(ctx.pipe_fds[1], EV_SYN, SYN_REPORT, 0);
  for (int i = 0; i < 5 && ctx.ptr_count < 2; i++)
    eloop_dispatch_once(el, 15);
  assert(ctx.ptr_count == 2);
  assert(ctx.ptr_events[0].kind == INPUT_PTR_WHEEL &&
         ctx.ptr_events[0].wheel_steps == 1);
  assert(ctx.ptr_events[1].kind == INPUT_PTR_WHEEL &&
         ctx.ptr_events[1].wheel_steps == 1);

  /* Natural scrolling sign flip */
  input_set_natural_scroll(in, true);
  ctx.ptr_count = 0;
  emit_raw(ctx.pipe_fds[1], EV_REL, REL_WHEEL_HI_RES, 120);
  emit_raw(ctx.pipe_fds[1], EV_SYN, SYN_REPORT, 0);
  for (int i = 0; i < 5 && ctx.ptr_count < 1; i++)
    eloop_dispatch_once(el, 15);
  assert(ctx.ptr_count == 1 && ctx.ptr_events[0].wheel_steps == -1);

  /* Double-click detection on BTN_LEFT, then keypress emits INPUT_PTR_HIDE */
  ctx.ptr_count = 0;
  emit_ev(ctx.pipe_fds[1], BTN_LEFT, 1);
  emit_ev(ctx.pipe_fds[1], BTN_LEFT, 0);
  emit_ev(ctx.pipe_fds[1], BTN_LEFT, 1);
  emit_ev(ctx.pipe_fds[1], BTN_LEFT, 0);
  for (int i = 0; i < 5 && ctx.ptr_count < 4; i++)
    eloop_dispatch_once(el, 15);
  assert(ctx.ptr_count == 4);
  assert(ctx.ptr_events[0].kind == INPUT_PTR_BUTTON &&
         ctx.ptr_events[0].pressed && ctx.ptr_events[0].click_count == 1);
  assert(ctx.ptr_events[2].kind == INPUT_PTR_BUTTON &&
         ctx.ptr_events[2].pressed && ctx.ptr_events[2].click_count == 2);

  ctx.ptr_count = 0;
  emit_ev(ctx.pipe_fds[1], KEY_A, 1);
  emit_ev(ctx.pipe_fds[1], KEY_A, 0);
  for (int i = 0; i < 5 && ctx.ptr_count < 1; i++)
    eloop_dispatch_once(el, 15);
  assert(ctx.ptr_count == 1 && ctx.ptr_events[0].kind == INPUT_PTR_HIDE);

  input_destroy(in);
  eloop_destroy(el);
  close(ctx.pipe_fds[0]);
  close(ctx.pipe_fds[1]);
  printf("test_input: PASS\n");
  return 0;
}
