/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __MFD_INTEL_LPSS_H
#define __MFD_INTEL_LPSS_H
#include <linux/bits.h>
struct device;
struct resource;
struct software_node;

#define QUIRK_IGNORE_RESOURCE_CONFLICTS BIT(0)
#define QUIRK_CLOCK_DIVIDER_UNITY BIT(1)
struct intel_lpss_platform_info {
    struct resource *mem;
    int irq;
    unsigned int quirks;
    unsigned long clk_rate;
    const char *clk_con_id;
    const struct software_node *swnode;
};
int intel_lpss_probe(struct device *dev, const struct intel_lpss_platform_info *info);
void intel_lpss_remove(struct device *dev);
#endif
