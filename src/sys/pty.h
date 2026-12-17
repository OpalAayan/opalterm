#ifndef OPALTERM_SYS_PTY_H
#define OPALTERM_SYS_PTY_H

#include "core/eloop.h"

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

typedef struct Pty Pty;

typedef void (*pty_read_cb)(Pty *pty, const char *data, size_t len,
                            void *userdata);
typedef void (*pty_eof_cb)(Pty *pty, void *userdata);

typedef struct {
  uid_t uid;
  gid_t gid;
  const char *user;
  const char *home;
  const char *shell;
  const char *cwd;
  const char *shell_integration;
  const char *datadir;
  const char *ipc_sock_path;
  const char *const *argv;
} PtySpawnOpts;

Pty *pty_spawn(Eloop *el, unsigned short rows, unsigned short cols,
               unsigned short xpixel, unsigned short ypixel,
               const PtySpawnOpts *opts, pty_read_cb on_read, pty_eof_cb on_eof,
               void *userdata);

void pty_destroy(Pty *pty);

int pty_write(Pty *pty, const void *data, size_t len);
int pty_resize(Pty *pty, unsigned short rows, unsigned short cols,
               unsigned short xpixel, unsigned short ypixel);

void pty_mark_exited(Pty *pty, int wait_status);
pid_t pty_child_pid(const Pty *pty);
int pty_master_fd(const Pty *pty);
bool pty_is_exited(const Pty *pty);
bool pty_is_eof(const Pty *pty);

#endif /* OPALTERM_SYS_PTY_H */
