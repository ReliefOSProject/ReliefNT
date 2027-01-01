/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_ACPI_INTERNAL_H
#define RELIEFNT_ACPI_INTERNAL_H

#include <uacpi/uacpi.h>

void acpi_delay_us(uint32_t usec);
void acpi_run_deferred(void);
void acpi_power_wake(void);
void acpi_ec_probe_boot(void);
void acpi_ec_install(void);
void acpi_ec_service(void);
bool acpi_ec_present(void);

#endif
