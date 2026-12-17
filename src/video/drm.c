#define _POSIX_C_SOURCE 200809L
#include "drm.h"

#include "../core/log.h"

#include <drm_fourcc.h>
#include <drm_mode.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static uint64_t monotonic_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000U + (uint64_t)(ts.tv_nsec / 1000000L);
}

static uint32_t find_prop_id(int fd, uint32_t obj_id, uint32_t obj_type,
                             const char *name) {
  drmModeObjectProperties *props =
      drmModeObjectGetProperties(fd, obj_id, obj_type);
  if (!props)
    return 0;

  uint32_t found = 0;
  for (uint32_t i = 0; i < props->count_props && found == 0; i++) {
    drmModePropertyRes *prop = drmModeGetProperty(fd, props->props[i]);
    if (!prop)
      continue;
    if (strcmp(prop->name, name) == 0)
      found = prop->prop_id;
    drmModeFreeProperty(prop);
  }
  drmModeFreeObjectProperties(props);
  return found;
}

static int get_plane_type(int fd, uint32_t plane_id, uint64_t *out_type) {
  drmModeObjectProperties *props =
      drmModeObjectGetProperties(fd, plane_id, DRM_MODE_OBJECT_PLANE);
  if (!props)
    return -1;

  int rc = -ENOENT;
  for (uint32_t i = 0; i < props->count_props; i++) {
    drmModePropertyRes *prop = drmModeGetProperty(fd, props->props[i]);
    if (!prop)
      continue;
    if (strcmp(prop->name, "type") == 0) {
      *out_type = props->prop_values[i];
      rc = 0;
      drmModeFreeProperty(prop);
      break;
    }
    drmModeFreeProperty(prop);
  }
  drmModeFreeObjectProperties(props);
  return rc;
}

static const drmModeModeInfo *pick_mode(const drmModeConnector *conn) {
  if (!conn || conn->count_modes <= 0)
    return NULL;

  for (int i = 0; i < conn->count_modes; i++) {
    if (conn->modes[i].type & DRM_MODE_TYPE_PREFERRED)
      return &conn->modes[i];
  }

  int best = 0;
  uint32_t best_area =
      (uint32_t)conn->modes[0].hdisplay * (uint32_t)conn->modes[0].vdisplay;
  for (int i = 1; i < conn->count_modes; i++) {
    uint32_t area =
        (uint32_t)conn->modes[i].hdisplay * (uint32_t)conn->modes[i].vdisplay;
    if (area > best_area) {
      best_area = area;
      best = i;
    }
  }
  return &conn->modes[best];
}

static int find_crtc_for_connector(int fd, const drmModeRes *res,
                                   const drmModeConnector *conn,
                                   uint32_t *out_crtc_id,
                                   uint32_t *out_crtc_index) {
  if (!conn || conn->count_encoders <= 0)
    return -ENOENT;

  /* Prefer the encoder/CRTC already bound to this connector if valid. */
  if (conn->encoder_id != 0) {
    drmModeEncoder *enc = drmModeGetEncoder(fd, conn->encoder_id);
    if (enc) {
      if (enc->crtc_id != 0) {
        for (int c = 0; c < res->count_crtcs; c++) {
          if (res->crtcs[c] == enc->crtc_id &&
              (enc->possible_crtcs & (1U << (unsigned)c)) != 0) {
            *out_crtc_id = res->crtcs[c];
            *out_crtc_index = (uint32_t)c;
            drmModeFreeEncoder(enc);
            return 0;
          }
        }
      }
      drmModeFreeEncoder(enc);
    }
  }

  for (int e = 0; e < conn->count_encoders; e++) {
    drmModeEncoder *enc = drmModeGetEncoder(fd, conn->encoders[e]);
    if (!enc)
      continue;
    for (int c = 0; c < res->count_crtcs; c++) {
      if ((enc->possible_crtcs & (1U << (unsigned)c)) != 0) {
        *out_crtc_id = res->crtcs[c];
        *out_crtc_index = (uint32_t)c;
        drmModeFreeEncoder(enc);
        return 0;
      }
    }
    drmModeFreeEncoder(enc);
  }

  return -ENOENT;
}

static uint32_t find_primary_plane(int fd, uint32_t crtc_index) {
  drmModePlaneRes *pres = drmModeGetPlaneResources(fd);
  if (!pres)
    return 0;

  uint32_t found = 0;
  for (uint32_t i = 0; i < pres->count_planes && found == 0; i++) {
    drmModePlane *p = drmModeGetPlane(fd, pres->planes[i]);
    if (!p)
      continue;
    if ((p->possible_crtcs & (1U << crtc_index)) != 0) {
      uint64_t ptype = 0;
      if (get_plane_type(fd, p->plane_id, &ptype) == 0 &&
          ptype == DRM_PLANE_TYPE_PRIMARY) {
        found = p->plane_id;
      }
    }
    drmModeFreePlane(p);
  }
  drmModeFreePlaneResources(pres);
  return found;
}

static void probe_atomic_props(DrmState *drm) {
  drm->atomic_supported = false;

  if (drm->primary_plane_id == 0)
    return;
  if (drmSetClientCap(drm->fd, DRM_CLIENT_CAP_ATOMIC, 1) != 0)
    return;

  drm->conn_crtc_id_prop =
      find_prop_id(drm->fd, drm->conn_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID");
  drm->crtc_mode_id_prop =
      find_prop_id(drm->fd, drm->crtc_id, DRM_MODE_OBJECT_CRTC, "MODE_ID");
  drm->crtc_active_prop =
      find_prop_id(drm->fd, drm->crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE");

  uint32_t pid = drm->primary_plane_id;
  drm->plane_fb_id_prop =
      find_prop_id(drm->fd, pid, DRM_MODE_OBJECT_PLANE, "FB_ID");
  drm->plane_crtc_id_prop =
      find_prop_id(drm->fd, pid, DRM_MODE_OBJECT_PLANE, "CRTC_ID");
  drm->plane_src_x_prop =
      find_prop_id(drm->fd, pid, DRM_MODE_OBJECT_PLANE, "SRC_X");
  drm->plane_src_y_prop =
      find_prop_id(drm->fd, pid, DRM_MODE_OBJECT_PLANE, "SRC_Y");
  drm->plane_src_w_prop =
      find_prop_id(drm->fd, pid, DRM_MODE_OBJECT_PLANE, "SRC_W");
  drm->plane_src_h_prop =
      find_prop_id(drm->fd, pid, DRM_MODE_OBJECT_PLANE, "SRC_H");
  drm->plane_crtc_x_prop =
      find_prop_id(drm->fd, pid, DRM_MODE_OBJECT_PLANE, "CRTC_X");
  drm->plane_crtc_y_prop =
      find_prop_id(drm->fd, pid, DRM_MODE_OBJECT_PLANE, "CRTC_Y");
  drm->plane_crtc_w_prop =
      find_prop_id(drm->fd, pid, DRM_MODE_OBJECT_PLANE, "CRTC_W");
  drm->plane_crtc_h_prop =
      find_prop_id(drm->fd, pid, DRM_MODE_OBJECT_PLANE, "CRTC_H");
  drm->plane_damage_clips_prop =
      find_prop_id(drm->fd, pid, DRM_MODE_OBJECT_PLANE, "FB_DAMAGE_CLIPS");

  if (drm->conn_crtc_id_prop && drm->crtc_mode_id_prop &&
      drm->crtc_active_prop && drm->plane_fb_id_prop &&
      drm->plane_crtc_id_prop && drm->plane_src_x_prop &&
      drm->plane_src_y_prop && drm->plane_src_w_prop &&
      drm->plane_src_h_prop && drm->plane_crtc_x_prop &&
      drm->plane_crtc_y_prop && drm->plane_crtc_w_prop &&
      drm->plane_crtc_h_prop) {
    drm->atomic_supported = true;
  }
}

static int create_dumb_buffer(int fd, uint32_t width, uint32_t height,
                              DrmBuffer *buf) {
  memset(buf, 0, sizeof(*buf));

  struct drm_mode_create_dumb creq = {
      .width = width,
      .height = height,
      .bpp = 32,
  };
  if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0)
    return -errno;

  buf->handle = creq.handle;
  buf->pitch = creq.pitch;
  buf->size = creq.size;

  uint32_t handles[4] = {buf->handle, 0, 0, 0};
  uint32_t pitches[4] = {buf->pitch, 0, 0, 0};
  uint32_t offsets[4] = {0, 0, 0, 0};
  if (drmModeAddFB2(fd, width, height, DRM_FORMAT_XRGB8888, handles, pitches,
                    offsets, &buf->fb_id, 0) != 0) {
    if (drmModeAddFB(fd, width, height, 24, 32, buf->pitch, buf->handle,
                     &buf->fb_id) != 0) {
      int err = -errno;
      struct drm_mode_destroy_dumb dreq = {.handle = buf->handle};
      drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
      memset(buf, 0, sizeof(*buf));
      return err < 0 ? err : -EIO;
    }
  }

  struct drm_mode_map_dumb mreq = {.handle = buf->handle};
  if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) {
    int err = -errno;
    drmModeRmFB(fd, buf->fb_id);
    struct drm_mode_destroy_dumb dreq = {.handle = buf->handle};
    drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
    memset(buf, 0, sizeof(*buf));
    return err < 0 ? err : -EIO;
  }

  void *map = mmap(NULL, (size_t)buf->size, PROT_READ | PROT_WRITE, MAP_SHARED,
                   fd, (off_t)mreq.offset);
  if (map == MAP_FAILED) {
    int err = -errno;
    drmModeRmFB(fd, buf->fb_id);
    struct drm_mode_destroy_dumb dreq = {.handle = buf->handle};
    drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
    memset(buf, 0, sizeof(*buf));
    return err < 0 ? err : -EIO;
  }

  buf->map = (uint32_t *)map;
  memset(buf->map, 0, (size_t)buf->size);
  return 0;
}

static void destroy_dumb_buffer(int fd, DrmBuffer *buf) {
  if (!buf || fd < 0)
    return;
  if (buf->map && buf->map != MAP_FAILED && buf->size > 0)
    munmap(buf->map, (size_t)buf->size);
  if (buf->fb_id != 0)
    drmModeRmFB(fd, buf->fb_id);
  if (buf->handle != 0) {
    struct drm_mode_destroy_dumb dreq = {.handle = buf->handle};
    drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
  }
  memset(buf, 0, sizeof(*buf));
}

static int atomic_add_modeset_props(DrmState *drm, drmModeAtomicReq *req,
                                    uint32_t fb_id) {
  if (drm->mode_blob_id != 0) {
    drmModeDestroyPropertyBlob(drm->fd, drm->mode_blob_id);
    drm->mode_blob_id = 0;
  }
  if (drmModeCreatePropertyBlob(drm->fd, &drm->mode, sizeof(drm->mode),
                                &drm->mode_blob_id) != 0)
    return -errno;

  int rc = 0;
  rc |= drmModeAtomicAddProperty(req, drm->conn_id, drm->conn_crtc_id_prop,
                                 drm->crtc_id) < 0;
  rc |= drmModeAtomicAddProperty(req, drm->crtc_id, drm->crtc_mode_id_prop,
                                 drm->mode_blob_id) < 0;
  rc |= drmModeAtomicAddProperty(req, drm->crtc_id, drm->crtc_active_prop, 1) <
        0;

  rc |= drmModeAtomicAddProperty(req, drm->primary_plane_id,
                                 drm->plane_fb_id_prop, fb_id) < 0;
  rc |= drmModeAtomicAddProperty(req, drm->primary_plane_id,
                                 drm->plane_crtc_id_prop, drm->crtc_id) < 0;
  rc |= drmModeAtomicAddProperty(req, drm->primary_plane_id,
                                 drm->plane_src_x_prop, 0) < 0;
  rc |= drmModeAtomicAddProperty(req, drm->primary_plane_id,
                                 drm->plane_src_y_prop, 0) < 0;
  rc |= drmModeAtomicAddProperty(req, drm->primary_plane_id,
                                 drm->plane_src_w_prop,
                                 ((uint64_t)drm->width) << 16) < 0;
  rc |= drmModeAtomicAddProperty(req, drm->primary_plane_id,
                                 drm->plane_src_h_prop,
                                 ((uint64_t)drm->height) << 16) < 0;
  rc |= drmModeAtomicAddProperty(req, drm->primary_plane_id,
                                 drm->plane_crtc_x_prop, 0) < 0;
  rc |= drmModeAtomicAddProperty(req, drm->primary_plane_id,
                                 drm->plane_crtc_y_prop, 0) < 0;
  rc |= drmModeAtomicAddProperty(req, drm->primary_plane_id,
                                 drm->plane_crtc_w_prop, drm->width) < 0;
  rc |= drmModeAtomicAddProperty(req, drm->primary_plane_id,
                                 drm->plane_crtc_h_prop, drm->height) < 0;
  return rc ? -EINVAL : 0;
}

static int drm_modeset_sync(DrmState *drm, uint32_t fb_id) {
  if (drm->atomic_supported) {
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    if (!req)
      return -ENOMEM;

    int rc = atomic_add_modeset_props(drm, req, fb_id);
    if (rc == 0) {
      rc = drmModeAtomicCommit(drm->fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET,
                               NULL);
      if (rc != 0)
        rc = -errno;
    }
    drmModeAtomicFree(req);
    if (rc == 0) {
      drm->mode_dirty = false;
      return 0;
    }
    LOG_WARN("Atomic modeset failed (%s), falling back to legacy SetCrtc.\n",
             strerror(-rc));
    drm->atomic_supported = false;
  }

  if (drmModeSetCrtc(drm->fd, drm->crtc_id, fb_id, 0, 0, &drm->conn_id, 1,
                     &drm->mode) != 0) {
    return -errno;
  }
  drm->mode_dirty = false;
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

static void on_pflip_wait_only(int fd, unsigned int sequence,
                                unsigned int tv_sec, unsigned int tv_usec,
                                unsigned int crtc_id, void *userdata) {
  (void)fd;
  (void)sequence;
  (void)tv_sec;
  (void)tv_usec;

  DrmState *drm = userdata;
  if (!drm)
    return;
  if (crtc_id != 0 && crtc_id != drm->crtc_id)
    return;
  drm->pflip_pending = false;
}

static void on_pflip_event(int fd, unsigned int sequence, unsigned int tv_sec,
                           unsigned int tv_usec, unsigned int crtc_id,
                           void *userdata) {
  (void)fd;
  (void)sequence;
  (void)tv_sec;
  (void)tv_usec;

  DrmState *drm = userdata;
  if (!drm)
    return;
  if (crtc_id != 0 && crtc_id != drm->crtc_id)
    return;

  drm->pflip_pending = false;
  if (drm->pflip_cb)
    drm->pflip_cb(drm->pflip_userdata);
}

static void on_drm_fd(int fd, uint32_t events, void *userdata) {
  (void)fd;
  DrmState *drm = userdata;
  if (!drm || drm->fd < 0)
    return;
  if (!(events & EPOLLIN))
    return;

  drmEventContext ev = {
      .version = 3,
      .page_flip_handler2 = on_pflip_event,
  };
  drmHandleEvent(drm->fd, &ev);
}

static int open_card_node(DrmState *drm, Seat *seat) {
  for (int i = 0; i < 64; i++) {
    char path[64];
    snprintf(path, sizeof(path), "/dev/dri/card%d", i);

    int dev_id = -1;
    int fd = open_card_fd(seat, path, &dev_id);
    if (fd < 0)
      continue;

    uint64_t dumb_cap = 0;
    if (drmGetCap(fd, DRM_CAP_DUMB_BUFFER, &dumb_cap) != 0 || dumb_cap == 0) {
      close_card_fd(seat, fd, dev_id);
      continue;
    }

    drmModeRes *res = drmModeGetResources(fd);
    if (!res) {
      close_card_fd(seat, fd, dev_id);
      continue;
    }

    bool usable = false;
    for (int c = 0; c < res->count_connectors && !usable; c++) {
      drmModeConnector *conn = drmModeGetConnector(fd, res->connectors[c]);
      if (!conn)
        continue;
      if (conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0) {
        uint32_t dummy_crtc = 0;
        uint32_t dummy_idx = 0;
        if (pick_mode(conn) &&
            find_crtc_for_connector(fd, res, conn, &dummy_crtc, &dummy_idx) ==
                0) {
          usable = true;
        }
      }
      drmModeFreeConnector(conn);
    }
    drmModeFreeResources(res);

    if (usable) {
      drm->fd = fd;
      drm->seat_dev_id = dev_id;
      snprintf(drm->card_path, sizeof(drm->card_path), "%s", path);
      return 0;
    }

    close_card_fd(seat, fd, dev_id);
  }
  return -ENODEV;
}

static void paint_ibeam_cursor(uint32_t *px, uint32_t stride_px, uint32_t w,
                               uint32_t h, int32_t hot_x, int32_t hot_y) {
  /* 9x19 I-beam centered at (hot_x=4, hot_y=9): dark 1px outline + Nord #ECEFF4 core */
  static const char *glyph[19] = {
      "ooooooooo",
      "oWWWWWWWo",
      "oooWWoooo",
      "  oWWo   ",
      "  oWWo   ",
      "  oWWo   ",
      "  oWWo   ",
      "  oWWo   ",
      "  oWWo   ",
      "  oWWo   ",
      "  oWWo   ",
      "  oWWo   ",
      "  oWWo   ",
      "  oWWo   ",
      "  oWWo   ",
      "  oWWo   ",
      "oooWWoooo",
      "oWWWWWWWo",
      "ooooooooo",
  };
  (void)hot_x;
  (void)hot_y;
  for (uint32_t y = 0; y < 19U && y < h; y++) {
    for (uint32_t x = 0; x < 9U && x < w; x++) {
      char c = glyph[y][x];
      if (c == 'o')
        px[y * stride_px + x] = 0xFF1E222AU;
      else if (c == 'W')
        px[y * stride_px + x] = 0xFFECEFF4U;
    }
  }
}

static void init_hw_cursor(DrmState *drm) {
  drm->hw_cursor_ok = false;
  drm->hw_cursor_visible = false;
  if (!drm || drm->fd < 0)
    return;

  uint64_t cw = 64, ch = 64;
  (void)drmGetCap(drm->fd, DRM_CAP_CURSOR_WIDTH, &cw);
  (void)drmGetCap(drm->fd, DRM_CAP_CURSOR_HEIGHT, &ch);
  if (cw < 16U)
    cw = 64U;
  if (ch < 24U)
    ch = 64U;
  if (cw > 256U)
    cw = 256U;
  if (ch > 256U)
    ch = 256U;

  struct drm_mode_create_dumb creq = {
      .width = (uint32_t)cw,
      .height = (uint32_t)ch,
      .bpp = 32,
  };
  if (drmIoctl(drm->fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0)
    return;

  DrmBuffer *cb = &drm->cursor_buf;
  memset(cb, 0, sizeof(*cb));
  cb->handle = creq.handle;
  cb->pitch = creq.pitch;
  cb->size = creq.size;

  struct drm_mode_map_dumb mreq = {.handle = cb->handle};
  if (drmIoctl(drm->fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) {
    destroy_dumb_buffer(drm->fd, cb);
    return;
  }

  void *map = mmap(NULL, (size_t)cb->size, PROT_READ | PROT_WRITE, MAP_SHARED,
                   drm->fd, (off_t)mreq.offset);
  if (map == MAP_FAILED) {
    destroy_dumb_buffer(drm->fd, cb);
    return;
  }

  cb->map = (uint32_t *)map;
  memset(cb->map, 0, (size_t)cb->size);
  drm->cursor_w = (uint32_t)cw;
  drm->cursor_h = (uint32_t)ch;
  drm->cursor_hot_x = 4;
  drm->cursor_hot_y = 9;
  paint_ibeam_cursor(cb->map, cb->pitch / 4U, drm->cursor_w, drm->cursor_h,
                     drm->cursor_hot_x, drm->cursor_hot_y);

  if (drmModeSetCursor2(drm->fd, drm->crtc_id, cb->handle, drm->cursor_w,
                        drm->cursor_h, drm->cursor_hot_x,
                        drm->cursor_hot_y) == 0) {
    drmModeSetCursor2(drm->fd, drm->crtc_id, 0, 0, 0, 0, 0);
    drm->hw_cursor_ok = true;
    LOG_INFO("DRM hardware cursor enabled (%ux%u)\n", drm->cursor_w,
             drm->cursor_h);
  } else {
    destroy_dumb_buffer(drm->fd, cb);
    LOG_INFO("DRM hardware cursor unavailable; using software pointer fallback\n");
  }
}

static void release_device_state(DrmState *drm) {
  if (!drm)
    return;

  if (drm->eloop && drm->eloop_fd) {
    eloop_del_fd(drm->eloop, drm->eloop_fd);
    drm->eloop_fd = NULL;
  }

  if (drm->fd >= 0) {
    if (drm->pflip_pending)
      drm_wait_pflip(drm, 100);
    drm->pflip_pending = false;

    if (drm->hw_cursor_visible)
      drmModeSetCursor2(drm->fd, drm->crtc_id, 0, 0, 0, 0, 0);
    drm->hw_cursor_visible = false;
    drm->hw_cursor_ok = false;
    destroy_dumb_buffer(drm->fd, &drm->cursor_buf);

    if (drm->mode_blob_id != 0) {
      drmModeDestroyPropertyBlob(drm->fd, drm->mode_blob_id);
      drm->mode_blob_id = 0;
    }

    destroy_dumb_buffer(drm->fd, &drm->bufs[0]);
    destroy_dumb_buffer(drm->fd, &drm->bufs[1]);
  }

  if (drm->saved_crtc) {
    drmModeFreeCrtc(drm->saved_crtc);
    drm->saved_crtc = NULL;
  }
  drm->atomic_supported = false;
}

static int setup_device_state(DrmState *drm) {
  drmModeRes *res = drmModeGetResources(drm->fd);
  if (!res)
    return -errno;

  drmModeConnector *chosen_conn = NULL;
  uint32_t chosen_crtc = 0;
  uint32_t chosen_crtc_idx = 0;
  const drmModeModeInfo *chosen_mode = NULL;

  for (int c = 0; c < res->count_connectors; c++) {
    drmModeConnector *conn = drmModeGetConnector(drm->fd, res->connectors[c]);
    if (!conn)
      continue;
    if (conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0) {
      const drmModeModeInfo *m = pick_mode(conn);
      if (m && find_crtc_for_connector(drm->fd, res, conn, &chosen_crtc,
                                       &chosen_crtc_idx) == 0) {
        chosen_conn = conn;
        chosen_mode = m;
        break;
      }
    }
    drmModeFreeConnector(conn);
  }

  drmModeFreeResources(res);
  if (!chosen_conn)
    return -ENODEV;

  drm->conn_id = chosen_conn->connector_id;
  drm->crtc_id = chosen_crtc;
  drm->crtc_index = chosen_crtc_idx;
  drm->mode = *chosen_mode;
  drm->width = chosen_mode->hdisplay;
  drm->height = chosen_mode->vdisplay;
  drmModeFreeConnector(chosen_conn);

  drmSetClientCap(drm->fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
  drm->primary_plane_id = find_primary_plane(drm->fd, drm->crtc_index);
  probe_atomic_props(drm);
  drm->conn_dpms_prop =
      find_prop_id(drm->fd, drm->conn_id, DRM_MODE_OBJECT_CONNECTOR, "DPMS");
  drm->dpms_off = false;

  drm->saved_crtc = drmModeGetCrtc(drm->fd, drm->crtc_id);

  for (int i = 0; i < 2; i++) {
    int rc = create_dumb_buffer(drm->fd, drm->width, drm->height,
                                &drm->bufs[i]);
    if (rc < 0)
      return rc;
  }

  drm->front_buf = 0;
  drm->pflip_pending = false;
  drm_clear_planes(drm);

  int rc = drm_modeset_sync(drm, drm->bufs[drm->front_buf].fb_id);
  if (rc < 0)
    return rc;

  init_hw_cursor(drm);

  if (drm->eloop && !drm->eloop_fd) {
    drm->eloop_fd =
        eloop_add_fd(drm->eloop, drm->fd, EPOLLIN, on_drm_fd, drm);
    if (!drm->eloop_fd)
      LOG_WARN("Failed to watch DRM FD on Eloop\n");
  }

  LOG_INFO("DRM double-buffered %s (%ux%u, pitch=%u, atomic=%s, damage=%s)\n",
           drm->card_path, drm->width, drm->height, drm->bufs[0].pitch,
           drm->atomic_supported ? "yes" : "no",
           (drm->atomic_supported && drm->plane_damage_clips_prop) ? "yes"
                                                                  : "no");
  return 0;
}

int drm_clear_planes(DrmState *drm) {
  if (!drm || drm->fd < 0)
    return -EINVAL;

  drmModeSetCursor(drm->fd, drm->crtc_id, 0, 0, 0);
  drm->hw_cursor_visible = false;

  drmModePlaneRes *pres = drmModeGetPlaneResources(drm->fd);
  if (!pres)
    return 0;

  drmModeAtomicReq *req = drm->atomic_supported ? drmModeAtomicAlloc() : NULL;
  bool any_atomic = false;

  for (uint32_t i = 0; i < pres->count_planes; i++) {
    drmModePlane *p = drmModeGetPlane(drm->fd, pres->planes[i]);
    if (!p)
      continue;
    bool matches_crtc = (p->possible_crtcs & (1U << drm->crtc_index)) != 0;
    uint32_t pid = p->plane_id;
    drmModeFreePlane(p);

    if (!matches_crtc || pid == drm->primary_plane_id)
      continue;

    uint64_t ptype = 0;
    if (get_plane_type(drm->fd, pid, &ptype) == 0 &&
        (ptype == DRM_PLANE_TYPE_CURSOR || ptype == DRM_PLANE_TYPE_OVERLAY)) {
      if (req) {
        uint32_t fb_prop = find_prop_id(drm->fd, pid, DRM_MODE_OBJECT_PLANE,
                                        "FB_ID");
        uint32_t crtc_prop = find_prop_id(drm->fd, pid, DRM_MODE_OBJECT_PLANE,
                                          "CRTC_ID");
        if (fb_prop && crtc_prop) {
          drmModeAtomicAddProperty(req, pid, fb_prop, 0);
          drmModeAtomicAddProperty(req, pid, crtc_prop, 0);
          any_atomic = true;
        }
      } else {
        drmModeSetPlane(drm->fd, pid, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
      }
    }
  }

  if (req) {
    if (any_atomic)
      drmModeAtomicCommit(drm->fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
    drmModeAtomicFree(req);
  }

  drmModeFreePlaneResources(pres);
  return 0;
}

int drm_init(DrmState *drm, Seat *seat, Eloop *el, DrmPflipCb pflip_cb,
             void *userdata) {
  if (!drm)
    return -EINVAL;
  memset(drm, 0, sizeof(*drm));
  drm->fd = -1;
  drm->seat_dev_id = -1;
  drm->eloop = el;
  drm->pflip_cb = pflip_cb;
  drm->pflip_userdata = userdata;

  int rc = open_card_node(drm, seat);
  if (rc < 0) {
    LOG_ERR("No connected DRM device with dumb buffer support found.\n");
    return rc;
  }

  if (!drmIsMaster(drm->fd)) {
    if (drmSetMaster(drm->fd) != 0)
      LOG_WARN("drmSetMaster initial warning: %s\n", strerror(errno));
  }

  rc = setup_device_state(drm);
  if (rc < 0) {
    LOG_ERR("DRM device setup failed: %s\n", strerror(-rc));
    release_device_state(drm);
    close_card_fd(seat, drm->fd, drm->seat_dev_id);
    drm->fd = -1;
    drm->seat_dev_id = -1;
    return rc;
  }

  return 0;
}

int drm_wait_pflip(DrmState *drm, int timeout_ms) {
  if (!drm || drm->fd < 0 || !drm->pflip_pending)
    return 0;

  drmEventContext ev = {
      .version = 3,
      .page_flip_handler2 = on_pflip_wait_only,
  };

  uint64_t start = monotonic_ms();
  while (drm->pflip_pending) {
    int rem = timeout_ms;
    if (timeout_ms >= 0) {
      uint64_t elapsed = monotonic_ms() - start;
      if (elapsed >= (uint64_t)timeout_ms)
        return -ETIMEDOUT;
      rem = (int)((uint64_t)timeout_ms - elapsed);
    }

    struct pollfd pfd = {.fd = drm->fd, .events = POLLIN};
    int ret = poll(&pfd, 1, rem);
    if (ret < 0) {
      if (errno == EINTR)
        continue;
      return -errno;
    }
    if (ret == 0)
      return -ETIMEDOUT;

    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
      drm->pflip_pending = false;
      return -EIO;
    }
    if (pfd.revents & POLLIN)
      drmHandleEvent(drm->fd, &ev);
  }
  return 0;
}

int drm_swap(DrmState *drm, const RenderRect *damage, size_t n_damage) {
  if (!drm || drm->fd < 0 || drm->suspended)
    return -EINVAL;
  if (drm->dpms_off)
    return -EAGAIN;
  if (drm->pflip_pending)
    return -EBUSY;

  int next_buf = drm_back_index(drm);
  uint32_t fb_id = drm->bufs[next_buf].fb_id;

  /* Always perform synchronous modeset without NONBLOCK when mode is dirty. */
  if (drm->mode_dirty) {
    int rc = drm_modeset_sync(drm, fb_id);
    if (rc == 0)
      drm->front_buf = next_buf;
    return rc;
  }

  if (drm->atomic_supported) {
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    if (!req)
      return -ENOMEM;

    uint32_t dmg_blob = 0;
    drmModeAtomicAddProperty(req, drm->primary_plane_id, drm->plane_fb_id_prop,
                             fb_id);
    drmModeAtomicAddProperty(req, drm->primary_plane_id,
                             drm->plane_crtc_id_prop, drm->crtc_id);

    if (drm->plane_damage_clips_prop && damage && n_damage > 0) {
      size_t count = n_damage > 64 ? 64 : n_damage;
      struct drm_mode_rect rects[64];
      for (size_t i = 0; i < count; i++) {
        rects[i].x1 = damage[i].x1;
        rects[i].y1 = damage[i].y1;
        rects[i].x2 = damage[i].x2;
        rects[i].y2 = damage[i].y2;
      }
      if (drmModeCreatePropertyBlob(drm->fd, rects, count * sizeof(rects[0]),
                                    &dmg_blob) == 0 &&
          dmg_blob != 0) {
        drmModeAtomicAddProperty(req, drm->primary_plane_id,
                                 drm->plane_damage_clips_prop, dmg_blob);
      }
    }

    int rc = drmModeAtomicCommit(
        drm->fd, req, DRM_MODE_PAGE_FLIP_EVENT | DRM_MODE_ATOMIC_NONBLOCK, drm);
    int err = errno;
    drmModeAtomicFree(req);
    if (dmg_blob != 0)
      drmModeDestroyPropertyBlob(drm->fd, dmg_blob);

    if (rc == 0) {
      drm->front_buf = next_buf;
      drm->pflip_pending = true;
      return 0;
    }

    if (err == EBUSY)
      return -EBUSY;

    LOG_WARN("Atomic commit failed (%s), falling back to legacy PageFlip.\n",
             strerror(err));
    drm->atomic_supported = false;
  }

  if (drmModePageFlip(drm->fd, drm->crtc_id, fb_id, DRM_MODE_PAGE_FLIP_EVENT,
                      drm) == 0) {
    drm->front_buf = next_buf;
    drm->pflip_pending = true;
    return 0;
  }

  if (errno == EBUSY)
    return -EBUSY;

  /* Synchronous fallback for virtual drivers lacking page-flip events. */
  if (drmModeSetCrtc(drm->fd, drm->crtc_id, fb_id, 0, 0, &drm->conn_id, 1,
                     &drm->mode) == 0) {
    drm->front_buf = next_buf;
    return 0;
  }
  return -errno;
}

int drm_suspend(DrmState *drm, Seat *seat, bool release_device) {
  if (!drm || drm->fd < 0)
    return 0;

  drm->suspended = true;
  if (drm->pflip_pending)
    drm_wait_pflip(drm, 100);
  drm->pflip_pending = false;

  if (drmIsMaster(drm->fd)) {
    drm_cursor_update(drm, false, 0, 0);
    drm_clear_planes(drm);
    if (drmDropMaster(drm->fd) < 0)
      LOG_WARN("drmDropMaster: %s\n", strerror(errno));
  }

  if (release_device) {
    release_device_state(drm);
    close_card_fd(seat, drm->fd, drm->seat_dev_id);
    drm->fd = -1;
    drm->seat_dev_id = -1;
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
    drm->seat_dev_id = dev_id;
    drm->suspended = false;

    int rc = setup_device_state(drm);
    if (rc < 0) {
      release_device_state(drm);
      close_card_fd(seat, drm->fd, drm->seat_dev_id);
      drm->fd = -1;
      drm->seat_dev_id = -1;
      drm->suspended = true;
      return rc;
    }
    return 0;
  }

  if (!drmIsMaster(drm->fd)) {
    if (drmSetMaster(drm->fd) != 0)
      return (errno != 0) ? -errno : -EACCES;
  }

  drm->suspended = false;
  drm->mode_dirty = true;
  drm->dpms_off = false;
  drm_clear_planes(drm);
  return drm_modeset_sync(drm, drm->bufs[drm->front_buf].fb_id);
}

int drm_reprobe(DrmState *drm) {
  if (!drm || drm->fd < 0 || drm->suspended)
    return 0;

  drmModeRes *res = drmModeGetResources(drm->fd);
  if (!res)
    return -errno;

  drmModeConnector *chosen_conn = NULL;
  uint32_t chosen_crtc = 0;
  uint32_t chosen_crtc_idx = 0;
  const drmModeModeInfo *chosen_mode = NULL;

  for (int c = 0; c < res->count_connectors; c++) {
    drmModeConnector *conn = drmModeGetConnector(drm->fd, res->connectors[c]);
    if (!conn)
      continue;
    if (conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0) {
      const drmModeModeInfo *m = pick_mode(conn);
      if (m && find_crtc_for_connector(drm->fd, res, conn, &chosen_crtc,
                                       &chosen_crtc_idx) == 0) {
        chosen_conn = conn;
        chosen_mode = m;
        break;
      }
    }
    drmModeFreeConnector(conn);
  }
  drmModeFreeResources(res);

  if (!chosen_conn) {
    LOG_WARN("DRM hotplug: no connected display found.\n");
    return -ENODEV;
  }

  uint32_t new_conn = chosen_conn->connector_id;
  drmModeModeInfo new_mode = *chosen_mode;
  uint32_t new_w = new_mode.hdisplay;
  uint32_t new_h = new_mode.vdisplay;
  drmModeFreeConnector(chosen_conn);

  if (new_conn == drm->conn_id && chosen_crtc == drm->crtc_id &&
      new_w == drm->width && new_h == drm->height &&
      new_mode.vrefresh == drm->mode.vrefresh) {
    return 0;
  }

  DrmBuffer new_bufs[2];
  for (int i = 0; i < 2; i++) {
    int rc = create_dumb_buffer(drm->fd, new_w, new_h, &new_bufs[i]);
    if (rc < 0) {
      if (i == 1)
        destroy_dumb_buffer(drm->fd, &new_bufs[0]);
      LOG_ERR("DRM hotplug dumb buffer alloc failed: %s\n", strerror(-rc));
      return rc;
    }
  }

  if (drm->pflip_pending)
    drm_wait_pflip(drm, 100);
  drm->pflip_pending = false;

  if (drm->hw_cursor_visible)
    drmModeSetCursor2(drm->fd, drm->crtc_id, 0, 0, 0, 0, 0);
  drm->hw_cursor_visible = false;
  drm->hw_cursor_ok = false;
  destroy_dumb_buffer(drm->fd, &drm->cursor_buf);

  destroy_dumb_buffer(drm->fd, &drm->bufs[0]);
  destroy_dumb_buffer(drm->fd, &drm->bufs[1]);
  if (drm->mode_blob_id != 0) {
    drmModeDestroyPropertyBlob(drm->fd, drm->mode_blob_id);
    drm->mode_blob_id = 0;
  }
  if (drm->saved_crtc) {
    drmModeFreeCrtc(drm->saved_crtc);
    drm->saved_crtc = NULL;
  }

  drm->conn_id = new_conn;
  drm->crtc_id = chosen_crtc;
  drm->crtc_index = chosen_crtc_idx;
  drm->mode = new_mode;
  drm->width = new_w;
  drm->height = new_h;
  drm->bufs[0] = new_bufs[0];
  drm->bufs[1] = new_bufs[1];
  drm->front_buf = 0;

  drm->primary_plane_id = find_primary_plane(drm->fd, drm->crtc_index);
  probe_atomic_props(drm);
  drm->conn_dpms_prop =
      find_prop_id(drm->fd, drm->conn_id, DRM_MODE_OBJECT_CONNECTOR, "DPMS");
  drm->saved_crtc = drmModeGetCrtc(drm->fd, drm->crtc_id);
  drm->dpms_off = false;

  drm_clear_planes(drm);
  int rc = drm_modeset_sync(drm, drm->bufs[drm->front_buf].fb_id);
  if (rc < 0) {
    LOG_ERR("DRM hotplug modeset failed: %s\n", strerror(-rc));
    return rc;
  }

  init_hw_cursor(drm);

  LOG_INFO("DRM hotplug applied: conn=%u crtc=%u mode=%ux%u@%uHz\n",
           drm->conn_id, drm->crtc_id, drm->width, drm->height,
           drm->mode.vrefresh);
  return 1;
}

int drm_set_dpms(DrmState *drm, bool on) {
  if (!drm || drm->fd < 0 || drm->suspended)
    return -EINVAL;
  if (drm->dpms_off == !on)
    return 0;

  if (!on && drm->pflip_pending) {
    drm_wait_pflip(drm, 100);
    drm->pflip_pending = false;
  }
  if (!on)
    drm_cursor_update(drm, false, 0, 0);

  if (on) {
    if (drm->conn_dpms_prop != 0 && !drm->atomic_supported) {
      drmModeConnectorSetProperty(drm->fd, drm->conn_id, drm->conn_dpms_prop,
                                  DRM_MODE_DPMS_ON);
    }
    int rc = drm_modeset_sync(drm, drm->bufs[drm->front_buf].fb_id);
    if (rc < 0)
      return rc;
    drm->dpms_off = false;
    LOG_INFO("DPMS display ON\n");
    return 0;
  }

  if (drm->atomic_supported && drm->crtc_active_prop != 0) {
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    if (req) {
      drmModeAtomicAddProperty(req, drm->crtc_id, drm->crtc_active_prop, 0);
      int rc =
          drmModeAtomicCommit(drm->fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
      drmModeAtomicFree(req);
      if (rc == 0) {
        drm->dpms_off = true;
        LOG_INFO("DPMS display OFF (atomic)\n");
        return 0;
      }
    }
  }

  if (drm->conn_dpms_prop != 0) {
    if (drmModeConnectorSetProperty(drm->fd, drm->conn_id, drm->conn_dpms_prop,
                                    DRM_MODE_DPMS_OFF) == 0) {
      drm->dpms_off = true;
      LOG_INFO("DPMS display OFF (legacy)\n");
      return 0;
    }
    return -errno;
  }

  return -ENOTSUP;
}

bool drm_has_hw_cursor(const DrmState *drm) {
  return drm && drm->hw_cursor_ok;
}

int drm_cursor_update(DrmState *drm, bool visible, int x, int y) {
  if (!drm || drm->fd < 0 || drm->suspended || drm->dpms_off)
    return visible ? -EAGAIN : 0;
  if (!drm->hw_cursor_ok)
    return visible ? -ENOTSUP : 0;

  if (!visible) {
    if (drm->hw_cursor_visible) {
      drmModeSetCursor2(drm->fd, drm->crtc_id, 0, 0, 0, 0, 0);
      drm->hw_cursor_visible = false;
    }
    return 0;
  }

  if (!drm->hw_cursor_visible) {
    if (drmModeSetCursor2(drm->fd, drm->crtc_id, drm->cursor_buf.handle,
                          drm->cursor_w, drm->cursor_h, drm->cursor_hot_x,
                          drm->cursor_hot_y) != 0) {
      drm->hw_cursor_ok = false;
      destroy_dumb_buffer(drm->fd, &drm->cursor_buf);
      return -ENOTSUP;
    }
    drm->hw_cursor_visible = true;
  }

  if (drmModeMoveCursor(drm->fd, drm->crtc_id, x, y) != 0)
    return -errno;
  return 0;
}

void drm_destroy(DrmState *drm, Seat *seat) {
  if (!drm)
    return;

  if (drm->fd >= 0) {
    if (drm->pflip_pending)
      drm_wait_pflip(drm, 100);
    drm->pflip_pending = false;

    if (drm->saved_crtc && drmIsMaster(drm->fd) &&
        drm->saved_crtc->buffer_id != 0) {
      drmModeSetCrtc(drm->fd, drm->saved_crtc->crtc_id,
                     drm->saved_crtc->buffer_id, drm->saved_crtc->x,
                     drm->saved_crtc->y, &drm->conn_id, 1,
                     &drm->saved_crtc->mode);
    }

    release_device_state(drm);

    if (drmIsMaster(drm->fd))
      drmDropMaster(drm->fd);

    close_card_fd(seat, drm->fd, drm->seat_dev_id);
    drm->fd = -1;
    drm->seat_dev_id = -1;
  } else {
    release_device_state(drm);
  }
}
