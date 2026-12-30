/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/anon_inodes.h>
#include <linux/err.h>
#include <linux/file.h>
#include <linux/mm.h>
#include <linux/export.h>
#include <linux/shmem_fs.h>
#include <linux/slab.h>

static int shmem_release(struct inode *inode, struct file *file)
{
    struct address_space *mapping = file->f_mapping;
    struct page *page;
    unsigned long index;
    xa_for_each(&mapping->i_pages, index, page)
        put_page(page);
    xa_destroy(&mapping->i_pages);
    inode->i_mapping = NULL;
    file->f_mapping = NULL;
    kfree(mapping);
    return 0;
}

static const struct file_operations shmem_file_operations = {
    .release = shmem_release,
};

/** @brief Create a fixed-length, lazily backed shared anonymous file. */
struct file *shmem_file_setup(const char *name, loff_t size, unsigned long flags)
{
    (void)flags;
    if (size < 0) return ERR_PTR(-EINVAL);
    struct address_space *mapping = kzalloc(sizeof(*mapping), GFP_KERNEL);
    if (!mapping) return ERR_PTR(-ENOMEM);
    struct file *file = anon_inode_getfile(name, &shmem_file_operations, NULL, O_RDWR);
    if (IS_ERR(file)) {
        kfree(mapping);
        return file;
    }
    mapping->host = file_inode(file);
    mapping->host->i_mapping = mapping;
    file->f_mapping = mapping;
    xa_init(&mapping->i_pages);
    mapping_set_gfp_mask(mapping, GFP_KERNEL);
    i_size_write(mapping->host, size);
    return file;
}
EXPORT_SYMBOL_GPL(shmem_file_setup);

/** @brief Return a referenced page. Each resident index also holds a cache reference. */
struct page *shmem_read_mapping_page_gfp(struct address_space *mapping, pgoff_t index, gfp_t gfp)
{
    unsigned long count = PAGE_ALIGN(i_size_read(mapping->host)) >> PAGE_SHIFT;
    if (index >= count) return ERR_PTR(-EINVAL);
    struct page *page = xa_load(&mapping->i_pages, index);
    if (!page) {
        /* Batch sequential faults into naturally aligned runs for scatter/gather DMA. */
        unsigned int order = 0;
        while (order < 6 && !(index & ((2UL << order) - 1)) &&
               (2UL << order) <= count - index)
            ++order;
        struct page *head;
        while (!(head = alloc_pages(gfp | __GFP_ZERO | __GFP_COMP, order))) {
            if (!order) return ERR_PTR(-ENOMEM);
            --order;
        }
        for (unsigned int n = 0; n < (1U << order); ++n) {
            struct page *next = nth_page(head, n);
            get_page(next);
            int ret = xa_insert(&mapping->i_pages, index + n, next, gfp);
            if (ret) {
                put_page(next);
                if (!n && ret != -EBUSY) {
                    put_page(head);
                    return ERR_PTR(ret);
                }
                break;
            }
            __atomic_fetch_add(&mapping->nrpages, 1UL, __ATOMIC_RELAXED);
        }
        put_page(head);
        page = xa_load(&mapping->i_pages, index);
        if (!page) return ERR_PTR(-ENOMEM);
    }
    get_page(page);
    return page;
}
EXPORT_SYMBOL_GPL(shmem_read_mapping_page_gfp);

static vm_fault_t shmem_fault(struct vm_fault *vmf)
{
    struct address_space *mapping = vmf->vma->vm_file->f_mapping;
    struct page *page = shmem_read_mapping_page(mapping, vmf->pgoff);
    if (IS_ERR(page))
        return PTR_ERR(page) == -ENOMEM ? VM_FAULT_OOM : VM_FAULT_SIGBUS;
    vmf->page = page;
    return 0;
}

static const struct vm_operations_struct shmem_vm_ops = { .fault = shmem_fault };

/** @brief Give each shared /dev/zero mapping its own anonymous shmem file. */
int shmem_zero_setup(struct vm_area_struct *vma)
{
    struct file *file = shmem_file_setup("dev/zero", vma->vm_end - vma->vm_start, vma->vm_flags);
    if (IS_ERR(file))
        return PTR_ERR(file);
    if (vma->vm_file)
        fput(vma->vm_file);
    vma->vm_file = file;
    vma->vm_pgoff = 0;
    vma->vm_ops = &shmem_vm_ops;
    return 0;
}
EXPORT_SYMBOL_GPL(shmem_zero_setup);
