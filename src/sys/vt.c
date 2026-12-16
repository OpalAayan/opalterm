#include "sys/vt.h"

#include "core/log.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/kd.h>
#include <signal.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static void vt_sig_handler(int signo, void *userdata) {
  VtState *vt = userdata;
  if (!vt)
    return;

  if (signo == SIGUSR1) {
    if (!vt->active)
      return;
    vt->active = false;
    if (vt->on_release)
      vt->on_release(vt->userdata);
    if (vt->kd_mode_saved && vt->tty_fd >= 0)
      ioctl(vt->tty_fd, KDSETMODE, KD_TEXT);
    if (vt->tty_fd >= 0)
      ioctl(vt->tty_fd, VT_RELDISP, 1);
    LOG_INFO("VT released.\n");
  } else if (signo == SIGUSR2) {
    if (vt->tty_fd >= 0)
      ioctl(vt->tty_fd, VT_RELDISP, VT_ACKACQ);
    /* Phase 2: switch to K_OFF here when input moves to evdev. */
    if (vt->kd_mode_saved && vt->tty_fd >= 0)
      ioctl(vt->tty_fd, KDSETMODE, KD_GRAPHICS);
    vt->active = true;
    if (vt->on_acquire)
      vt->on_acquire(vt->userdata);
    LOG_INFO("VT acquired.\n");
  }
}

static int enable_raw_mode(VtState *vt) {
  if (tcgetattr(STDIN_FILENO, &vt->orig_termios) < 0) {
    LOG_FATAL("tcgetattr failed: %s\n", strerror(errno));
    return -errno;
  }
  vt->termios_saved = true;

  struct termios raw = vt->orig_termios;
  raw.c_iflag &= ~(unsigned)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
  raw.c_oflag &= ~(unsigned)(OPOST);
  raw.c_cflag |= (unsigned)(CS8);
  raw.c_lflag &= ~(unsigned)(ECHO | ICANON | ISIG | IEXTEN);
  raw.c_cc[VMIN] = 0;
  raw.c_cc[VTIME] = 0;

  if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) < 0) {
    LOG_FATAL("tcsetattr failed: %s\n", strerror(errno));
    return -errno;
  }

  struct termios verify;
  if (tcgetattr(STDIN_FILENO, &verify) == 0) {
    if (verify.c_lflag & ISIG)
      LOG_WARN("ISIG still enabled after tcsetattr!\n");
    if (verify.c_lflag & ECHO)
      LOG_WARN("ECHO still enabled after tcsetattr!\n");
    if (verify.c_lflag & ICANON)
      LOG_WARN("ICANON still enabled after tcsetattr!\n");
  }

  LOG_INFO("Raw mode enabled.\n");
  return 0;
}

int vt_init(VtState *vt, Eloop *el, vt_switch_cb on_release,
            vt_switch_cb on_acquire, void *userdata) {
  if (!vt || !el)
    return -EINVAL;

  memset(vt, 0, sizeof(*vt));
  vt->tty_fd = -1;
  vt->active = true;
  vt->on_release = on_release;
  vt->on_acquire = on_acquire;
  vt->userdata = userdata;

  if (enable_raw_mode(vt) < 0) {
    vt_cleanup(vt);
    return -1;
  }

  vt->tty_fd = open("/dev/tty", O_RDWR | O_CLOEXEC);
  if (vt->tty_fd >= 0) {
    long kdmode = 0;
    if (ioctl(vt->tty_fd, KDGETMODE, &kdmode) == 0) {
      vt->orig_kd_mode = kdmode;
      vt->kd_mode_saved = true;
      /* Phase 2: switch keyboard to K_OFF when input moves to evdev. */
      if (ioctl(vt->tty_fd, KDSETMODE, KD_GRAPHICS) < 0)
        LOG_WARN("KDSETMODE(KD_GRAPHICS) failed: %s\n", strerror(errno));
    }

    if (ioctl(vt->tty_fd, VT_GETMODE, &vt->orig_vt_mode) == 0) {
      vt->vt_mode_saved = true;
      struct vt_mode vtm;
      memset(&vtm, 0, sizeof(vtm));
      vtm.mode = VT_PROCESS;
      vtm.relsig = SIGUSR1;
      vtm.acqsig = SIGUSR2;
      if (ioctl(vt->tty_fd, VT_SETMODE, &vtm) == 0) {
        eloop_add_signal(el, SIGUSR1, vt_sig_handler, vt);
        eloop_add_signal(el, SIGUSR2, vt_sig_handler, vt);
        LOG_INFO("VT_PROCESS mode enabled.\n");
      } else {
        LOG_WARN("VT_SETMODE failed: %s\n", strerror(errno));
        vt->vt_mode_saved = false;
      }
    } else {
      LOG_WARN("VT_GETMODE failed: %s\n", strerror(errno));
    }
  }

  return 0;
}

void vt_cleanup(VtState *vt) {
  if (!vt)
    return;

  if (vt->termios_saved) {
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &vt->orig_termios);
    vt->termios_saved = false;
    LOG_INFO("Restored original termios.\n");
  }

  if (vt->vt_mode_saved && vt->tty_fd >= 0) {
    ioctl(vt->tty_fd, VT_SETMODE, &vt->orig_vt_mode);
    vt->vt_mode_saved = false;
  }

  if (vt->kd_mode_saved && vt->tty_fd >= 0) {
    ioctl(vt->tty_fd, KDSETMODE, vt->orig_kd_mode);
    vt->kd_mode_saved = false;
  }

  if (vt->tty_fd >= 0) {
    close(vt->tty_fd);
    vt->tty_fd = -1;
  }
}
