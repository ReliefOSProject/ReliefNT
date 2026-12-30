/* SPDX-License-Identifier: Apache-2.0 */
#include "8139too_internal.h"
#include <linux/io.h>

/** @brief Read one byte from this controller's assigned register window.
 * @param d Retained device. @param offset Byte offset. @return Register value.
 */
uint8_t r8139_read8(const struct r8139_device *d, unsigned offset)
{
    return inb(d->io_base + offset);
}

/** @brief Read one halfword from this controller's assigned register window.
 * @param d Retained device. @param offset Even offset. @return Register value.
 */
uint16_t r8139_read16(const struct r8139_device *d, unsigned offset)
{
    return inw(d->io_base + offset);
}

/** @brief Read one dword from this controller's assigned register window.
 * @param d Retained device. @param offset Aligned offset. @return Register value.
 */
uint32_t r8139_read32(const struct r8139_device *d, unsigned offset)
{
    return inl(d->io_base + offset);
}

/** @brief Write one byte to this controller's assigned register window.
 * @param d Retained device. @param offset Byte offset. @param value New value.
 */
void r8139_write8(struct r8139_device *d, unsigned offset, uint8_t value)
{
    outb(value, d->io_base + offset);
}

/** @brief Write one halfword to this controller's assigned register window.
 * @param d Retained device. @param offset Even offset. @param value New value.
 */
void r8139_write16(struct r8139_device *d, unsigned offset, uint16_t value)
{
    outw(value, d->io_base + offset);
}

/** @brief Write one dword to this controller's assigned register window.
 * @param d Retained device. @param offset Aligned offset. @param value New value.
 */
void r8139_write32(struct r8139_device *d, unsigned offset, uint32_t value)
{
    outl(value, d->io_base + offset);
}
