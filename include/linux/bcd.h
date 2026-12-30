/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_BCD_H
#define _LINUX_BCD_H
static inline unsigned int bcd2bin(unsigned char val)
{
    return (val >> 4) * 10 + (val & 15);
}
static inline unsigned char bin2bcd(unsigned int val)
{
    return ((val / 10) << 4) | (val % 10);
}
static inline int bcd_is_valid(unsigned char val)
{
    return (val & 15) <= 9 && (val >> 4) <= 9;
}
#endif
