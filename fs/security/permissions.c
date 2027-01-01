/* SPDX-License-Identifier: Apache-2.0 */
#include <reliefnt/lock.h>
#include "../../block/core/storage_internal.h"

/** @brief Query/store authorized ownership and mode through the instance provider.
 * @param node Borrowed retained native inode. @param value Required metadata.
 * @param write Store an already-authorized value if true, otherwise query.
 * @return Zero or negative input/unsupported/provider errno. Recursively enters
 * execution, restores selection; provider/instance must be pinned by caller.
 * Credentials are checked by the VFS caller, no graph/module lock across I/O.
 */
int storage_inode_permissions(const struct storage_node *node,struct reliefos_permissions *value,bool write)
{
    if(!node || !value)return -EINVAL;
    if(!(node->flags&(STORAGE_NODE_FLAG_EXT2|STORAGE_NODE_FLAG_TMPFS|STORAGE_NODE_FLAG_SQUASHFS)))return -EOPNOTSUPP;
    uint64_t flags;kernel_execution_lock_irqsave(&flags);
    struct storage_volume *previous=NULL;int rc=storage_select_node_volume(node,&previous);
    if(!rc) {
        const struct storage_filesystem_ops *ops=g_storage.fs_ops;
        rc=ops && ops->permissions ? ops->permissions(&g_storage,node,value,write) : -EOPNOTSUPP;
    }
    storage_restore_volume(previous);kernel_execution_unlock_irqrestore(flags);return rc;
}

/** @brief Report native stat metadata through the retained instance provider.
 * @param node Borrowed retained native inode. @param value Required stat output.
 * @return Zero or negative input/unsupported/provider errno. Recursively enters
 * execution, restores selection; provider/instance must be pinned by caller.
 * No graph/module lock spans metadata I/O or provider code.
 */
int storage_inode_stat(const struct storage_node *node,struct kstat *value)
{
    if(!node || !value)return -EINVAL;
    if(!(node->flags&(STORAGE_NODE_FLAG_EXT2|STORAGE_NODE_FLAG_TMPFS|STORAGE_NODE_FLAG_SQUASHFS)))return -EOPNOTSUPP;
    uint64_t flags;
    bool acquire = !kernel_execution_is_outermost();
    if (acquire)
        kernel_execution_lock_irqsave(&flags);
    struct storage_volume *previous=NULL;int rc=storage_select_node_volume(node,&previous);
    if(!rc) {
        const struct storage_filesystem_ops *ops=g_storage.fs_ops;
        rc=ops && ops->stat ? ops->stat(&g_storage,node,value) : -EOPNOTSUPP;
    }
    storage_restore_volume(previous);
    if (acquire)
        kernel_execution_unlock_irqrestore(flags);
    return rc;
}

/** @brief Store authorized inode timestamps through the retained instance provider.
 * @param node Borrowed retained native inode. @param atime New access time or NULL.
 * @param mtime New modification time or NULL.
 * @param update_ctime Record a metadata change for an explicit timestamp update.
 * @return Zero or negative unsupported/provider errno. Recursively enters
 * execution, restores selection; caller pins code/inode and authorizes change.
 * No graph/module lock spans native journal/metadata I/O.
 */
int storage_inode_utimensat(const struct storage_node *node,const struct linux_timespec *atime,
                            const struct linux_timespec *mtime,bool update_ctime)
{
    if(!node || !(node->flags&(STORAGE_NODE_FLAG_EXT2|STORAGE_NODE_FLAG_TMPFS)))return -EOPNOTSUPP;
    uint64_t flags;kernel_execution_lock_irqsave(&flags);
    struct storage_volume *previous=NULL;int rc=storage_select_node_volume(node,&previous);
    if(!rc) {
        const struct storage_filesystem_ops *ops=g_storage.fs_ops;
        rc=ops && ops->utimens ? ops->utimens(&g_storage,node,atime,mtime,update_ctime) : -EOPNOTSUPP;
    }
    storage_restore_volume(previous);kernel_execution_unlock_irqrestore(flags);return rc;
}
