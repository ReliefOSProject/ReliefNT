/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/fdtable.h>

/* The standalone socket fixture supplies its own small descriptor table. */
unsigned int sysctl_nr_open_max = NR_OPEN_DEFAULT;
