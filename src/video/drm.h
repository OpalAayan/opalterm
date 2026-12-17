#ifndef OPALTERM_VIDEO_DRM_H
#define OPALTERM_VIDEO_DRM_H

#include "../core/eloop.h"
#include "../sys/seat.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

typedef struct {
  int32_t x1;
  int32_t y1;
  int32_t x2;
  int32_t y2;
} RenderRect;

typedef struct {
  uint32_t fb_id;
  uint32_t handle;
  uint32_t pitch;
  uint64_t size;
  uint32_t *map;
} DrmBuffer;

typedef void (*DrmPflipCb)(void *userdata);

typedef struct {
  int fd;
  int seat_dev_id;
  char card_path[64];

  uint32_t conn_id;
  uint32_t crtc_id;
  uint32_t crtc_index;
  uint32_t primary_plane_id;
  drmModeModeInfo mode;
  uint32_t width;
  uint32_t height;

  DrmBuffer bufs[2];
  int front_buf;

  DrmBuffer cursor_buf;
  uint32_t cursor_w;
  uint32_t cursor_h;
  int32_t cursor_hot_x;
  int32_t cursor_hot_y;
  bool hw_cursor_ok;
  bool hw_cursor_visible;

  drmModeCrtc *saved_crtc;
  bool pflip_pending;
  bool suspended;
  bool mode_dirty;

  bool atomic_supported;
  uint32_t conn_crtc_id_prop;
  uint32_t conn_dpms_prop;
  bool dpms_off;
  uint32_t crtc_mode_id_prop;
  uint32_t crtc_active_prop;
  uint32_t mode_blob_id;
  uint32_t plane_fb_id_prop;
  uint32_t plane_crtc_id_prop;
  uint32_t plane_src_x_prop;
  uint32_t plane_src_y_prop;
  uint32_t plane_src_w_prop;
  uint32_t plane_src_h_prop;
  uint32_t plane_crtc_x_prop;
  uint32_t plane_crtc_y_prop;
  uint32_t plane_crtc_w_prop;
  uint32_t plane_crtc_h_prop;
  uint32_t plane_damage_clips_prop;

  Eloop *eloop;
  EloopSource *eloop_fd;
  DrmPflipCb pflip_cb;
  void *pflip_userdata;
} DrmState;

/* Open GPU device via Seat, allocate double-buffered XRGB8888 dumb buffers,
 * probe Atomic KMS + FB_DAMAGE_CLIPS, and perform synchronous initial modeset.
 */
int drm_init(DrmState *drm, Seat *seat, Eloop *el, DrmPflipCb pflip_cb,
             void *userdata);

/* Wait for pending flip, restore saved CRTC if active, and free resources. */
void drm_destroy(DrmState *drm, Seat *seat);

/* Clear cursor and overlay planes bound to drm->crtc_index. */
int drm_clear_planes(DrmState *drm);

/* Wait up to timeout_ms for any in-flight page flip to complete. */
int drm_wait_pflip(DrmState *drm, int timeout_ms);

/* Wait for flip, clear planes, drop master, and optionally close card FD. */
int drm_suspend(DrmState *drm, Seat *seat, bool release_device);

/* Re-acquire DRM master, clear planes, and perform synchronous modeset. */
int drm_resume(DrmState *drm, Seat *seat);

/* Present the current back buffer via Atomic commit or drmModePageFlip. */
int drm_swap(DrmState *drm, const RenderRect *damage, size_t n_damage);

/* Re-probe connected outputs & modes after udev DRM hotplug event.
 * Returns 1 if active resolution/CRTC changed, 0 if unchanged, <0 on error.
 */
int drm_reprobe(DrmState *drm);

/* Toggle monitor power state (DPMS ON / OFF). */
int drm_set_dpms(DrmState *drm, bool on);

/* True if driver supports hardware cursor plane (DRM_CAP_CURSOR_*). */
bool drm_has_hw_cursor(const DrmState *drm);

/* Show/move or hide the DRM hardware cursor plane at pixel (x, y). */
int drm_cursor_update(DrmState *drm, bool visible, int x, int y);

static inline bool drm_is_dpms_off(const DrmState *drm) {
  return drm->dpms_off;
}

static inline int drm_back_index(const DrmState *drm) {
  return drm->front_buf ^ 1;
}

static inline uint32_t *drm_back_pixels(const DrmState *drm) {
  return drm->bufs[drm->front_buf ^ 1].map;
}

static inline uint32_t drm_back_stride_px(const DrmState *drm) {
  return drm->bufs[drm->front_buf ^ 1].pitch / 4U;
}

static inline bool drm_is_flipping(const DrmState *drm) {
  return drm->pflip_pending;
}

#endif /* OPALTERM_VIDEO_DRM_H */
