#define _POSIX_C_SOURCE 200809L
#include "app.h"
#include "core/eloop.h"
#include "input/input.h"
#include "mux/mux.h"
#include "video/font.h"
#include "video/render.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vterm.h>

typedef struct {
  int fds[20];
  int peers[20];
  int next_idx;
} FakeInputOpsCtx;

static int fake_open_dev(const char *path, int *out_dev_id, void *userdata) {
  (void)path;
  FakeInputOpsCtx *c = userdata;
  int sv[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv) < 0)
    return -1;
  int idx = c->next_idx++;
  c->fds[idx] = sv[0];
  c->peers[idx] = sv[1];
  *out_dev_id = idx;
  return sv[0];
}

static void fake_close_dev(int fd, int dev_id, void *userdata) {
  (void)fd;
  FakeInputOpsCtx *c = userdata;
  if (dev_id >= 0 && dev_id < 20) {
    if (c->fds[dev_id] >= 0) {
      close(c->fds[dev_id]);
      c->fds[dev_id] = -1;
    }
    if (c->peers[dev_id] >= 0) {
      close(c->peers[dev_id]);
      c->peers[dev_id] = -1;
    }
  }
}

static void on_key_nop(const InputKeyEvent *ev, void *ud) {
  (void)ev;
  (void)ud;
}

static void on_mux_empty(void *ud) { (void)ud; }

int main(void) {
  /* 1. USB keyboard hotplug (20 add/remove cycles with zero FD/mem leaks) */
  Eloop *el = eloop_create();
  assert(el != NULL);

  FakeInputOpsCtx ictx;
  memset(&ictx, -1, sizeof(ictx));
  ictx.next_idx = 0;

  InputDeviceOps in_ops = {
      .open_dev = fake_open_dev,
      .close_dev = fake_close_dev,
      .userdata = &ictx,
      .skip_probe = true,
  };
  Input *in = input_create(el, &in_ops, on_key_nop, NULL);
  assert(in != NULL);
  for (int i = 0; i < 20; i++) {
    char node[64];
    snprintf(node, sizeof(node), "/dev/input/event%d", 100 + i);
    assert(input_add_device(in, node) == 0);
    input_remove_device(in, node);
  }
  input_destroy(in);

  /* 2. 100 tab create/close cycles + 4-pane hotplug reflow + flood/fuzz render */
  FontState fs;
  assert(font_init(&fs, "FiraCode Nerd Font Mono", 16, 2) == 0);

  uint32_t fb_w = 800, fb_h = 600;
  size_t max_pixels = 2560U * 1440U;
  uint32_t *buf[2];
  buf[0] = calloc(max_pixels, sizeof(uint32_t));
  buf[1] = calloc(max_pixels, sizeof(uint32_t));
  assert(buf[0] && buf[1]);

  AppConfig cfg = app_config_defaults();
  cfg.font_size = 16;
  cfg.scrollback_lines = 500;

  const char *sh_argv[] = {"/bin/sh", "-c", "sleep 5", NULL};
  PtySpawnOpts opts = {
      .uid = getuid(),
      .gid = getgid(),
      .user = "stress",
      .home = "/tmp",
      .shell = "/bin/sh",
      .argv = sh_argv,
  };

  Mux *mux = mux_create(el, &cfg, fb_w, fb_h, fs.cell_w, fs.cell_h, &opts,
                        on_mux_empty, NULL);
  assert(mux != NULL);

  for (int i = 0; i < 100; i++) {
    assert(mux_new_tab(mux) == 0);
    assert(mux_tab_count(mux) == 2);
    assert(mux_close_active_pane(mux) == 0);
    assert(mux_tab_count(mux) == 1);
  }

  /* 4-pane binary split tree */
  assert(mux_split_v(mux) == 0);
  assert(mux_split_h(mux) == 0);
  assert(mux_focus_dir(mux, MUX_DIR_LEFT) == 0);
  assert(mux_split_h(mux) == 0);
  assert(tab_pane_count(mux_active_tab(mux)) == 4);

  Renderer *r = render_create(fb_w, fb_h, &fs, &cfg);
  assert(r != NULL);
  RenderRect dmg[64];
  size_t n_dmg = 0;

  /* Flood 5000 lines + 32 KiB random bytes (cat /dev/urandom simulation) */
  Pane *ap = mux_active_pane(mux);
  for (int i = 0; i < 5000; i++) {
    char line[32];
    int n = snprintf(line, sizeof(line), "STRESS_%04d\r\n", i);
    vterm_input_write(ap->vt, line, (size_t)n);
  }
  uint32_t rng = 0x12345678U;
  char fuzz[4096];
  for (int blk = 0; blk < 8; blk++) {
    for (size_t j = 0; j < sizeof(fuzz); j++) {
      rng = rng * 1664525U + 1013904223U;
      fuzz[j] = (char)(rng >> 24);
    }
    vterm_input_write(ap->vt, fuzz, sizeof(fuzz));
    vterm_screen_flush_damage(ap->vtscreen);
    assert(render_frame(r, buf[blk & 1], fb_w, &fs, mux, &cfg, dmg, 64,
                        &n_dmg) == 0);
  }
  vterm_input_write(ap->vt, "\x1b[0m\x1b[2J\x1b[H", 11);
  vterm_screen_flush_damage(ap->vtscreen);

  /* Monitor hotplug reflow across multiple display modes */
  static const uint32_t modes[][2] = {
      {1920, 1080},
      {1280, 720},
      {2560, 1440},
      {640, 480},
      {800, 600},
  };
  for (size_t m = 0; m < sizeof(modes) / sizeof(modes[0]); m++) {
    uint32_t w = modes[m][0];
    uint32_t h = modes[m][1];
    assert(render_resize(r, w, h, &fs, &cfg) == 0);
    assert(mux_resize(mux, w, h, fs.cell_w, fs.cell_h) == 0);
    assert(render_frame(r, buf[0], w, &fs, mux, &cfg, dmg, 64, &n_dmg) == 0);
    assert(render_frame(r, buf[1], w, &fs, mux, &cfg, dmg, 64, &n_dmg) == 0);
    assert(!render_has_dirty(r));
    assert(memcmp(buf[0], buf[1], (size_t)w * (size_t)h * sizeof(uint32_t)) ==
           0);
  }

  render_destroy(r);
  mux_destroy(mux);
  eloop_destroy(el);
  free(buf[0]);
  free(buf[1]);
  font_destroy(&fs);
  font_shutdown_global();

  printf("test_stress: PASS\n");
  return 0;
}
