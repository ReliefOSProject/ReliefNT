/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/lock.h>
#include <reliefnt/paging.h>
#include "internal.h"

#define CNL_COMMUNITY_BYTES 0x10000u
#define CNL_REVID 0x00u
#define CNL_PADBAR 0x0cu
#define CNL_PAD_OWN 0x20u
#define CNL_HOSTSW_OWN 0xc0u
#define CNL_GPI_IS 0x100u
#define CNL_GPI_IE 0x120u

#define PAD_MODE (15u << 10)
#define PAD_RX_DISABLE (1u << 9)
#define PAD_TX_DISABLE (1u << 8)
#define PAD_ROUTES (15u << 17)
#define PAD_RX_INVERT (1u << 23)
#define PAD_RX_EVENT (3u << 25)
#define PAD_IRQ_CONFIG (PAD_MODE | PAD_RX_DISABLE | PAD_TX_DISABLE | PAD_ROUTES | \
                         PAD_RX_INVERT | PAD_RX_EVENT)

/* INT3450 numbering uses sparse 32-pin GPIO groups. Each physical group
 * consumes one PAD_OWN word per eight pads, including unmapped groups. */
struct cnl_group { uint16_t gpio; uint8_t count; };
static const struct cnl_group cnl_groups[][6] = {
    {{0, 25}, {32, 26}},
    {{64, 24}, {96, 24}, {128, 8}, {UINT16_MAX, 8}, {160, 32}, {UINT16_MAX, 8}},
    {{192, 24}, {224, 24}, {256, 13}, {288, 24}, {UINT16_MAX, 9}},
    {{UINT16_MAX, 11}, {UINT16_MAX, 9}, {320, 18}, {352, 12}},
};

static bool cnl_pin_group(uint16_t pin, unsigned *community, unsigned *group,
                           unsigned *pad, unsigned *own, uint32_t *mask)
{
    for (unsigned c = 0; c < sizeof(cnl_groups) / sizeof(cnl_groups[0]); ++c) {
        unsigned offset = 0, ownership = 0;
        for (unsigned g = 0; g < sizeof(cnl_groups[0]) / sizeof(cnl_groups[0][0]); ++g) {
            const struct cnl_group *entry = &cnl_groups[c][g];
            if (!entry->count) break;
            unsigned bit = (unsigned)pin - entry->gpio;
            if (entry->gpio != UINT16_MAX && bit < entry->count) {
                *community = c;
                *group = g;
                *pad = offset + bit;
                *own = ownership + bit / 8;
                *mask = 1u << bit;
                return true;
            }
            offset += entry->count;
            ownership += (entry->count + 7) / 8;
        }
    }
    return false;
}

static uint32_t cnl_read(const struct cnl_gpio_irq *gpio, uint32_t reg)
{
    return gpio->regs[reg / sizeof(uint32_t)];
}

static void cnl_write(struct cnl_gpio_irq *gpio, uint32_t reg, uint32_t value)
{
    gpio->regs[reg / sizeof(uint32_t)] = value;
}

static void cnl_gpio_unmap(struct cnl_gpio_irq *gpio)
{
    uint64_t flags;
    kernel_execution_lock_irqsave(&flags);
    if (gpio->direct_mapping)
        paging_release_mmio(gpio->base, CNL_COMMUNITY_BYTES);
    else
        (void)paging_iounmap((void *)gpio->regs, CNL_COMMUNITY_BYTES);
    kernel_execution_unlock_irqrestore(flags);
    gpio->regs = NULL;
}

bool cnl_gpio_init(struct cnl_gpio_irq *gpio, const uint64_t communities[4],
                    uint16_t pin, bool active_low)
{
    unsigned community, group, pad, own;
    uint32_t mask;
    if (!cnl_pin_group(pin, &community, &group, &pad, &own, &mask))
        return false;
    uint64_t base = communities[community];
    if (!base || (base & 4095) || !paging_phys_addressable(base, CNL_COMMUNITY_BYTES))
        return false;

    *gpio = (struct cnl_gpio_irq){.base = base, .mask = mask,
        .enable = CNL_GPI_IE + 4u * group, .status = CNL_GPI_IS + 4u * group};
    uint64_t flags;
    kernel_execution_lock_irqsave(&flags);
    gpio->direct_mapping = paging_kernel_direct_map_range(base, CNL_COMMUNITY_BYTES);
    if (!gpio->direct_mapping)
        gpio->regs = paging_ioremap_uc(base, CNL_COMMUNITY_BYTES);
    else if (paging_acquire_mmio(base, CNL_COMMUNITY_BYTES))
        gpio->regs = paging_kernel_direct_map(base);
    kernel_execution_unlock_irqrestore(flags);
    if (!gpio->regs) return false;

    uint32_t revision = cnl_read(gpio, CNL_REVID);
    uint32_t padbar = cnl_read(gpio, CNL_PADBAR);
    uint32_t stride = (revision >> 16) >= 0x94 ? 16 : 8;
    unsigned shift = ((unsigned)__builtin_ctz(mask) % 8u) * 4u;
    if (revision == UINT32_MAX || padbar < 0x200u || (padbar & 3u) ||
        padbar > CNL_COMMUNITY_BYTES - (pad + 1u) * stride ||
        ((cnl_read(gpio, CNL_PAD_OWN + 4 * own) >> shift) & 15u) ||
        !(cnl_read(gpio, CNL_HOSTSW_OWN + 4 * group) & mask)) {
        cnl_gpio_unmap(gpio);
        return false;
    }

    gpio->padcfg = padbar + pad * stride;
    gpio->saved_cfg = cnl_read(gpio, gpio->padcfg);
    gpio->saved_enable = cnl_read(gpio, gpio->enable) & mask;
    cnl_gpio_enable(gpio, false);
    uint32_t cfg = (gpio->saved_cfg & ~PAD_IRQ_CONFIG) | PAD_TX_DISABLE |
                   (active_low ? PAD_RX_INVERT : 0);
    cnl_write(gpio, gpio->padcfg, cfg);
    /* A firmware-locked pad can still be used if it already has this setup. */
    if ((cnl_read(gpio, gpio->padcfg) ^ cfg) & PAD_IRQ_CONFIG) {
        cnl_gpio_stop(gpio);
        return false;
    }
    return true;
}

bool cnl_gpio_pending(const struct cnl_gpio_irq *gpio)
{
    return (cnl_read(gpio, gpio->status) & gpio->mask) != 0;
}

void cnl_gpio_enable(struct cnl_gpio_irq *gpio, bool enable)
{
    uint32_t value = cnl_read(gpio, gpio->enable);
    if (!enable) cnl_write(gpio, gpio->enable, value & ~gpio->mask);
    cnl_write(gpio, gpio->status, gpio->mask);
    if (enable) cnl_write(gpio, gpio->enable, value | gpio->mask);
    (void)cnl_read(gpio, gpio->enable);
}

void cnl_gpio_stop(struct cnl_gpio_irq *gpio)
{
    if (!gpio->regs) return;
    cnl_gpio_enable(gpio, false);
    cnl_write(gpio, gpio->padcfg, gpio->saved_cfg);
    if (gpio->saved_enable)
        cnl_gpio_enable(gpio, true);
    cnl_gpio_unmap(gpio);
}
