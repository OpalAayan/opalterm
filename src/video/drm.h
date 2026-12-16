#ifndef OPALTERM_VIDEO_DRM_H
#define OPALTERM_VIDEO_DRM_H

#include "sys/seat.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <xf86drmMode.h>

typedef struct {
  int fd;
  int dev_id;
  char card_path[64];
  bool universal_planes;
  bool pflip_pending;

  uint32_t width;
  uint32_t height;
  uint32_t stride;
  size_t size;
  uint32_t handle;
  uint32_t fb_id;
  uint32_t crtc_id;
  uint32_t conn_id;
  drmModeModeInfo mode;
  drmModeCrtc *orig_crtc;
  uint8_t *framebuffer;
  uint8_t *back_buffer;
} DrmState;

int drm_init(DrmState *drm, Seat *seat);
void drm_destroy(DrmState *drm, Seat *seat);

void drm_clear_planes(DrmState *drm);
int drm_wait_pflip(DrmState *drm, unsigned int timeout_ms);

int drm_suspend(DrmState *drm, Seat *seat, bool release_device);
int drm_resume(DrmState *drm, Seat *seat);
void drm_present(const DrmState *drm);

#endif /* OPALTERM_VIDEO_DRM_H */
