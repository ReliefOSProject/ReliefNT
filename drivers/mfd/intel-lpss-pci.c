/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/pci.h>
#include <linux/property.h>
#include <linux/pxa2xx_ssp.h>
#include "intel-lpss.h"

/* PCI IDs select the controller input clock and platform timing limits. */
static const struct property_entry spt_i2c_properties[] = {
    PROPERTY_ENTRY_U32("i2c-sda-hold-time-ns", 230), {}
};
#define LPSS_I2C_TIMING(hold, fall) \
    { PROPERTY_ENTRY_U32("i2c-sda-hold-time-ns", hold), \
      PROPERTY_ENTRY_U32("i2c-sda-falling-time-ns", 171), \
      PROPERTY_ENTRY_U32("i2c-scl-falling-time-ns", fall), {} }
static const struct property_entry bxt_i2c_properties[] = LPSS_I2C_TIMING(42, 208);
static const struct property_entry apl_i2c_properties[] = LPSS_I2C_TIMING(207, 208);
static const struct property_entry glk_i2c_properties[] = LPSS_I2C_TIMING(313, 290);

#define LPSS_I2C_INFO(profile, mhz, timing) \
    static const struct intel_lpss_platform_info profile ## _i2c_info = { \
        .clk_rate = (mhz) * 1000000UL, \
        .swnode = &(const struct software_node){ .properties = timing ## _i2c_properties }, \
    }
LPSS_I2C_INFO(cnl, 216, spt);
LPSS_I2C_INFO(spt, 120, spt);
LPSS_I2C_INFO(bxt, 133, bxt);
LPSS_I2C_INFO(apl, 133, apl);
LPSS_I2C_INFO(glk, 133, glk);
LPSS_I2C_INFO(ehl, 100, bxt);

static const struct property_entry uart_properties[] = {
    PROPERTY_ENTRY_U32("reg-io-width", 4), PROPERTY_ENTRY_U32("reg-shift", 2),
    PROPERTY_ENTRY_BOOL("snps,uart-16550-compatible"), {},
};
static const struct software_node uart_node = { .properties = uart_properties };
static const struct intel_lpss_platform_info spt_uart_info = {
    .clk_con_id = "baudclk", .clk_rate = 120000000, .swnode = &uart_node,
};
static const struct intel_lpss_platform_info bxt_uart_info = {
    .clk_con_id = "baudclk", .clk_rate = 100000000, .swnode = &uart_node,
};

#define LPSS_SPI_INFO(soc, mhz, ssp) \
    static const struct property_entry soc ## _spi_props[] = { \
        PROPERTY_ENTRY_U32("intel,spi-pxa2xx-type", ssp), {} }; \
    static const struct intel_lpss_platform_info soc ## _spi_info = { \
        .clk_rate = (mhz) * 1000000UL, \
        .swnode = &(const struct software_node){ .properties = soc ## _spi_props }, \
    }
LPSS_SPI_INFO(spt, 120, LPSS_SPT_SSP);
LPSS_SPI_INFO(bxt, 100, LPSS_BXT_SSP);
LPSS_SPI_INFO(cnl, 120, LPSS_CNL_SSP);
LPSS_SPI_INFO(tgl, 100, LPSS_CNL_SSP);

#define LPSS_ID(profile, id) { PCI_DEVICE(PCI_VENDOR_ID_INTEL, id), \
                                .driver_data = (kernel_ulong_t)&profile ## _info }
#define LPSS_ID2(profile, id) LPSS_ID(profile, id), LPSS_ID(profile, (id) + 1)
#define LPSS_ID4(profile, id) LPSS_ID2(profile, id), LPSS_ID2(profile, (id) + 2)
#define LPSS_I2C(soc, id) { PCI_DEVICE(PCI_VENDOR_ID_INTEL, id), \
                            .driver_data = (kernel_ulong_t)&soc ## _i2c_info }
#define LPSS_PAIR(soc, base) LPSS_I2C(soc, base), LPSS_I2C(soc, (base) + 1)
#define LPSS_QUAD(soc, base) LPSS_PAIR(soc, base), LPSS_PAIR(soc, (base) + 2)
#define LPSS_OCTET(soc, base) \
    LPSS_I2C(soc, base), LPSS_I2C(soc, (base) + 2), LPSS_I2C(soc, (base) + 4), \
    LPSS_I2C(soc, (base) + 6), LPSS_I2C(soc, (base) + 8), LPSS_I2C(soc, (base) + 10), \
    LPSS_I2C(soc, (base) + 12), LPSS_I2C(soc, (base) + 14)
static const struct pci_device_id intel_lpss_pci_ids[] = {
    LPSS_PAIR(cnl, 0x02c5), LPSS_QUAD(cnl, 0x02e8), LPSS_QUAD(cnl, 0x06e8),
    LPSS_PAIR(cnl, 0x9dc5), LPSS_QUAD(cnl, 0x9de8), LPSS_QUAD(cnl, 0xa368),
    LPSS_QUAD(spt, 0x9d60), LPSS_PAIR(spt, 0x9d64), LPSS_PAIR(spt, 0xa0c5),
    LPSS_PAIR(spt, 0xa0d8), LPSS_QUAD(spt, 0xa0e8), LPSS_PAIR(spt, 0xa160),
    LPSS_I2C(spt, 0xa162), LPSS_QUAD(spt, 0xa2e0), LPSS_QUAD(spt, 0xa3e0),
    LPSS_OCTET(bxt, 0x0aac), LPSS_OCTET(bxt, 0x1aac), LPSS_OCTET(glk, 0x31ac),
    LPSS_OCTET(apl, 0x5aac),
    LPSS_PAIR(bxt, 0x34c5), LPSS_QUAD(bxt, 0x34e8), LPSS_PAIR(bxt, 0x43ad),
    LPSS_I2C(bxt, 0x43d8), LPSS_QUAD(bxt, 0x43e8), LPSS_PAIR(bxt, 0x4dc5),
    LPSS_QUAD(bxt, 0x4de8), LPSS_PAIR(bxt, 0x51c5), LPSS_PAIR(bxt, 0x51d8),
    LPSS_QUAD(bxt, 0x51e8), LPSS_PAIR(bxt, 0x54c5), LPSS_QUAD(bxt, 0x54e8),
    LPSS_PAIR(bxt, 0x7750), LPSS_QUAD(bxt, 0x7778), LPSS_QUAD(bxt, 0x7a4c),
    LPSS_PAIR(bxt, 0x7a7c), LPSS_QUAD(bxt, 0x7acc), LPSS_PAIR(bxt, 0x7afc),
    LPSS_PAIR(bxt, 0x7e50), LPSS_QUAD(bxt, 0x7e78), LPSS_QUAD(bxt, 0x7f4c),
    LPSS_PAIR(bxt, 0x7f7a), LPSS_PAIR(bxt, 0x98c5), LPSS_QUAD(bxt, 0x98e8),
    LPSS_PAIR(ehl, 0x4b44), LPSS_PAIR(ehl, 0x4b4b), LPSS_QUAD(ehl, 0x4b78),
    LPSS_PAIR(ehl, 0xa850), LPSS_QUAD(ehl, 0xa878), LPSS_PAIR(ehl, 0xe350),
    LPSS_QUAD(ehl, 0xe378), LPSS_PAIR(ehl, 0xe450), LPSS_QUAD(ehl, 0xe478),
    LPSS_ID(bxt_spi, 0x0ac2), LPSS_ID(bxt_spi, 0x0ac4), LPSS_ID(bxt_spi, 0x0ac6),
    LPSS_ID(bxt_spi, 0x1ac2), LPSS_ID(bxt_spi, 0x1ac4), LPSS_ID(bxt_spi, 0x1ac6),
    LPSS_ID(bxt_spi, 0x31c2), LPSS_ID(bxt_spi, 0x31c4), LPSS_ID(bxt_spi, 0x31c6),
    LPSS_ID2(bxt_spi, 0x4b2a), LPSS_ID(bxt_spi, 0x4b37), LPSS_ID(bxt_spi, 0x5ac2),
    LPSS_ID(bxt_spi, 0x5ac4), LPSS_ID(bxt_spi, 0x5ac6), LPSS_ID(bxt_spi, 0x98aa),
    LPSS_ID(bxt_uart, 0x0abc), LPSS_ID(bxt_uart, 0x0abe), LPSS_ID(bxt_uart, 0x0ac0),
    LPSS_ID(bxt_uart, 0x0aee), LPSS_ID(bxt_uart, 0x1abc), LPSS_ID(bxt_uart, 0x1abe),
    LPSS_ID(bxt_uart, 0x1ac0), LPSS_ID(bxt_uart, 0x1aee), LPSS_ID2(bxt_uart, 0x1bad),
    LPSS_ID(bxt_uart, 0x31bc), LPSS_ID(bxt_uart, 0x31be), LPSS_ID(bxt_uart, 0x31c0),
    LPSS_ID(bxt_uart, 0x31ee), LPSS_ID2(bxt_uart, 0x43a7), LPSS_ID(bxt_uart, 0x43a9),
    LPSS_ID(bxt_uart, 0x43da), LPSS_ID2(bxt_uart, 0x4b28), LPSS_ID(bxt_uart, 0x4b4d),
    LPSS_ID2(bxt_uart, 0x51a8), LPSS_ID(bxt_uart, 0x51c7), LPSS_ID2(bxt_uart, 0x54a8),
    LPSS_ID(bxt_uart, 0x54c7), LPSS_ID(bxt_uart, 0x5abc), LPSS_ID(bxt_uart, 0x5abe),
    LPSS_ID(bxt_uart, 0x5ac0), LPSS_ID(bxt_uart, 0x5aee), LPSS_ID2(bxt_uart, 0x7725),
    LPSS_ID(bxt_uart, 0x7752), LPSS_ID2(bxt_uart, 0x7a28), LPSS_ID(bxt_uart, 0x7a5c),
    LPSS_ID(bxt_uart, 0x7a7e), LPSS_ID2(bxt_uart, 0x7aa8), LPSS_ID(bxt_uart, 0x7adc),
    LPSS_ID(bxt_uart, 0x7afe), LPSS_ID2(bxt_uart, 0x7e25), LPSS_ID(bxt_uart, 0x7e52),
    LPSS_ID2(bxt_uart, 0x7f28), LPSS_ID2(bxt_uart, 0x7f5c), LPSS_ID2(bxt_uart, 0x98a8),
    LPSS_ID(bxt_uart, 0x98c7), LPSS_ID2(bxt_uart, 0xa0a8), LPSS_ID(bxt_uart, 0xa0c7),
    LPSS_ID4(bxt_uart, 0xa0da), LPSS_ID2(bxt_uart, 0xa825), LPSS_ID(bxt_uart, 0xa852),
    LPSS_ID2(bxt_uart, 0xe325), LPSS_ID(bxt_uart, 0xe352), LPSS_ID2(bxt_uart, 0xe425),
    LPSS_ID(bxt_uart, 0xe452),
    LPSS_ID2(cnl_spi, 0x02aa), LPSS_ID(cnl_spi, 0x02fb), LPSS_ID2(cnl_spi, 0x06aa),
    LPSS_ID(cnl_spi, 0x06fb), LPSS_ID2(cnl_spi, 0x34aa), LPSS_ID(cnl_spi, 0x34fb),
    LPSS_ID2(cnl_spi, 0x4daa), LPSS_ID(cnl_spi, 0x4dfb), LPSS_ID2(cnl_spi, 0x9daa),
    LPSS_ID(cnl_spi, 0x9dfb), LPSS_ID2(cnl_spi, 0xa0aa), LPSS_ID2(cnl_spi, 0xa0de),
    LPSS_ID(cnl_spi, 0xa0fb), LPSS_ID2(cnl_spi, 0xa0fd), LPSS_ID2(cnl_spi, 0xa32a),
    LPSS_ID(cnl_spi, 0xa37b),
    LPSS_ID2(spt_spi, 0x9d29), LPSS_ID2(spt_spi, 0xa129), LPSS_ID2(spt_spi, 0xa2a9),
    LPSS_ID2(spt_spi, 0xa3a9),
    LPSS_ID2(spt_uart, 0x02a8), LPSS_ID(spt_uart, 0x02c7), LPSS_ID2(spt_uart, 0x06a8),
    LPSS_ID(spt_uart, 0x06c7), LPSS_ID2(spt_uart, 0x34a8), LPSS_ID(spt_uart, 0x34c7),
    LPSS_ID(spt_uart, 0x38a8), LPSS_ID2(spt_uart, 0x4da8), LPSS_ID(spt_uart, 0x4dc7),
    LPSS_ID2(spt_uart, 0x9d27), LPSS_ID(spt_uart, 0x9d66), LPSS_ID2(spt_uart, 0x9da8),
    LPSS_ID(spt_uart, 0x9dc7), LPSS_ID2(spt_uart, 0xa127), LPSS_ID(spt_uart, 0xa166),
    LPSS_ID2(spt_uart, 0xa2a7), LPSS_ID(spt_uart, 0xa2e6), LPSS_ID2(spt_uart, 0xa328),
    LPSS_ID(spt_uart, 0xa347), LPSS_ID2(spt_uart, 0xa3a7), LPSS_ID(spt_uart, 0xa3e6),
    LPSS_ID2(tgl_spi, 0x43aa), LPSS_ID(tgl_spi, 0x43fb), LPSS_ID(tgl_spi, 0x43fd),
    LPSS_ID2(tgl_spi, 0x51aa), LPSS_ID(tgl_spi, 0x51fb), LPSS_ID2(tgl_spi, 0x54aa),
    LPSS_ID(tgl_spi, 0x54fb), LPSS_ID(tgl_spi, 0x7727), LPSS_ID(tgl_spi, 0x7730),
    LPSS_ID(tgl_spi, 0x7746), LPSS_ID2(tgl_spi, 0x7a2a), LPSS_ID(tgl_spi, 0x7a79),
    LPSS_ID(tgl_spi, 0x7a7b), LPSS_ID2(tgl_spi, 0x7aaa), LPSS_ID(tgl_spi, 0x7af9),
    LPSS_ID(tgl_spi, 0x7afb), LPSS_ID(tgl_spi, 0x7e27), LPSS_ID(tgl_spi, 0x7e30),
    LPSS_ID(tgl_spi, 0x7e46), LPSS_ID2(tgl_spi, 0x7f2a), LPSS_ID2(tgl_spi, 0x7f5e),
    LPSS_ID(tgl_spi, 0xa827), LPSS_ID(tgl_spi, 0xa830), LPSS_ID(tgl_spi, 0xa846),
    LPSS_ID(tgl_spi, 0xe327), LPSS_ID(tgl_spi, 0xe330), LPSS_ID(tgl_spi, 0xe346),
    LPSS_ID(tgl_spi, 0xe427), LPSS_ID(tgl_spi, 0xe430), LPSS_ID(tgl_spi, 0xe446),
    {}
};
MODULE_DEVICE_TABLE(pci, intel_lpss_pci_ids);

static void intel_lpss_pci_release(void *data)
{
    struct pci_dev *pdev = data;
    pci_clear_master(pdev);
    pci_free_irq_vectors(pdev);
}

static int intel_lpss_pci_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    int ret = pcim_enable_device(pdev);
    if (ret) return ret;
    ret = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_ALL_TYPES);
    if (ret < 0) return ret;
    ret = devm_add_action_or_reset(&pdev->dev, intel_lpss_pci_release, pdev);
    if (ret) return ret;
    struct intel_lpss_platform_info *info = devm_kmemdup(&pdev->dev, (const void *)id->driver_data,
                                                         sizeof(*info), GFP_KERNEL);
    if (!info) return -ENOMEM;
    info->mem = pci_resource_n(pdev, 0);
    info->irq = pci_irq_vector(pdev, 0);
    if (pdev->device == 0x9d64 && pdev->subsystem_vendor == 0x152d &&
        (pdev->subsystem_device == 0x1182 || pdev->subsystem_device == 0x1237))
        info->quirks |= QUIRK_IGNORE_RESOURCE_CONFLICTS;
    if (pdev->device == 0x51fb && pdev->subsystem_vendor == 0x1028 &&
        pdev->subsystem_device == 0x0beb)
        info->quirks |= QUIRK_CLOCK_DIVIDER_UNITY;
    pci_set_master(pdev);
    return intel_lpss_probe(&pdev->dev, info);
}

static void intel_lpss_pci_remove(struct pci_dev *pdev)
{
    intel_lpss_remove(&pdev->dev);
}

static struct pci_driver intel_lpss_pci_driver = {
    .name = "intel-lpss", .id_table = intel_lpss_pci_ids,
    .probe = intel_lpss_pci_probe, .remove = intel_lpss_pci_remove,
};
module_pci_driver(intel_lpss_pci_driver);
