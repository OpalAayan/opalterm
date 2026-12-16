#ifndef OPALTERM_VIDEO_DRM_H
#define OPALTERM_VIDEO_DRM_H

#include <stddef.h>
#include <stdint.h>
#include <xf86drmMode.h>

typedef struct {
  int fd;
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

int drm_init(DrmState *drm);
void drm_destroy(DrmState *drm);

int drm_suspend(DrmState *drm);
int drm_resume(DrmState *drm);
void drm_present(const DrmState *drm);

#endif /* OPALTERM_VIDEO_DRM_H */
