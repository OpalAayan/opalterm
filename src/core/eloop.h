#ifndef OPALTERM_CORE_ELOOP_H
#define OPALTERM_CORE_ELOOP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/epoll.h>
#include <sys/types.h>

typedef struct Eloop Eloop;
typedef struct EloopSource EloopSource;
typedef struct EloopTimer EloopTimer;

typedef void (*eloop_fd_cb)(int fd, uint32_t events, void *userdata);
typedef void (*eloop_timer_cb)(EloopTimer *timer, uint64_t expirations,
                               void *userdata);
typedef void (*eloop_sig_cb)(int signo, void *userdata);
typedef void (*eloop_child_cb)(pid_t pid, int status, void *userdata);
typedef void (*eloop_post_cb)(void *userdata);

Eloop *eloop_create(void);
void eloop_destroy(Eloop *el);

EloopSource *eloop_add_fd(Eloop *el, int fd, uint32_t events, eloop_fd_cb cb,
                          void *userdata);
int eloop_mod_fd(Eloop *el, EloopSource *src, uint32_t events);
void eloop_del_fd(Eloop *el, EloopSource *src);

EloopTimer *eloop_add_timer(Eloop *el, uint64_t initial_ms,
                            uint64_t interval_ms, eloop_timer_cb cb,
                            void *userdata);
int eloop_timer_update(EloopTimer *timer, uint64_t initial_ms,
                       uint64_t interval_ms);
void eloop_del_timer(Eloop *el, EloopTimer *timer);

int eloop_add_signal(Eloop *el, int signo, eloop_sig_cb cb, void *userdata);
int eloop_ignore_signal(Eloop *el, int signo);
void eloop_set_child_cb(Eloop *el, eloop_child_cb cb, void *userdata);
void eloop_set_post_cb(Eloop *el, eloop_post_cb cb, void *userdata);

int eloop_run(Eloop *el);
int eloop_dispatch_once(Eloop *el, int timeout_ms);
void eloop_stop(Eloop *el);

#endif /* OPALTERM_CORE_ELOOP_H */
