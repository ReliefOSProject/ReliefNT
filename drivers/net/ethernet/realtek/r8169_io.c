/* SPDX-License-Identifier: Apache-2.0 */
#include "r8169_internal.h"
#include <linux/io.h>

/** @brief Read a device byte through its owned UC mapping.
 * @param d Mapped device. @param offset In-range byte offset. @return Register value.
 */
uint8_t rtl_read8(const struct rtl_device *d, unsigned offset)
{
    return ioread8(d->registers + offset);
}

/** @brief Read an aligned device word through its owned UC mapping.
 * @param d Mapped device. @param offset In-range even offset. @return Register value.
 */
uint16_t rtl_read16(const struct rtl_device *d, unsigned offset)
{
    return ioread16(d->registers + offset);
}

/** @brief Read an aligned device dword through its owned UC mapping.
 * @param d Mapped device. @param offset In-range aligned offset. @return Register value.
 */
uint32_t rtl_read32(const struct rtl_device *d, unsigned offset)
{
    return ioread32(d->registers + offset);
}

/** @brief Issue a byte write without sleeping or acquiring locks.
 * @param d Mapped device. @param offset In-range offset. @param value Register value.
 */
void rtl_write8(struct rtl_device *d, unsigned offset, uint8_t value)
{
    iowrite8(value, d->registers + offset);
}

/** @brief Issue a word write without sleeping or acquiring locks.
 * @param d Mapped device. @param offset In-range even offset. @param value Register value.
 */
void rtl_write16(struct rtl_device *d, unsigned offset, uint16_t value)
{
    iowrite16(value, d->registers + offset);
}

/** @brief Issue a dword write without sleeping or acquiring locks.
 * @param d Mapped device. @param offset In-range aligned offset. @param value Register value.
 */
void rtl_write32(struct rtl_device *d, unsigned offset, uint32_t value)
{
    iowrite32(value, d->registers + offset);
}
