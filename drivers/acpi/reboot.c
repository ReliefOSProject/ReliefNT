/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/acpi.h>
#include <linux/export.h>
#include <uacpi/sleep.h>
#include "internal.h"

acpi_status acpi_reset(void)
{
    return acpi_result(uacpi_reboot());
}
EXPORT_SYMBOL(acpi_reset);

void acpi_reboot(void)
{
    if (acpi_bus_initialized()) acpi_reset();
}
