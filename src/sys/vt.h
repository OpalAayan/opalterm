#ifndef OPALTERM_SYS_VT_H
#define OPALTERM_SYS_VT_H

#include "core/eloop.h"

#include <linux/vt.h>
#include <stdbool.h>
#include <termios.h>

typedef void (*vt_switch_cb)(void *userdata);

typedef struct {
  int tty_fd;
  bool vt_mode_saved;
  struct vt_mode orig_vt_mode;
  bool kd_mode_saved;
  long orig_kd_mode;
  bool termios_saved;
  struct termios orig_termios;
  bool active;

  vt_switch_cb on_release;
  vt_switch_cb on_acquire;
  void *userdata;
} VtState;

int vt_init(VtState *vt, Eloop *el, vt_switch_cb on_release,
            vt_switch_cb on_acquire, void *userdata);
void vt_cleanup(VtState *vt);

#endif /* OPALTERM_SYS_VT_H */
