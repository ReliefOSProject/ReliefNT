/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_SHMEM_FS_H
#define _LINUX_SHMEM_FS_H
#include <linux/pagemap.h>

int shmem_zero_setup(struct vm_area_struct *vma);
struct file *shmem_file_setup(const char *name, loff_t size, unsigned long flags);
struct page *shmem_read_mapping_page_gfp(struct address_space *mapping, pgoff_t index, gfp_t gfp);

static inline struct page *shmem_read_mapping_page(struct address_space *mapping, pgoff_t index)
{
    return shmem_read_mapping_page_gfp(mapping, index, mapping_gfp_mask(mapping));
}
#endif
