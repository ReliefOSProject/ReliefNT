#include <reliefnt/lock.h>
#include "../../block/core/storage_internal.h"
/** @copydoc storage_node_mount_flags */
int storage_node_mount_flags(const struct storage_node *node, uint64_t *mount_flags)
{
    if (!node || !mount_flags) return -22;
    uint64_t flags;
    kernel_execution_lock_irqsave(&flags);
    /* Reading mount policy must not acquire the unrelated asynchronous disk
     * transaction; mmap needs only the already pinned volume metadata. */
    const struct storage_volume *volume = storage_node_volume(node);
    int ret = volume ? 0 : -19;
    if (!ret) *mount_flags = volume->mount_flags;
    kernel_execution_unlock_irqrestore(flags);
    return ret;
}

/** @copydoc storage_volume_device */
uint64_t storage_volume_device(uint32_t volume_id)
{
    uint64_t flags;
    kernel_execution_lock_irqsave(&flags);
    const struct storage_volume *volume = storage_mounted_volume(volume_id);
    uint64_t device = volume ? storage_volume_device_number(volume) : 0;
    kernel_execution_unlock_irqrestore(flags);
    return device;
}
