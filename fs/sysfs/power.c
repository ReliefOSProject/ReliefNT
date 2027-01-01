/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/power.h>
#include "internal.h"

static const char *const power_nodes[] = {
    "/sys/power/state",
    "/sys/power/mem_sleep",
    "/sys/power/disk",
};

int sysfs_power_walk(sys_visit visit, void *context)
{
    struct sys_node node = {.path = "/sys/power", .attr = A_DIR};
    int rc = visit(&node, context);
    if (rc)
        return rc;
    for (unsigned i = 0; i < sizeof(power_nodes) / sizeof(power_nodes[0]); ++i) {
        node.path = power_nodes[i];
        node.attr = A_POWER_CONTROL;
        node.value = i;
        rc = visit(&node, context);
        if (rc)
            return rc;
    }
    return 0;
}
