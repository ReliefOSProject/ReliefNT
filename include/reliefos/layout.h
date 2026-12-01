/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFOS_LAYOUT_H
#define RELIEFOS_LAYOUT_H

#include <reliefos/rootfs.h>

/* Paths consumed by kernel-side configuration and diagnostics. */
#define RELIEFOS_LAYOUT_VAR_LIB_RELIEFOS "/var/lib/reliefos"
#define RELIEFOS_LAYOUT_RELIEFOS_APPS "/usr/lib/reliefos/apps"
#define RELIEFOS_PATH_STARTUP_DB RELIEFOS_LAYOUT_VAR_LIB_RELIEFOS "/startup.db"
#define RELIEFOS_PATH_STARTUP_DENIALS_DB RELIEFOS_LAYOUT_VAR_LIB_RELIEFOS "/startup-denials.db"
#define RELIEFOS_PATH_OOBE_DONE RELIEFOS_LAYOUT_VAR_LIB_RELIEFOS "/oobe.done"
#define RELIEFOS_PATH_DISPLAY_CONF "/etc/reliefos/display.conf"
#define RELIEFOS_PATH_LOCALE_CONF "/etc/locale.conf"
#define RELIEFOS_PATH_SYSTEM_FONT "/usr/share/fonts/reliefos/system.psf"

#endif
