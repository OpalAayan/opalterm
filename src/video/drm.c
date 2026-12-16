#include "video/drm.h"

#include "core/log.h"

#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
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

static void release_drm_buffers(DrmState *drm) {
  if (drm->orig_crtc) {
    drmModeFreeCrtc(drm->orig_crtc);
    drm->orig_crtc = NULL;
  }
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
}

static int setup_device_state(DrmState *drm) {
  drmModeRes *res = drmModeGetResources(drm->fd);
  drmModeConnector *conn = NULL;
  if (!res)
    return -errno;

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
    drmModeFreeResources(res);
    return -ENODEV;
  }

  drm->mode = pick_mode(conn);
  drm->width = drm->mode.hdisplay;
  drm->height = drm->mode.vdisplay;
  drm->conn_id = conn->connector_id;
  drm->crtc_id = find_crtc_for_connector(drm->fd, res, conn);
  drmModeFreeConnector(conn);
  drmModeFreeResources(res);

  if (!drm->crtc_id) {
    LOG_FATAL("No compatible CRTC for connector %u.\n", drm->conn_id);
    return -ENOENT;
  }

  if (drmSetClientCap(drm->fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) == 0)
    drm->universal_planes = true;

  drm->orig_crtc = drmModeGetCrtc(drm->fd, drm->crtc_id);

  uint64_t dumb_size = 0;
  if (drmModeCreateDumbBuffer(drm->fd, drm->width, drm->height, 32, 0,
                              &drm->handle, &drm->stride, &dumb_size) < 0) {
    LOG_FATAL("drmModeCreateDumbBuffer failed: %s\n", strerror(errno));
    return -errno;
  }
  if (dumb_size == 0 || dumb_size > SIZE_MAX)
    return -EINVAL;

  size_t new_size = (size_t)dumb_size;
  if (!drm->back_buffer || drm->size != new_size) {
    uint8_t *nb = calloc(1, new_size);
    if (!nb)
      return -ENOMEM;
    free(drm->back_buffer);
    drm->back_buffer = nb;
  }
  drm->size = new_size;

  uint32_t handles[4] = {drm->handle, 0, 0, 0};
  uint32_t pitches[4] = {drm->stride, 0, 0, 0};
  uint32_t offsets[4] = {0, 0, 0, 0};
  if (drmModeAddFB2(drm->fd, drm->width, drm->height, DRM_FORMAT_XRGB8888,
                    handles, pitches, offsets, &drm->fb_id, 0) < 0) {
    if (drmModeAddFB(drm->fd, drm->width, drm->height, 24, 32, drm->stride,
                     drm->handle, &drm->fb_id) < 0) {
      LOG_FATAL("drmModeAddFB2/AddFB failed: %s\n", strerror(errno));
      return -errno;
    }
  }

  uint64_t map_offset = 0;
  if (drmModeMapDumbBuffer(drm->fd, drm->handle, &map_offset) < 0) {
    LOG_FATAL("drmModeMapDumbBuffer failed: %s\n", strerror(errno));
    return -errno;
  }

  drm->framebuffer = mmap(NULL, drm->size, PROT_READ | PROT_WRITE, MAP_SHARED,
                          drm->fd, (off_t)map_offset);
  if (drm->framebuffer == MAP_FAILED) {
    drm->framebuffer = NULL;
    return -errno;
  }

  drm_clear_planes(drm);

  if (drmModeSetCrtc(drm->fd, drm->crtc_id, drm->fb_id, 0, 0, &drm->conn_id, 1,
                     &drm->mode) < 0) {
    int err = -errno;
    LOG_FATAL("drmModeSetCrtc failed: %s\n", strerror(-err));
    return err;
  }

  return 0;
}

static int open_card_fd(Seat *seat, const char *path, int *out_dev_id) {
  if (seat)
    return seat_open_device(seat, path, out_dev_id);

  *out_dev_id = -1;
  int fd = open(path, O_RDWR | O_CLOEXEC);
  return (fd < 0) ? -errno : fd;
}

static void close_card_fd(Seat *seat, int fd, int dev_id) {
  if (seat)
    seat_close_device(seat, fd, dev_id);
  else if (fd >= 0)
    close(fd);
}

int drm_init(DrmState *drm, Seat *seat) {
  if (!drm)
    return -EINVAL;

  memset(drm, 0, sizeof(*drm));
  drm->fd = -1;
  drm->dev_id = -1;

  for (int card = 0; card < 64; card++) {
    char path[64];
    snprintf(path, sizeof(path), "/dev/dri/card%d", card);

    int dev_id = -1;
    int fd = open_card_fd(seat, path, &dev_id);
    if (fd < 0)
      continue;

    uint64_t has_dumb = 0;
    if (drmGetCap(fd, DRM_CAP_DUMB_BUFFER, &has_dumb) < 0 || !has_dumb) {
      close_card_fd(seat, fd, dev_id);
      continue;
    }

    drmModeRes *r = drmModeGetResources(fd);
    if (!r) {
      close_card_fd(seat, fd, dev_id);
      continue;
    }

    bool usable = (r->count_connectors > 0 && r->count_crtcs > 0);
    drmModeFreeResources(r);

    if (usable) {
      drm->fd = fd;
      drm->dev_id = dev_id;
      snprintf(drm->card_path, sizeof(drm->card_path), "%s", path);
      LOG_INFO("Found KMS device: %s\n", path);
      break;
    }
    close_card_fd(seat, fd, dev_id);
  }

  if (drm->fd < 0) {
    LOG_FATAL("No usable KMS device found.\n");
    return -ENODEV;
  }

  int rc = setup_device_state(drm);
  if (rc < 0) {
    drm_destroy(drm, seat);
    return rc;
  }

  LOG_INFO("DRM initialized: %ux%u@%uHz (stride=%u).\n", drm->width,
           drm->height, drm->mode.vrefresh, drm->stride);
  return 0;
}

void drm_destroy(DrmState *drm, Seat *seat) {
  if (!drm)
    return;

  if (drm->fd >= 0 && drm->orig_crtc) {
    drmModeSetCrtc(drm->fd, drm->orig_crtc->crtc_id, drm->orig_crtc->buffer_id,
                   drm->orig_crtc->x, drm->orig_crtc->y, &drm->conn_id, 1,
                   &drm->orig_crtc->mode);
  }
  release_drm_buffers(drm);

  free(drm->back_buffer);
  drm->back_buffer = NULL;
  drm->size = 0;

  if (drm->fd >= 0) {
    close_card_fd(seat, drm->fd, drm->dev_id);
    drm->fd = -1;
    drm->dev_id = -1;
  }
}

void drm_clear_planes(DrmState *drm) {
  if (!drm || drm->fd < 0)
    return;

  drmModeSetCursor(drm->fd, drm->crtc_id, 0, 0, 0);

  if (!drm->universal_planes)
    return;

  drmModePlaneRes *pres = drmModeGetPlaneResources(drm->fd);
  if (!pres)
    return;

  for (uint32_t i = 0; i < pres->count_planes; i++) {
    uint32_t pid = pres->planes[i];
    drmModeObjectProperties *props =
        drmModeObjectGetProperties(drm->fd, pid, DRM_MODE_OBJECT_PLANE);
    if (!props)
      continue;

    bool clear = false;
    for (uint32_t j = 0; j < props->count_props; j++) {
      drmModePropertyRes *prop = drmModeGetProperty(drm->fd, props->props[j]);
      if (!prop)
        continue;
      if (strcmp(prop->name, "type") == 0) {
        uint64_t ptype = props->prop_values[j];
        if (ptype == DRM_PLANE_TYPE_CURSOR || ptype == DRM_PLANE_TYPE_OVERLAY)
          clear = true;
        drmModeFreeProperty(prop);
        break;
      }
      drmModeFreeProperty(prop);
    }

    drmModeFreeObjectProperties(props);
    if (clear)
      drmModeSetPlane(drm->fd, pid, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
  }

  drmModeFreePlaneResources(pres);
}

static void on_pflip_event(int fd, unsigned int frame, unsigned int sec,
                           unsigned int usec, unsigned int crtc_id,
                           void *data) {
  (void)fd;
  (void)frame;
  (void)sec;
  (void)usec;
  (void)crtc_id;
  DrmState *drm = data;
  drm->pflip_pending = false;
}

int drm_wait_pflip(DrmState *drm, unsigned int timeout_ms) {
  if (!drm || drm->fd < 0 || !drm->pflip_pending)
    return 0;

  struct pollfd pfd = {.fd = drm->fd, .events = POLLIN};
  int pret = poll(&pfd, 1, (int)timeout_ms);
  if (pret < 0)
    return -errno;
  if (pret == 0)
    return -ETIMEDOUT;

  if (pfd.revents & POLLIN) {
    drmEventContext ev = {0};
    ev.version = DRM_EVENT_CONTEXT_VERSION;
    ev.page_flip_handler2 = on_pflip_event;
    if (drmHandleEvent(drm->fd, &ev) < 0)
      return -errno;
  }
  return 0;
}

int drm_suspend(DrmState *drm, Seat *seat, bool release_device) {
  if (!drm || drm->fd < 0)
    return 0;

  drm_wait_pflip(drm, 1000);
  drm_clear_planes(drm);

  if (drmIsMaster(drm->fd)) {
    if (drmDropMaster(drm->fd) < 0)
      LOG_WARN("drmDropMaster: %s\n", strerror(errno));
  }

  if (release_device) {
    release_drm_buffers(drm);
    close_card_fd(seat, drm->fd, drm->dev_id);
    drm->fd = -1;
    drm->dev_id = -1;
  }

  return 0;
}

int drm_resume(DrmState *drm, Seat *seat) {
  if (!drm)
    return -EINVAL;

  if (drm->fd < 0) {
    if (!drm->card_path[0])
      return -ENODEV;
    int dev_id = -1;
    int fd = open_card_fd(seat, drm->card_path, &dev_id);
    if (fd < 0)
      return fd;
    drm->fd = fd;
    drm->dev_id = dev_id;
    int rc = setup_device_state(drm);
    if (rc < 0) {
      release_drm_buffers(drm);
      close_card_fd(seat, drm->fd, drm->dev_id);
      drm->fd = -1;
      drm->dev_id = -1;
      return rc;
    }
    return 0;
  }

  if (!drmIsMaster(drm->fd)) {
    if (drmSetMaster(drm->fd) < 0)
      return (errno != 0) ? -errno : -EACCES;
  }

  drm_clear_planes(drm);
  if (drmModeSetCrtc(drm->fd, drm->crtc_id, drm->fb_id, 0, 0, &drm->conn_id, 1,
                     &drm->mode) < 0) {
    return (errno != 0) ? -errno : -EIO;
  }
  return 0;
}

void drm_present(const DrmState *drm) {
  if (!drm || !drm->framebuffer || !drm->back_buffer || drm->size == 0)
    return;
  memcpy(drm->framebuffer, drm->back_buffer, drm->size);
}
