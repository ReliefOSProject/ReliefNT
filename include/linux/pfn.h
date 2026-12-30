/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_PFN_H
#define _LINUX_PFN_H
#include <linux/types.h>
#include <linux/mm_types.h>

#define PFN_DOWN(addr) ((addr) >> PAGE_SHIFT)
#define PFN_UP(addr) (((addr) + PAGE_SIZE - 1) >> PAGE_SHIFT)
#define PFN_ALIGN(addr) (((unsigned long)(addr) + PAGE_SIZE - 1) & PAGE_MASK)
#define PFN_PHYS(pfn) ((phys_addr_t)(pfn) << PAGE_SHIFT)
#define PHYS_PFN(addr) ((unsigned long)PFN_DOWN(addr))
#endif
