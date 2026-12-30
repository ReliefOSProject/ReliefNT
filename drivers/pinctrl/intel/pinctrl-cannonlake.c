/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include "pinctrl-intel.h"

/* CNL-H and CNL-LP have different pad ownership layouts and ACPI line
 * numbers. An unmapped group still consumes hardware ownership registers. */
#define CNL_H_PAD_OWN 0x20
#define CNL_H_PADCFGLOCK 0x80
#define CNL_H_HOSTSW_OWN 0xc0
#define CNL_H_GPI_IS 0x100
#define CNL_H_GPI_IE 0x120
#define CNL_LP_PAD_OWN 0x20
#define CNL_LP_PADCFGLOCK 0x80
#define CNL_LP_HOSTSW_OWN 0xb0
#define CNL_LP_GPI_IS 0x100
#define CNL_LP_GPI_IE 0x120

#define CNL_GPP(reg, start, end, gpio) \
    { .base = (start), .size = (end) + 1 - (start), .gpio_base = (gpio), .reg_num = (reg) }

static const struct intel_padgroup cnlh_community0_gpps[] = {
    CNL_GPP(0, 0, 24, 0), CNL_GPP(1, 25, 50, 32),
};
static const struct intel_padgroup cnlh_community1_gpps[] = {
    CNL_GPP(0, 51, 74, 64), CNL_GPP(1, 75, 98, 96), CNL_GPP(2, 99, 106, 128),
    CNL_GPP(3, 107, 114, INTEL_GPIO_BASE_NOMAP), CNL_GPP(4, 115, 146, 160),
    CNL_GPP(5, 147, 154, INTEL_GPIO_BASE_NOMAP),
};
static const struct intel_padgroup cnlh_community3_gpps[] = {
    CNL_GPP(0, 155, 178, 192), CNL_GPP(1, 179, 202, 224),
    CNL_GPP(2, 203, 215, 256), CNL_GPP(3, 216, 239, 288),
    CNL_GPP(4, 240, 248, INTEL_GPIO_BASE_NOMAP),
};
static const struct intel_padgroup cnlh_community4_gpps[] = {
    CNL_GPP(0, 249, 259, INTEL_GPIO_BASE_NOMAP),
    CNL_GPP(1, 260, 268, INTEL_GPIO_BASE_NOMAP),
    CNL_GPP(2, 269, 286, 320), CNL_GPP(3, 287, 298, 352),
};
static const struct intel_community cnlh_communities[] = {
    INTEL_COMMUNITY_GPPS(0, 0, 50, cnlh_community0_gpps, CNL_H),
    INTEL_COMMUNITY_GPPS(1, 51, 154, cnlh_community1_gpps, CNL_H),
    INTEL_COMMUNITY_GPPS(2, 155, 248, cnlh_community3_gpps, CNL_H),
    INTEL_COMMUNITY_GPPS(3, 249, 298, cnlh_community4_gpps, CNL_H),
};

#define CNLH_ROUTES(X) \
    X(spi0, 1, 40, 41, 42, 43) X(spi1, 1, 44, 45, 46, 47) \
    X(spi2, 3, 84, 85, 86, 87) X(uart0, 1, 59, 60, 61, 62) \
    X(uart1, 1, 63, 64, 65, 66) X(uart2, 1, 71, 72, 73, 74) \
    X(i2c0, 1, 67, 68) X(i2c1, 1, 69, 70) X(i2c2, 3, 88, 89) X(i2c3, 2, 79, 98)
#define CNLH_PINS(fn, mode, ...) \
    static const unsigned int cnlh_ ## fn ## _pins[] = { __VA_ARGS__ }; \
    static const char *const cnlh_ ## fn ## _groups[] = { #fn "_grp" };
CNLH_ROUTES(CNLH_PINS)
#define CNLH_GROUP(fn, mode, ...) PIN_GROUP(#fn "_grp", cnlh_ ## fn ## _pins, mode),
#define CNLH_FUNCTION(fn, mode, ...) FUNCTION(#fn, cnlh_ ## fn ## _groups),
static const struct intel_pingroup cnlh_groups[] = { CNLH_ROUTES(CNLH_GROUP) };
static const struct intel_function cnlh_functions[] = { CNLH_ROUTES(CNLH_FUNCTION) };
static const struct intel_pinctrl_soc_data cnlh_soc_data = {
    .npins = 299, .groups = cnlh_groups, .ngroups = ARRAY_SIZE(cnlh_groups),
    .functions = cnlh_functions, .nfunctions = ARRAY_SIZE(cnlh_functions),
    .communities = cnlh_communities, .ncommunities = ARRAY_SIZE(cnlh_communities),
};

static const struct intel_padgroup cnllp_community0_gpps[] = {
    CNL_GPP(0, 0, 24, 0), CNL_GPP(1, 25, 50, 32),
    CNL_GPP(2, 51, 58, 64), CNL_GPP(3, 59, 67, INTEL_GPIO_BASE_NOMAP),
};
static const struct intel_padgroup cnllp_community1_gpps[] = {
    CNL_GPP(0, 68, 92, 96), CNL_GPP(1, 93, 116, 128), CNL_GPP(2, 117, 140, 160),
    CNL_GPP(3, 141, 172, 192), CNL_GPP(4, 173, 180, 224),
};
static const struct intel_padgroup cnllp_community4_gpps[] = {
    CNL_GPP(0, 181, 204, 256), CNL_GPP(1, 205, 228, 288),
    CNL_GPP(2, 229, 237, INTEL_GPIO_BASE_NOMAP),
    CNL_GPP(3, 238, 243, INTEL_GPIO_BASE_NOMAP),
};
static const struct intel_community cnllp_communities[] = {
    INTEL_COMMUNITY_GPPS(0, 0, 67, cnllp_community0_gpps, CNL_LP),
    INTEL_COMMUNITY_GPPS(1, 68, 180, cnllp_community1_gpps, CNL_LP),
    INTEL_COMMUNITY_GPPS(2, 181, 243, cnllp_community4_gpps, CNL_LP),
};
static const struct intel_pinctrl_soc_data cnllp_soc_data = {
    .npins = 244, .communities = cnllp_communities, .ncommunities = ARRAY_SIZE(cnllp_communities),
};

static const struct acpi_device_id cnl_pinctrl_acpi_match[] = {
    { .id = "INT3450", .driver_data = (kernel_ulong_t)&cnlh_soc_data },
    { .id = "INT34BB", .driver_data = (kernel_ulong_t)&cnllp_soc_data },
    {}
};
MODULE_DEVICE_TABLE(acpi, cnl_pinctrl_acpi_match);

static struct platform_driver cnl_pinctrl_driver = {
    .driver = { .name = "cannonlake-pinctrl", .acpi_match_table = cnl_pinctrl_acpi_match },
    .probe = intel_pinctrl_probe_by_hid,
};
module_platform_driver(cnl_pinctrl_driver);
