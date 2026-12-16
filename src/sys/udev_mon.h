#ifndef OPALTERM_SYS_UDEV_MON_H
#define OPALTERM_SYS_UDEV_MON_H

#include "core/eloop.h"

typedef struct UdevMon UdevMon;

typedef void (*udev_input_cb)(const char *devnode, void *userdata);

UdevMon *udev_mon_create(Eloop *el, const char *seat_name,
                         udev_input_cb on_input_add,
                         udev_input_cb on_input_remove, void *userdata);
void udev_mon_destroy(UdevMon *mon);

int udev_mon_scan_inputs(UdevMon *mon);

#endif /* OPALTERM_SYS_UDEV_MON_H */
