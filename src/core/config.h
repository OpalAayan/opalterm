#ifndef OPALTERM_CORE_CONFIG_H
#define OPALTERM_CORE_CONFIG_H

#include "app.h"

#include <sys/types.h>

/* Load INI configuration from an explicit path (rejects symlinks & >64 KiB). */
int config_load_file(AppConfig *cfg, const char *path);

/* Probe XDG_CONFIG_HOME/opalterm/config (when target matches uid),
 * <home_dir>/.config/opalterm/config, and /etc/opalterm/config in order.
 * Missing files leave cfg untouched and return 0.
 */
int config_load_default(AppConfig *cfg, const char *home_dir, uid_t target_uid);

#endif /* OPALTERM_CORE_CONFIG_H */
