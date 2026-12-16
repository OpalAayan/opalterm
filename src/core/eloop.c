#include "core/eloop.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>

#define ELOOP_MAX_EVENTS 64
#define ELOOP_MAX_SIGNALS 16

struct EloopSource {
  int fd;
  uint32_t events;
  eloop_fd_cb cb;
  void *userdata;
  bool dead;
  struct EloopSource *next;
};

struct EloopTimer {
  int fd;
  Eloop *el;
  EloopSource *src;
  eloop_timer_cb cb;
  void *userdata;
};

typedef struct {
  int signo;
  eloop_sig_cb cb;
  void *userdata;
} SigEntry;

struct Eloop {
  int epfd;
  int sigfd;
  sigset_t sigmask;
  bool sigmask_saved;
  sigset_t orig_sigmask;
  EloopSource *sig_src;
  SigEntry sig_entries[ELOOP_MAX_SIGNALS];
  size_t sig_count;

  eloop_child_cb child_cb;
  void *child_userdata;

  eloop_post_cb post_cb;
  void *post_userdata;

  EloopSource *sources;
  EloopSource *dead_list;
  bool dispatching;
  bool stop;
};

static void eloop_sweep_dead(Eloop *el) {
  while (el->dead_list) {
    EloopSource *s = el->dead_list;
    el->dead_list = s->next;
    free(s);
  }
}

static void eloop_reap_children(Eloop *el) {
  for (;;) {
    int status = 0;
    pid_t pid = waitpid(-1, &status, WNOHANG);
    if (pid > 0) {
      if (el->child_cb)
        el->child_cb(pid, status, el->child_userdata);
      continue;
    }
    if (pid < 0 && errno == EINTR)
      continue;
    break;
  }
}

static void eloop_sigfd_cb(int fd, uint32_t events, void *userdata) {
  Eloop *el = userdata;
  if (!(events & EPOLLIN))
    return;

  for (;;) {
    struct signalfd_siginfo info;
    ssize_t n = read(fd, &info, sizeof(info));
    if (n < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        break;
      if (errno == EINTR)
        continue;
      break;
    }
    if ((size_t)n != sizeof(info))
      break;

    int signo = (int)info.ssi_signo;
    if (signo == SIGCHLD) {
      eloop_reap_children(el);
      continue;
    }

    for (size_t i = 0; i < el->sig_count; i++) {
      if (el->sig_entries[i].signo == signo && el->sig_entries[i].cb)
        el->sig_entries[i].cb(signo, el->sig_entries[i].userdata);
    }
  }
}

static int eloop_sync_signalfd(Eloop *el) {
  if (sigprocmask(SIG_BLOCK, &el->sigmask, NULL) < 0)
    return -errno;

  if (el->sigfd < 0) {
    int sfd = signalfd(-1, &el->sigmask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (sfd < 0)
      return -errno;
    el->sigfd = sfd;
    el->sig_src = eloop_add_fd(el, sfd, EPOLLIN, eloop_sigfd_cb, el);
    if (!el->sig_src) {
      close(sfd);
      el->sigfd = -1;
      return -ENOMEM;
    }
  } else {
    if (signalfd(el->sigfd, &el->sigmask, SFD_NONBLOCK | SFD_CLOEXEC) < 0)
      return -errno;
  }
  return 0;
}

Eloop *eloop_create(void) {
  Eloop *el = calloc(1, sizeof(*el));
  if (!el)
    return NULL;

  el->epfd = epoll_create1(EPOLL_CLOEXEC);
  if (el->epfd < 0) {
    free(el);
    return NULL;
  }

  el->sigfd = -1;
  sigemptyset(&el->sigmask);
  if (sigprocmask(SIG_SETMASK, NULL, &el->orig_sigmask) == 0)
    el->sigmask_saved = true;

  return el;
}

void eloop_destroy(Eloop *el) {
  if (!el)
    return;

  if (el->sig_src) {
    eloop_del_fd(el, el->sig_src);
    el->sig_src = NULL;
  }
  if (el->sigfd >= 0) {
    close(el->sigfd);
    el->sigfd = -1;
  }

  while (el->sources) {
    EloopSource *s = el->sources;
    el->sources = s->next;
    epoll_ctl(el->epfd, EPOLL_CTL_DEL, s->fd, NULL);
    free(s);
  }
  eloop_sweep_dead(el);

  if (el->sigmask_saved)
    sigprocmask(SIG_SETMASK, &el->orig_sigmask, NULL);

  if (el->epfd >= 0)
    close(el->epfd);
  free(el);
}

EloopSource *eloop_add_fd(Eloop *el, int fd, uint32_t events, eloop_fd_cb cb,
                          void *userdata) {
  if (!el || fd < 0 || !cb)
    return NULL;

  EloopSource *src = calloc(1, sizeof(*src));
  if (!src)
    return NULL;

  src->fd = fd;
  src->events = events;
  src->cb = cb;
  src->userdata = userdata;

  struct epoll_event ev = {
      .events = events,
      .data.ptr = src,
  };
  if (epoll_ctl(el->epfd, EPOLL_CTL_ADD, fd, &ev) < 0) {
    free(src);
    return NULL;
  }

  src->next = el->sources;
  el->sources = src;
  return src;
}

int eloop_mod_fd(Eloop *el, EloopSource *src, uint32_t events) {
  if (!el || !src || src->dead)
    return -EINVAL;

  struct epoll_event ev = {
      .events = events,
      .data.ptr = src,
  };
  if (epoll_ctl(el->epfd, EPOLL_CTL_MOD, src->fd, &ev) < 0)
    return -errno;
  src->events = events;
  return 0;
}

void eloop_del_fd(Eloop *el, EloopSource *src) {
  if (!el || !src || src->dead)
    return;

  epoll_ctl(el->epfd, EPOLL_CTL_DEL, src->fd, NULL);
  src->dead = true;
  src->cb = NULL;

  EloopSource **pp = &el->sources;
  while (*pp) {
    if (*pp == src) {
      *pp = src->next;
      break;
    }
    pp = &(*pp)->next;
  }

  if (el->dispatching) {
    src->next = el->dead_list;
    el->dead_list = src;
  } else {
    free(src);
  }
}

static void eloop_timer_fd_cb(int fd, uint32_t events, void *userdata) {
  EloopTimer *t = userdata;
  if (!(events & EPOLLIN))
    return;

  uint64_t exp = 0;
  ssize_t n = read(fd, &exp, sizeof(exp));
  if (n == (ssize_t)sizeof(exp) && t->cb)
    t->cb(t, exp, t->userdata);
}

static void ms_to_timespec(uint64_t ms, struct timespec *ts) {
  ts->tv_sec = (time_t)(ms / 1000);
  ts->tv_nsec = (long)((ms % 1000) * 1000000ULL);
}

EloopTimer *eloop_add_timer(Eloop *el, uint64_t initial_ms,
                            uint64_t interval_ms, eloop_timer_cb cb,
                            void *userdata) {
  if (!el || !cb)
    return NULL;

  int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
  if (tfd < 0)
    return NULL;

  struct itimerspec its;
  memset(&its, 0, sizeof(its));
  ms_to_timespec(initial_ms, &its.it_value);
  ms_to_timespec(interval_ms, &its.it_interval);

  if (timerfd_settime(tfd, 0, &its, NULL) < 0) {
    close(tfd);
    return NULL;
  }

  EloopTimer *t = calloc(1, sizeof(*t));
  if (!t) {
    close(tfd);
    return NULL;
  }
  t->fd = tfd;
  t->el = el;
  t->cb = cb;
  t->userdata = userdata;

  t->src = eloop_add_fd(el, tfd, EPOLLIN, eloop_timer_fd_cb, t);
  if (!t->src) {
    close(tfd);
    free(t);
    return NULL;
  }

  return t;
}

int eloop_timer_update(EloopTimer *timer, uint64_t initial_ms,
                       uint64_t interval_ms) {
  if (!timer || timer->fd < 0)
    return -EINVAL;

  struct itimerspec its;
  memset(&its, 0, sizeof(its));
  ms_to_timespec(initial_ms, &its.it_value);
  ms_to_timespec(interval_ms, &its.it_interval);

  if (timerfd_settime(timer->fd, 0, &its, NULL) < 0)
    return -errno;

  if (initial_ms == 0) {
    uint64_t exp = 0;
    while (read(timer->fd, &exp, sizeof(exp)) > 0) {
    }
  }
  return 0;
}

void eloop_del_timer(Eloop *el, EloopTimer *timer) {
  if (!el || !timer)
    return;
  if (timer->src) {
    eloop_del_fd(el, timer->src);
    timer->src = NULL;
  }
  if (timer->fd >= 0) {
    close(timer->fd);
    timer->fd = -1;
  }
  free(timer);
}

int eloop_add_signal(Eloop *el, int signo, eloop_sig_cb cb, void *userdata) {
  if (!el || signo <= 0 || !cb)
    return -EINVAL;
  if (el->sig_count >= ELOOP_MAX_SIGNALS)
    return -ENOSPC;

  sigaddset(&el->sigmask, signo);
  int err = eloop_sync_signalfd(el);
  if (err < 0)
    return err;

  el->sig_entries[el->sig_count++] = (SigEntry){
      .signo = signo,
      .cb = cb,
      .userdata = userdata,
  };
  return 0;
}

int eloop_ignore_signal(Eloop *el, int signo) {
  if (!el || signo <= 0)
    return -EINVAL;
  sigaddset(&el->sigmask, signo);
  return eloop_sync_signalfd(el);
}

void eloop_set_child_cb(Eloop *el, eloop_child_cb cb, void *userdata) {
  if (!el)
    return;
  el->child_cb = cb;
  el->child_userdata = userdata;
  if (cb) {
    sigaddset(&el->sigmask, SIGCHLD);
    eloop_sync_signalfd(el);
  }
}

void eloop_set_post_cb(Eloop *el, eloop_post_cb cb, void *userdata) {
  if (!el)
    return;
  el->post_cb = cb;
  el->post_userdata = userdata;
}

int eloop_dispatch_once(Eloop *el, int timeout_ms) {
  if (!el)
    return -EINVAL;

  struct epoll_event events[ELOOP_MAX_EVENTS];
  int n;
  do {
    n = epoll_wait(el->epfd, events, ELOOP_MAX_EVENTS, timeout_ms);
  } while (n < 0 && errno == EINTR && !el->stop);

  if (n < 0)
    return -errno;

  el->dispatching = true;
  for (int i = 0; i < n; i++) {
    EloopSource *src = events[i].data.ptr;
    if (!src || src->dead || !src->cb)
      continue;
    src->cb(src->fd, events[i].events, src->userdata);
  }
  el->dispatching = false;
  eloop_sweep_dead(el);

  if (!el->stop && el->post_cb)
    el->post_cb(el->post_userdata);

  return n;
}

int eloop_run(Eloop *el) {
  if (!el)
    return -EINVAL;

  while (!el->stop) {
    int rc = eloop_dispatch_once(el, -1);
    if (rc < 0)
      return rc;
  }
  return 0;
}

void eloop_stop(Eloop *el) {
  if (el)
    el->stop = true;
}
