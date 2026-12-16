#ifndef OPALTERM_SYS_SEAT_H
#define OPALTERM_SYS_SEAT_H

#include "core/eloop.h"

#include <stdbool.h>

typedef struct Seat Seat;

typedef void (*seat_state_cb)(void *userdata);

Seat *seat_create(Eloop *el, seat_state_cb on_enable, seat_state_cb on_disable,
                  void *userdata);
void seat_destroy(Seat *seat);

int seat_open_device(Seat *seat, const char *path, int *out_dev_id);
void seat_close_device(Seat *seat, int fd, int dev_id);

int seat_switch_vt(Seat *seat, int vt_num);

void seat_suspend_for_gui(Seat *seat);
int seat_try_resume_from_gui(Seat *seat);
bool seat_is_gui_suspended(const Seat *seat);
bool seat_is_active(const Seat *seat);
const char *seat_name(const Seat *seat);

#endif /* OPALTERM_SYS_SEAT_H */
