/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _FS_MOUNT_H
#define _FS_MOUNT_H
#include <linux/mount.h>
#include <linux/list.h>
#include <linux/fs.h>
#include <linux/rbtree.h>
#include <linux/container_of.h>

struct mount {
    struct vfsmount mnt;
    struct rb_node mnt_node;
    struct list_head mnt_instance;
    struct super_block sb;
    struct vfs_lookup_cache_entry *lookup_cache;
    struct mnt_namespace *mnt_ns;
    struct mount *next,*notify_next;
    struct mount **notify_link;
    struct mount *mnt_master; /* Weak edge to an upstream peer in any live graph. */
    struct mount *propagation_next,**propagation_link; /* Weak live participant list. */
    struct mount *unmount_next; /* Selected or vetoed candidates until batch end. */
    struct mount *staged_cover; /* Existing receiver cover; only set before batch commit. */
    struct path point,bind_source;
    const struct vfs_backend_ops *ops;
    void *context;
    struct module *owner;
    struct user_namespace *user_ns; /* Retained immutable filesystem authority. */
    uint64_t references, mnt_id_unique;
    unsigned int mnt_id, mnt_group_id; /* Zero group is not shared. */
    uint64_t staged_peer_group; /* Tentative group of an original mount during MS_MOVE. */
    uint64_t propagation_pins; /* Shared backend lifetime references, not open paths. */
    uint64_t writers; /* Open writable file descriptions on this attachment. */
    bool propagation_backing; /* This bind_source is a replica or snapshot lifetime pin. */
    bool unmount_selected; /* Scratch under the VFS execution writer. */
    bool propagation_copy; /* Receiver can detach beneath an unrelated root cover. */
    bool lazy_detached; /* No namespace edges; retained paths still work. */
    bool exposed_detached; /* Unpublished root explicitly handed to a caller. */
    char *source,*filesystem;
    uint64_t device;
};

#define MNT_UNIQUE_ID_OFFSET (1ULL << 31)
#define IS_MNT_SHARED(m) ((m)->mnt.mnt_flags & MNT_SHARED)
#define IS_MNT_UNBINDABLE(m) ((m)->mnt.mnt_flags & MNT_UNBINDABLE)
#define IS_MNT_SLAVE(m) ((m)->mnt_master != NULL)
#define IS_MNT_NEW(m) (!(m)->mnt_ns)
static inline struct mount *real_mount(struct vfsmount *mnt)
{
    return mnt ? container_of(mnt, struct mount, mnt) : NULL;
}
bool vfs_mount_under_root(const struct mount *mount, const struct path *root);
void mnt_add_to_ns(struct mnt_namespace *ns, struct mount *mount);
void mnt_remove_from_ns(struct mount *mount);
#endif
