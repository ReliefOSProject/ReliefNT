/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_ACPI_PMTMR_H
#define _LINUX_ACPI_PMTMR_H
#include <linux/clocksource.h>
#define PMTMR_TICKS_PER_SEC 3579545
#define ACPI_PM_MASK CLOCKSOURCE_MASK(24)
#define ACPI_PM_OVRRUN (1U << 24)
#ifdef CONFIG_X86_PM_TIMER
extern u32 pmtmr_ioport;
u32 acpi_pm_read_verified(void);
static inline u32 acpi_pm_read_early(void)
{
    return pmtmr_ioport ? acpi_pm_read_verified() & ACPI_PM_MASK : 0;
}
#else
#define pmtmr_ioport 0U
static inline u32 acpi_pm_read_early(void) { return 0; }
#endif
#endif
