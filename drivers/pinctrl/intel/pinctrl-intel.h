/* SPDX-License-Identifier: Apache-2.0 */
#ifndef PINCTRL_INTEL_H
#define PINCTRL_INTEL_H
#include <linux/array_size.h>
#include <linux/gpio/driver.h>
#include <linux/pinctrl/pinmux.h>
#include <linux/platform_device.h>

#define INTEL_PINCTRL_MAX_GPP_SIZE 32
#define PINCTRL_FEATURE_DEBOUNCE BIT(0)
#define PINCTRL_FEATURE_1K_PD BIT(1)
enum {
    INTEL_GPIO_BASE_ZERO = -2,
    INTEL_GPIO_BASE_NOMAP = -1,
    INTEL_GPIO_BASE_MATCH = 0,
};

struct intel_padgroup {
    unsigned int reg_num, base, size;
    int gpio_base;
    unsigned int padown_num;
};
struct intel_community {
    unsigned int barno, padown_offset, padcfglock_offset;
    unsigned int hostown_offset, is_offset, ie_offset;
    unsigned int features, pin_base;
    size_t npins;
    unsigned int gpp_size, gpp_num_padown_regs;
    const struct intel_padgroup *gpps;
    size_t ngpps;
    const unsigned int *pad_map;
    unsigned short nirqs, acpi_space_id;
    void __iomem *regs, *pad_regs;
};
struct intel_pingroup {
    struct pingroup grp;
    unsigned short mode;
    const unsigned int *modes;
};
struct intel_function { struct pinfunction func; };
struct intel_pinctrl_soc_data {
    const char *uid;
    const struct pinctrl_pin_desc *pins;
    size_t npins;
    const struct intel_pingroup *groups;
    size_t ngroups;
    const struct intel_function *functions;
    size_t nfunctions;
    const struct intel_community *communities;
    size_t ncommunities;
};
struct intel_pinctrl {
    struct device *dev;
    raw_spinlock_t lock;
    struct pinctrl_desc pctldesc;
    struct pinctrl_dev *pctldev;
    struct gpio_chip chip;
    const struct intel_pinctrl_soc_data *soc;
    struct intel_community *communities;
    size_t ncommunities;
    int irq;
};

#define INTEL_COMMUNITY_GPPS(bar, first, last, groups, soc) { \
    .barno = (bar), .pin_base = (first), .npins = (last) - (first) + 1, \
    .padown_offset = soc ## _PAD_OWN, .padcfglock_offset = soc ## _PADCFGLOCK, \
    .hostown_offset = soc ## _HOSTSW_OWN, .is_offset = soc ## _GPI_IS, \
    .ie_offset = soc ## _GPI_IE, .gpps = (groups), .ngpps = ARRAY_SIZE(groups) }
#define PIN_GROUP(n, p, m) { .grp = PINCTRL_PINGROUP(n, p, ARRAY_SIZE(p)), .mode = (m) }
#define FUNCTION(n, g) { .func = PINCTRL_PINFUNCTION(n, g, ARRAY_SIZE(g)) }

const struct intel_pinctrl_soc_data *intel_pinctrl_get_soc_data(struct platform_device *pdev);
int intel_pinctrl_probe(struct platform_device *pdev, const struct intel_pinctrl_soc_data *soc_data);
int intel_pinctrl_probe_by_hid(struct platform_device *pdev);
#endif
