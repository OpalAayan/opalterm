#include "sys/udev_mon.h"

#include "core/log.h"

#include <errno.h>
#include <libudev.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct UdevMon {
  Eloop *el;
  struct udev *udev;
  struct udev_monitor *mon;
  EloopSource *src;
  char seat_name[64];
  udev_input_cb on_input_add;
  udev_input_cb on_input_remove;
  udev_drm_cb on_drm_change;
  void *userdata;
};

static bool device_matches_seat(struct udev_device *dev, const char *seat) {
  const char *dev_seat = udev_device_get_property_value(dev, "ID_SEAT");
  if (!dev_seat || !dev_seat[0])
    dev_seat = "seat0";
  return strcmp(dev_seat, seat) == 0;
}

static bool is_event_devnode(const char *node) {
  return node && strncmp(node, "/dev/input/event", 16) == 0;
}

static void on_udev_event(int fd, uint32_t events, void *userdata) {
  (void)fd;
  UdevMon *m = userdata;
  if (!(events & EPOLLIN))
    return;

  for (;;) {
    struct udev_device *dev = udev_monitor_receive_device(m->mon);
    if (!dev)
      break;

    const char *subsys = udev_device_get_subsystem(dev);
    const char *action = udev_device_get_action(dev);
    const char *node = udev_device_get_devnode(dev);

    if (subsys && action && strcmp(subsys, "input") == 0 &&
        is_event_devnode(node) && device_matches_seat(dev, m->seat_name)) {
      if (strcmp(action, "add") == 0 && m->on_input_add)
        m->on_input_add(node, m->userdata);
      else if (strcmp(action, "remove") == 0 && m->on_input_remove)
        m->on_input_remove(node, m->userdata);
    } else if (subsys && action && strcmp(subsys, "drm") == 0 &&
               strcmp(action, "change") == 0 && m->on_drm_change) {
      const char *hp = udev_device_get_property_value(dev, "HOTPLUG");
      if (!hp || strcmp(hp, "1") == 0)
        m->on_drm_change(m->userdata);
    }

    udev_device_unref(dev);
  }
}

UdevMon *udev_mon_create(Eloop *el, const char *seat_name,
                         udev_input_cb on_input_add,
                         udev_input_cb on_input_remove, void *userdata) {
  if (!el)
    return NULL;

  UdevMon *m = calloc(1, sizeof(*m));
  if (!m)
    return NULL;

  m->el = el;
  m->on_input_add = on_input_add;
  m->on_input_remove = on_input_remove;
  m->userdata = userdata;
  snprintf(m->seat_name, sizeof(m->seat_name), "%s",
           (seat_name && seat_name[0]) ? seat_name : "seat0");

  m->udev = udev_new();
  if (!m->udev) {
    LOG_FATAL("udev_new failed.\n");
    free(m);
    return NULL;
  }

  m->mon = udev_monitor_new_from_netlink(m->udev, "udev");
  if (!m->mon) {
    LOG_FATAL("udev_monitor_new_from_netlink failed.\n");
    udev_unref(m->udev);
    free(m);
    return NULL;
  }

  udev_monitor_filter_add_match_subsystem_devtype(m->mon, "input", NULL);
  udev_monitor_filter_add_match_subsystem_devtype(m->mon, "drm", NULL);
  if (udev_monitor_enable_receiving(m->mon) < 0) {
    LOG_FATAL("udev_monitor_enable_receiving failed.\n");
    udev_mon_destroy(m);
    return NULL;
  }

  int fd = udev_monitor_get_fd(m->mon);
  if (fd < 0) {
    udev_mon_destroy(m);
    return NULL;
  }

  m->src = eloop_add_fd(el, fd, EPOLLIN, on_udev_event, m);
  if (!m->src) {
    udev_mon_destroy(m);
    return NULL;
  }

  return m;
}

void udev_mon_set_drm_cb(UdevMon *mon, udev_drm_cb on_drm_change) {
  if (mon)
    mon->on_drm_change = on_drm_change;
}

void udev_mon_destroy(UdevMon *mon) {
  if (!mon)
    return;
  if (mon->src) {
    eloop_del_fd(mon->el, mon->src);
    mon->src = NULL;
  }
  if (mon->mon) {
    udev_monitor_unref(mon->mon);
    mon->mon = NULL;
  }
  if (mon->udev) {
    udev_unref(mon->udev);
    mon->udev = NULL;
  }
  free(mon);
}

int udev_mon_scan_inputs(UdevMon *mon) {
  if (!mon || !mon->udev)
    return -EINVAL;

  struct udev_enumerate *en = udev_enumerate_new(mon->udev);
  if (!en)
    return -ENOMEM;

  udev_enumerate_add_match_subsystem(en, "input");
  udev_enumerate_scan_devices(en);

  struct udev_list_entry *entry = NULL;
  udev_list_entry_foreach(entry, udev_enumerate_get_list_entry(en)) {
    const char *syspath = udev_list_entry_get_name(entry);
    if (!syspath)
      continue;
    struct udev_device *dev = udev_device_new_from_syspath(mon->udev, syspath);
    if (!dev)
      continue;

    const char *node = udev_device_get_devnode(dev);
    if (is_event_devnode(node) && device_matches_seat(dev, mon->seat_name)) {
      if (mon->on_input_add)
        mon->on_input_add(node, mon->userdata);
    }
    udev_device_unref(dev);
  }

  udev_enumerate_unref(en);
  return 0;
}
