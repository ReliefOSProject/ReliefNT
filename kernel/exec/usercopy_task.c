#include <reliefnt/export.h>
#include <reliefnt/usercopy.h>
#include <reliefnt/sched.h>
#include <reliefnt/paging.h>
#include <reliefnt/mm.h>
#include <reliefnt/page_cache.h>
#include <reliefnt/syscall.h>
#include <linux/errno.h>
#include <linux/mman.h>

extern void page_cache_note_write(uint64_t) __attribute__((weak));

/**
 * @brief Copy through the target's page tables rather than the current CR3.
 * @param task Pinned destination task under the kernel execution lock.
 * @param address Start of the destination user range.
 * @param source Kernel bytes to copy.
 * @param size Number of bytes; earlier pages remain written if a later page fails.
 * @return Zero, or -EFAULT for range, demand paging or COW failure.
 */
int user_copy_to_task(struct task_struct *task, uint64_t address, const void *source, uint64_t size)
{
    if (!size) return 0;
    if (!task || address < RELIEFNT_USER_BASE || address >= RELIEFNT_USER_TOP ||
        size > RELIEFNT_USER_TOP - address) return -LINUX_EFAULT;
    for (uint64_t copied = 0; copied < size;) {
        uint64_t destination = address + copied;
        if (!address_space_user_page_writable(sched_task_as(task), destination)) {
            if (!address_space_handle_cow_fault(sched_task_as(task), destination) &&
                !syscall_handle_task_page_fault(task, destination, 6)) return -LINUX_EFAULT;
            if (!address_space_user_page_writable(sched_task_as(task), destination)) return -LINUX_EFAULT;
        }
        uint64_t phys = address_space_user_page_phys(sched_task_as(task), destination);
        uint64_t offset = destination & 4095u, take = 4096u - offset;
        if (!phys) return -LINUX_EFAULT;
        if (take > size - copied) take = size - copied;
        void *destination_map = mm_phys_to_virt(phys + offset);
        if (!destination_map) return -LINUX_EFAULT;
        __builtin_memcpy(destination_map, (const uint8_t *)source + copied, take);
        if (page_cache_note_write) page_cache_note_write(phys);
        copied += take;
    }
    return 0;
}

/** @brief Encode VMA access as the page-table protection bits used on x86. */
static uint64_t user_ptrace_page_flags(uint32_t protection)
{
    uint64_t flags = (protection & LINUX_PROT_WRITE) ? RELIEFNT_PAGE_WRITABLE : 0;
    if (!(protection & LINUX_PROT_EXEC)) flags |= RELIEFNT_PAGE_NOEXEC;
    if (protection == LINUX_PROT_NONE) flags |= RELIEFNT_PAGE_PROTNONE;
    return flags;
}

/** @brief Locate the VMA covering one address without retaining list pointers. */
static struct task_vma *user_ptrace_vma(struct task_struct *task, uint64_t address)
{
    uint32_t count = sched_task_vma_capacity(task);
    for (uint32_t index = 0; index < count; ++index) {
        struct task_vma *vma = sched_task_vma_at(task, index);
        if (vma && vma->used && vma->start <= address && address < vma->end)
            return vma;
    }
    return NULL;
}

/** @brief Force one checked ptrace write through a temporary writable VMA.
 * The task execution lock pins the VMA store. Existing private file pages are
 * made COW before the write, so debugger breakpoints never modify the backing
 * file cache. Each page regains its original VMA protection before returning.
 */
int user_ptrace_write_task(struct task_struct *task, uint64_t address,
                           const void *source, uint64_t size)
{
    if (!size) return 0;
    if (!task || !source || address < RELIEFNT_USER_BASE ||
        address >= RELIEFNT_USER_TOP || size > RELIEFNT_USER_TOP - address)
        return -LINUX_EFAULT;
    for (uint64_t copied = 0; copied < size;) {
        uint64_t current = address + copied;
        uint64_t page = current & ~4095ULL;
        uint64_t page_bytes = 4096ULL - (current & 4095ULL);
        if (page_bytes > size - copied) page_bytes = size - copied;
        struct task_vma *vma = user_ptrace_vma(task, current);
        if (!vma || (vma->flags & (TASK_VMA_FLAG_DEVICE | TASK_VMA_FLAG_VDSO |
                                   TASK_VMA_FLAG_VVAR))) return -LINUX_EFAULT;
        uint32_t old_protection = vma->prot;
        vma->prot |= LINUX_PROT_WRITE;
        struct mm_struct *as = sched_task_as(task);
        if (address_space_user_page_phys(as, page) &&
            !address_space_protect_user_page(as, page,
                user_ptrace_page_flags(vma->prot))) {
            vma->prot = old_protection;
            return -LINUX_EFAULT;
        }
        int result = user_copy_to_task(task, current,
                                       (const uint8_t *)source + copied, page_bytes);
        vma->prot = old_protection;
        if (address_space_user_page_phys(as, page) &&
            !address_space_protect_user_page(as, page,
                user_ptrace_page_flags(old_protection)) && !result)
            result = -LINUX_EFAULT;
        if (result) return result;
        copied += page_bytes;
    }
    return 0;
}

/**
 * @brief Copy through the target's page tables rather than the current CR3.
 * @param task Pinned source task under the kernel execution lock.
 * @param destination Kernel destination buffer.
 * @param address Start of the source user range.
 * @param size Number of bytes; earlier bytes remain copied if a later page fails.
 * @return Zero, or -EFAULT for range or demand-page failure.
 */
int user_copy_from_task(struct task_struct *task, void *destination, uint64_t address,
                        uint64_t size)
{
    if (!size) return 0;
    if (!task || !destination || address < RELIEFNT_USER_BASE ||
        address >= RELIEFNT_USER_TOP || size > RELIEFNT_USER_TOP - address)
        return -LINUX_EFAULT;
    for (uint64_t copied = 0; copied < size;) {
        uint64_t source = address + copied;
        uint64_t phys = address_space_user_page_phys(sched_task_as(task), source);
        if (!phys) {
            if (!syscall_handle_task_page_fault(task, source, 4))
                return -LINUX_EFAULT;
            phys = address_space_user_page_phys(sched_task_as(task), source);
            if (!phys) return -LINUX_EFAULT;
        }
        if (!address_space_user_page_readable(sched_task_as(task), source))
            return -LINUX_EFAULT;
        uint64_t offset = source & 4095u, take = 4096u - offset;
        if (take > size - copied) take = size - copied;
        const void *source_map = mm_phys_to_virt(phys + offset);
        if (!source_map) return -LINUX_EFAULT;
        __builtin_memcpy((uint8_t *)destination + copied, source_map, take);
        copied += take;
    }
    return 0;
}

/** @brief Retain a readable user frame with the selected private-fork policy.
 * @param task Live user task under the execution writer.
 * @param address Swap-prepared, page-aligned user address.
 * @param pin Empty owner-embedded node that remains stable until unpin.
 * @param preserve_cow Keep the original frame and ordinary COW behavior.
 * @return Zero or EFAULT before acquiring a frame reference. External-reader
 * mode resolves existing COW and registers private frames for eager fork copies.
 */
static int user_pin_read_page_mode(struct task_struct *task, uint64_t address,
                                   struct paging_writable_alias *pin, bool preserve_cow)
{
    if (!task || !pin || pin->physical || (address & 4095u) ||
        address < RELIEFNT_USER_BASE || address >= RELIEFNT_USER_TOP)
        return -LINUX_EFAULT;

    struct mm_struct *as = sched_task_as(task);
    if (!address_space_user_page_phys(as, address) &&
        !syscall_handle_task_page_fault(task, address, 4))
        return -LINUX_EFAULT;
    if (!address_space_user_page_readable(as, address) ||
        address_space_user_page_is_device(as, address))
        return -LINUX_EFAULT;
    if (!preserve_cow &&
        (address_space_user_page_flags(as, address) & RELIEFNT_PAGE_COW) &&
        !syscall_handle_task_page_fault(task, address, 6))
        return -LINUX_EFAULT;

    uint64_t physical = address_space_user_page_phys(as, address);
    if (!physical || !mm_phys_to_virt(physical) || !mm_page_refcount(physical))
        return -LINUX_EFAULT;

    /* Retain the frame even if its file/cache owner subsequently evicts it. */
    mm_retain_page(physical);
    if (!preserve_cow && !(address_space_user_page_flags(as, address) & RELIEFNT_PAGE_SHARED))
        paging_writable_alias_add(pin, physical);
    else
        pin->physical = physical;
    return 0;
}

/** @copydoc user_pin_read_page */
int user_pin_read_page(struct task_struct *task, uint64_t address,
                       struct paging_writable_alias *pin)
{
    return user_pin_read_page_mode(task, address, pin, false);
}

/** @copydoc user_pin_read_page_cow */
int user_pin_read_page_cow(struct task_struct *task, uint64_t address,
                           struct paging_writable_alias *pin)
{
    return user_pin_read_page_mode(task, address, pin, true);
}

/** @copydoc user_unpin_read_page */
void user_unpin_read_page(struct paging_writable_alias *pin)
{
    if (!pin->physical)
        return;
    uint64_t physical = pin->physical;
    paging_writable_alias_remove(pin);
    mm_free_page(physical);
}

EXPORT_SYMBOL(user_copy_from_task);
EXPORT_SYMBOL(user_copy_to_task);
EXPORT_SYMBOL(user_ptrace_write_task);
EXPORT_SYMBOL(user_pin_read_page);
EXPORT_SYMBOL(user_pin_read_page_cow);
EXPORT_SYMBOL(user_unpin_read_page);
