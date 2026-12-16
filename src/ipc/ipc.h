#ifndef OPALTERM_IPC_IPC_H
#define OPALTERM_IPC_IPC_H

#include "core/eloop.h"

#include <stddef.h>
#include <sys/types.h>

typedef struct IpcServer IpcServer;

/*
 * Callback invoked when an authenticated client sends a complete command.
 * Return 0 on success (server sends "OK\n"), or < 0 on error (server sends
 * "ERR <err_buf>\n").
 */
typedef int (*ipc_cmd_cb)(const char *cmd, char *err_buf, size_t err_sz,
                          void *userdata);

typedef int (*ipc_gui_acquire_cb)(char *err_buf, size_t err_sz, void *userdata);
typedef void (*ipc_gui_release_cb)(void *userdata);

/*
 * Handle client-mode CLI invocations (--help, --new-tab, --run-gui, etc.).
 * Returns:
 *   0  -> client handled command cleanly (exit EXIT_SUCCESS)
 *   1  -> client error (exit EXIT_FAILURE)
 *  -1  -> no server running and no command flags given (start server mode)
 */
int ipc_try_client(int argc, char **argv);

IpcServer *ipc_server_create(Eloop *el, int runtime_dir_fd,
                             const char *runtime_dir_path, uid_t allowed_uid,
                             gid_t allowed_gid, ipc_cmd_cb on_cmd,
                             void *userdata);
void ipc_server_set_gui_cbs(IpcServer *srv, ipc_gui_acquire_cb on_acquire,
                            ipc_gui_release_cb on_release);
void ipc_server_destroy(IpcServer *srv);
const char *ipc_server_socket_path(const IpcServer *srv);

#endif /* OPALTERM_IPC_IPC_H */
