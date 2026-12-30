/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi_pmtmr.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/export.h>

u32 pmtmr_ioport;

static u32 acpi_pm_sample(void)
{
    return inl(pmtmr_ioport) & ACPI_PM_MASK;
}

/** @brief Reject a torn sample without mistaking a normal 24-bit wrap for a glitch. */
u32 acpi_pm_read_verified(void)
{
    u32 first = acpi_pm_sample(), second = acpi_pm_sample();
    for (;;) {
        u32 third = acpi_pm_sample();
        if (((second - first) & ACPI_PM_MASK) <= ((third - first) & ACPI_PM_MASK))
            return second;
        first = second;
        second = third;
    }
}
EXPORT_SYMBOL_GPL(acpi_pm_read_verified);

static u64 acpi_pm_read(struct clocksource *cs)
{
    (void)cs;
    return acpi_pm_sample();
}

static struct clocksource clocksource_acpi_pm = {
    .name = "acpi_pm",
    .rating = 200,
    .read = acpi_pm_read,
    .mask = ACPI_PM_MASK,
    .flags = CLOCK_SOURCE_IS_CONTINUOUS,
};

static int __init init_acpi_pm_clocksource(void)
{
    if (!pmtmr_ioport) return 0;
    u32 base = acpi_pm_read_verified();
    for (unsigned int i = 0; i < 1000; ++i) {
        u32 delta = (acpi_pm_read_verified() - base) & ACPI_PM_MASK;
        if (delta && delta < PMTMR_TICKS_PER_SEC)
            return clocksource_register_hz(&clocksource_acpi_pm, PMTMR_TICKS_PER_SEC);
    }
    pmtmr_ioport = 0;
    return -ENODEV;
}
early_initcall(init_acpi_pm_clocksource);
