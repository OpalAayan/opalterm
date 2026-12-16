#include "video/drm.h"

#include "core/log.h"

#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>

static uint32_t find_crtc_for_connector(int fd, const drmModeRes *res,
                                        const drmModeConnector *conn) {
  if (conn->encoder_id) {
    drmModeEncoder *enc = drmModeGetEncoder(fd, conn->encoder_id);
    if (enc) {
      uint32_t cid = enc->crtc_id;
      drmModeFreeEncoder(enc);
      if (cid != 0)
        return cid;
    }
  }

  for (int i = 0; i < conn->count_encoders; i++) {
    drmModeEncoder *enc = drmModeGetEncoder(fd, conn->encoders[i]);
    if (!enc)
      continue;

    for (int j = 0; j < res->count_crtcs && j < 32; j++) {
      if (enc->possible_crtcs & (1U << (unsigned)j)) {
        uint32_t cid = res->crtcs[j];
        drmModeFreeEncoder(enc);
        return cid;
      }
    }
    drmModeFreeEncoder(enc);
  }

  return 0;
}

static drmModeModeInfo pick_mode(const drmModeConnector *conn) {
  for (int i = 0; i < conn->count_modes; i++) {
    if (conn->modes[i].type & DRM_MODE_TYPE_PREFERRED)
      return conn->modes[i];
  }
  return conn->modes[0];
}

int drm_init(DrmState *drm) {
  if (!drm)
    return -EINVAL;

  memset(drm, 0, sizeof(*drm));
  drm->fd = -1;

  drmModeRes *res = NULL;
  drmModeConnector *conn = NULL;

  for (int card = 0; card < 64; card++) {
    char path[32];
    snprintf(path, sizeof(path), "/dev/dri/card%d", card);
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0)
      continue;

    uint64_t has_dumb = 0;
    if (drmGetCap(fd, DRM_CAP_DUMB_BUFFER, &has_dumb) < 0 || !has_dumb) {
      close(fd);
      continue;
    }

    drmModeRes *r = drmModeGetResources(fd);
    if (!r) {
      close(fd);
      continue;
    }

    if (r->count_connectors > 0 && r->count_crtcs > 0) {
      drm->fd = fd;
      res = r;
      LOG_INFO("Found KMS device: %s (%d conn, %d CRTCs)\n", path,
               r->count_connectors, r->count_crtcs);
      break;
    }

    drmModeFreeResources(r);
    close(fd);
  }

  if (drm->fd < 0) {
    LOG_FATAL("No usable KMS device found.\n");
    goto fail;
  }

  for (int i = 0; i < res->count_connectors; i++) {
    drmModeConnector *c = drmModeGetConnector(drm->fd, res->connectors[i]);
    if (c && c->connection == DRM_MODE_CONNECTED && c->count_modes > 0) {
      conn = c;
      break;
    }
    if (c)
      drmModeFreeConnector(c);
  }

  if (!conn) {
    LOG_FATAL("No connected monitor found.\n");
    goto fail;
  }

  drm->mode = pick_mode(conn);
  drm->width = drm->mode.hdisplay;
  drm->height = drm->mode.vdisplay;
  drm->conn_id = conn->connector_id;
  LOG_INFO("Resolution: %ux%u@%uHz\n", drm->width, drm->height,
           drm->mode.vrefresh);

  drm->crtc_id = find_crtc_for_connector(drm->fd, res, conn);
  if (!drm->crtc_id) {
    LOG_FATAL("No compatible CRTC for connector %u.\n", drm->conn_id);
    goto fail;
  }

  drm->orig_crtc = drmModeGetCrtc(drm->fd, drm->crtc_id);

  uint64_t dumb_size = 0;
  if (drmModeCreateDumbBuffer(drm->fd, drm->width, drm->height, 32, 0,
                              &drm->handle, &drm->stride, &dumb_size) < 0) {
    LOG_FATAL("drmModeCreateDumbBuffer failed: %s\n", strerror(errno));
    goto fail;
  }
  if (dumb_size == 0 || dumb_size > SIZE_MAX) {
    LOG_FATAL("Invalid dumb buffer size.\n");
    goto fail;
  }
  drm->size = (size_t)dumb_size;

  uint32_t handles[4] = {drm->handle, 0, 0, 0};
  uint32_t pitches[4] = {drm->stride, 0, 0, 0};
  uint32_t offsets[4] = {0, 0, 0, 0};
  if (drmModeAddFB2(drm->fd, drm->width, drm->height, DRM_FORMAT_XRGB8888,
                    handles, pitches, offsets, &drm->fb_id, 0) < 0) {
    if (drmModeAddFB(drm->fd, drm->width, drm->height, 24, 32, drm->stride,
                     drm->handle, &drm->fb_id) < 0) {
      LOG_FATAL("drmModeAddFB2/AddFB failed: %s\n", strerror(errno));
      goto fail;
    }
  }

  uint64_t map_offset = 0;
  if (drmModeMapDumbBuffer(drm->fd, drm->handle, &map_offset) < 0) {
    LOG_FATAL("drmModeMapDumbBuffer failed: %s\n", strerror(errno));
    goto fail;
  }

  drm->framebuffer = mmap(NULL, drm->size, PROT_READ | PROT_WRITE, MAP_SHARED,
                          drm->fd, (off_t)map_offset);
  if (drm->framebuffer == MAP_FAILED) {
    LOG_FATAL("mmap dumb buffer failed: %s\n", strerror(errno));
    drm->framebuffer = NULL;
    goto fail;
  }

  drm->back_buffer = calloc(1, drm->size);
  if (!drm->back_buffer) {
    LOG_FATAL("back_buffer calloc(%zu) failed.\n", drm->size);
    goto fail;
  }

  drmModeSetCursor(drm->fd, drm->crtc_id, 0, 0, 0);

  if (drmModeSetCrtc(drm->fd, drm->crtc_id, drm->fb_id, 0, 0, &drm->conn_id, 1,
                     &drm->mode) < 0) {
    LOG_FATAL("drmModeSetCrtc failed: %s\n", strerror(errno));
    goto fail;
  }

  drmModeFreeConnector(conn);
  drmModeFreeResources(res);
  LOG_INFO("DRM initialized (stride=%u, size=%zu).\n", drm->stride, drm->size);
  return 0;

fail:
  if (conn)
    drmModeFreeConnector(conn);
  if (res)
    drmModeFreeResources(res);
  drm_destroy(drm);
  return -1;
}

void drm_destroy(DrmState *drm) {
  if (!drm)
    return;

  if (drm->fd >= 0 && drm->orig_crtc) {
    drmModeSetCrtc(drm->fd, drm->orig_crtc->crtc_id, drm->orig_crtc->buffer_id,
                   drm->orig_crtc->x, drm->orig_crtc->y, &drm->conn_id, 1,
                   &drm->orig_crtc->mode);
  }
  if (drm->orig_crtc) {
    drmModeFreeCrtc(drm->orig_crtc);
    drm->orig_crtc = NULL;
  }

  free(drm->back_buffer);
  drm->back_buffer = NULL;

  if (drm->framebuffer && drm->framebuffer != MAP_FAILED) {
    munmap(drm->framebuffer, drm->size);
    drm->framebuffer = NULL;
  }
  if (drm->fd >= 0 && drm->fb_id) {
    drmModeRmFB(drm->fd, drm->fb_id);
    drm->fb_id = 0;
  }
  if (drm->fd >= 0 && drm->handle) {
    drmModeDestroyDumbBuffer(drm->fd, drm->handle);
    drm->handle = 0;
  }
  if (drm->fd >= 0) {
    close(drm->fd);
    drm->fd = -1;
  }
  drm->size = 0;
}

int drm_suspend(DrmState *drm) {
  if (!drm || drm->fd < 0)
    return -EINVAL;
  if (drmDropMaster(drm->fd) < 0) {
    int err = -errno;
    LOG_WARN("drmDropMaster failed: %s\n", strerror(errno));
    return err;
  }
  return 0;
}

int drm_resume(DrmState *drm) {
  if (!drm || drm->fd < 0)
    return -EINVAL;
  if (drmSetMaster(drm->fd) < 0) {
    int err = -errno;
    LOG_WARN("drmSetMaster failed: %s\n", strerror(errno));
    return err;
  }
  drmModeSetCursor(drm->fd, drm->crtc_id, 0, 0, 0);
  if (drmModeSetCrtc(drm->fd, drm->crtc_id, drm->fb_id, 0, 0, &drm->conn_id, 1,
                     &drm->mode) < 0) {
    int err = -errno;
    LOG_WARN("drmModeSetCrtc on resume failed: %s\n", strerror(errno));
    return err;
  }
  return 0;
}

void drm_present(const DrmState *drm) {
  if (!drm || !drm->framebuffer || !drm->back_buffer || drm->size == 0)
    return;
  memcpy(drm->framebuffer, drm->back_buffer, drm->size);
}
