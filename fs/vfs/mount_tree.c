/* SPDX-License-Identifier: Apache-2.0 */
#include "mount_internal.h"
#include <linux/export.h>
#include <linux/slab.h>
#include <linux/atomic.h>
#include <linux/cred.h>
#include <linux/err.h>
#include <linux/proc_ns.h>
#include <reliefnt/syscall_internal.h>
#include <reliefnt/deferred.h>
#include <reliefnt/wait.h>
#include <linux/user_namespace.h>

/* Standalone VFS fixtures can omit the scheduler's poll wait queue. */
extern void kernel_poll_readiness_notify(void) __attribute__((weak));

/** @brief Publish a committed graph change to its captured proc views.
 * @param ns Borrowed live namespace, NULL is ignored.
 * Execution ownership serializes the generation with every observer.
 */
void vfs_namespace_changed(struct mnt_namespace *ns)
{
    if(!ns)return;
    ++ns->mount_generation;
    if(kernel_poll_readiness_notify)kernel_poll_readiness_notify();
}

/* Detached mounts reuse next only after losing namespace membership. The
 * private queue retains context/ops/module lifetime without any public path. */
static struct mount *retired_mounts,**retired_tail=&retired_mounts;
static uint64_t retired_count;
static bool reclaim_active;
static uint64_t next_mount_id=1,next_peer_id=1;
static atomic64_t mnt_id_ctr = ATOMIC64_INIT(MNT_UNIQUE_ID_OFFSET);
/* Only published shared/slave attachments participate, in any namespace.
 * The kernel execution writer serializes every mutation and teardown. */
static struct mount *propagation_mounts;

/** @brief Append one detached, rootless mount to the execution-owned FIFO.
 * @param mount Privately owned final mount, not already queued; next is unused.
 * @return None. Transfers ownership to the FIFO without allocation/callbacks.
 */
static void vfs_queue_retirement(struct mount *mount)
{
    mount->next=NULL;*retired_tail=mount;retired_tail=&mount->next;++retired_count;
    if(!reclaim_active)kernel_deferred_schedule(DEFERRED_VFS);
}

/** @brief Query execution-owned detached mounts awaiting a successful finish.
 * @return True while the retirement FIFO retains at least one mount/provider.
 */
bool vfs_reclaim_pending(void) {return retired_count!=0;}

/** @brief Finish a rootless mount without releasing failed provider state.
 * @param mount Privately owned detached mount retaining its code/context.
 * @return True after successful final destroy/free/module put, false when
 * finish asks for retry. Execution ownership required; no graph/module lock
 * spans callbacks. Failure consumes no ownership and never invokes destroy.
 * The filesystem user namespace survives retries and is released only after
 * the backing path or native backend has completed final teardown.
 */
static bool vfs_finish_retirement(struct mount *mount)
{
    if(real_mount(mount->bind_source.mnt)) {
        struct path backing=mount->bind_source;
        if(mount->propagation_backing)--real_mount(backing.mnt)->propagation_pins;
        if(vfs_notify_mount_retired)vfs_notify_mount_retired(mount);
        struct module *owner=mount->owner;
        struct user_namespace *user_ns=mount->user_ns;
        mnt_idmap_put(mount->mnt.mnt_idmap);
        kernel_free(mount->source);kernel_free(mount);
        vfs_path_put(&backing);put_user_ns(user_ns);module_put(owner);return true;
    }
    if(mount->ops->finish && mount->ops->finish(mount->context))return false;
    if(vfs_notify_mount_retired)vfs_notify_mount_retired(mount);
    struct module *owner=mount->owner;
    struct user_namespace *user_ns=mount->user_ns;
    if(mount->ops->destroy)mount->ops->destroy(mount->context);
    mnt_idmap_put(mount->mnt.mnt_idmap);
    kernel_free(mount->source);kernel_free(mount);put_user_ns(user_ns);module_put(owner);return true;
}

/** @brief Retry the initial bounded FIFO batch, retaining each failed owner.
 * @param budget Maximum attempts, zero leaves the queue unchanged.
 * @return Number successfully reclaimed; each initially pending mount is
 * attempted at most once. Execution ownership required, no allocation or
 * graph/module lock. Reentrant calls return zero while callbacks are active.
 */
uint32_t vfs_reclaim_mounts(uint32_t budget)
{
    if(!budget || !retired_mounts || reclaim_active)return 0;
    uint64_t attempts=retired_count<budget ? retired_count : budget;
    uint32_t reclaimed=0;reclaim_active=true;
    while(attempts-- && retired_mounts) {
        struct mount *mount=retired_mounts;retired_mounts=mount->next;--retired_count;
        if(!retired_mounts)retired_tail=&retired_mounts;
        mount->next=NULL;
        if(vfs_finish_retirement(mount))++reclaimed;
        else vfs_queue_retirement(mount);
    }
    reclaim_active=false;return reclaimed;
}

bool vfs_path_valid(const struct path *path)
{return path && real_mount(path->mnt) && path->dentry;}

bool vfs_path_equal(const struct path *left,const struct path *right)
{return vfs_path_valid(left) && vfs_path_valid(right) && path_equal(left, right);}

/** @copydoc vfs_path_is_mount_root */
bool vfs_path_is_mount_root(const struct path *path)
{return vfs_path_valid(path) && path->dentry==path->mnt->mnt_root;}

/** @copydoc vfs_path_mount_locked */
bool vfs_path_mount_locked(const struct path *path)
{return vfs_path_valid(path) && (path->mnt->mnt_flags & MNT_LOCKED);}

const struct storage_node *vfs_path_node(const struct path *path)
{return vfs_path_valid(path) ? &path->dentry->node : NULL;}
void *vfs_path_context(const struct path *path)
{return vfs_path_valid(path) ? real_mount(path->mnt)->context : NULL;}
/** @copydoc vfs_path_backend_context */
void *vfs_path_backend_context(const struct path *path,const struct vfs_backend_ops *ops)
{return vfs_path_valid(path) && real_mount(path->mnt)->ops==ops ? real_mount(path->mnt)->context : NULL;}

/** @copydoc vfs_path_user_namespace */
struct user_namespace *vfs_path_user_namespace(const struct path *path)
{return vfs_path_valid(path) ? real_mount(path->mnt)->user_ns : NULL;}

void vfs_path_get(const struct path *source,struct path *out)
{
    if(!out || source==out)return;
    *out=(struct path){0};if(!vfs_path_valid(source))return;
    *out = *source;
    path_get(out);
}

/** @brief Admit a writer on the exact attachment held by a regular-file OFD.
 * @param path Borrowed retained path, held until the matching release.
 * @return Zero, EINVAL for an invalid path, EROFS for either readonly layer,
 * or EOVERFLOW. Execution ownership serializes admission with remount; this
 * acquires no path, inode, backend write lease or allocation of its own.
 */
int vfs_path_write_get(const struct path *path)
{
    if(!vfs_path_valid(path))return -EINVAL;
    return mnt_want_write(path->mnt);
}

/** @brief Retire one attachment writer before giving up its holding path.
 * @param path Live retained path whose attachment owns the writer charge.
 * Execution ownership is required; no inode or path reference is consumed.
 */
void vfs_path_write_put(const struct path *path)
{
    mnt_drop_write(path->mnt);
}

/* The root has one permanent mount-owned reference. A child retains its
 * parent dentry once, independently of the number of paths to the child. */
void vfs_dentry_put(struct mount *mount,struct dentry *dentry)
{
    while(dentry && !--dentry->references) {
        struct dentry *parent=dentry->parent;
        if(parent) {
            struct dentry **link=&parent->children;
            while(*link && *link!=dentry)link=&(*link)->next;
            if(*link)*link=dentry->next;
        }
        if(vfs_notify_dentry_retired)vfs_notify_dentry_retired(mount,dentry);
        if (dentry->d_op && dentry->d_op->d_prune) dentry->d_op->d_prune(dentry);
        if (dentry->d_inode) {
            struct inode *inode = dentry->d_inode;
            if (inode->i_sb && inode->i_sb->s_op && inode->i_sb->s_op->evict_inode)
                inode->i_sb->s_op->evict_inode(inode);
            kfree(inode);
        }
        mount->ops->release(mount->context,&dentry->node,dentry->backend_pin);
        if(parent)kernel_free(dentry->name);
        kernel_free(dentry);dentry=parent;
    }
}

/** @brief Release final root ownership before finish or deferred reclamation.
 * @param mount Owned live reference or NULL, under execution ownership.
 * @return None. Lazy detach and final finish failure transfer the rootless
 * mount/provider pin to the FIFO; lazy detach never flushes in this path.
 * No allocation or graph/module lock spans callbacks.
 */
void vfs_mount_put(struct mount *mount)
{
    if(!mount || --mount->references)return;
    list_del_init(&mount->mnt_instance);
    vfs_lookup_cache_purge(mount);
    if(!real_mount(mount->bind_source.mnt))vfs_dentry_put(mount,mount->mnt.mnt_root);
    mount->mnt.mnt_root=NULL;
    if(mount->lazy_detached || !vfs_finish_retirement(mount))vfs_queue_retirement(mount);
}

void vfs_path_put(struct path *path)
{
    if(!vfs_path_valid(path))return;
    struct path old=*path;*path=(struct path){0};
    path_put(&old);
}

/** @brief Set diagnostic identity on a private unpublished mount.
 * @param mount Owned mount never exposed or published in a namespace.
 * @param source Backing label, which may be empty. @param filesystem Nonempty type name.
 * @param device Linux encoded device number.
 * @return Zero or negative errno; exposed or lazily detached mounts are busy.
 */
int vfs_mount_describe(struct mount *mount,const char *source,const char *filesystem,uint64_t device)
{
    if(!mount || !source || !filesystem || !filesystem[0])return -EINVAL;
    if(mount->mnt_ns || real_mount(mount->point.mnt) || mount->lazy_detached || mount->exposed_detached)return -EBUSY;
    size_t source_length=0,type_length=0;
    while(source[source_length])if(++source_length>=VFS_PATH_MAX)return -ENAMETOOLONG;
    while(filesystem[type_length]) {
        unsigned char c=filesystem[type_length];
        if(!((c>='a' && c<='z') || (c>='A' && c<='Z') ||
             (c>='0' && c<='9') || c=='_' || c=='-' || c=='.'))return -EINVAL;
        if(++type_length>VFS_NAME_MAX)return -ENAMETOOLONG;
    }
    char *identity=kernel_malloc(source_length+type_length+2);if(!identity)return -ENOMEM;
    __builtin_memcpy(identity,source,source_length+1);
    __builtin_memcpy(identity+source_length+1,filesystem,type_length+1);
    char *old=mount->source;mount->source=identity;
    mount->filesystem=identity+source_length+1;mount->device=device;
    if (mount->mnt.mnt_sb == &mount->sb) {
        mount->sb.s_dev = new_decode_dev(device);
        if (!mount->sb.s_type) {
            struct file_system_type *type = get_fs_type(filesystem);
            if (type && type->owner == mount->owner) mount->sb.s_type = type;
            if (type) put_filesystem(type);
        }
    }
    kernel_free(old);return 0;
}

/** @copydoc vfs_mount_set_source */
int vfs_mount_set_source(struct mount *mount,const char *source)
{
    if(!mount)return -EINVAL;
    return vfs_mount_describe(mount,source,mount->filesystem ? mount->filesystem : "none",mount->device);
}

/** @copydoc vfs_mount_set_user_namespace */
int vfs_mount_set_user_namespace(struct mount *mount,struct user_namespace *owner)
{
    if(!mount)return -EINVAL;
    if(mount->mnt_ns || real_mount(mount->point.mnt) || real_mount(mount->bind_source.mnt) ||
       mount->lazy_detached || mount->exposed_detached)return -EBUSY;
    struct user_namespace *old=mount->user_ns;
    mount->user_ns=get_user_ns(owner);
    mount->mnt.mnt_sb->s_user_ns = owner ? owner : &init_user_ns;
    put_user_ns(old);return 0;
}

/** @brief Construct an owned detached root after live provider admission.
 * @param ops Persistent callbacks with lookup/retain/release/same_node required.
 * @param context Borrowed backend transferred to final cleanup on success.
 * @param owner Provider code owner, NULL for builtin; must admit new references.
 * @param root Borrowed directory metadata, retained on success.
 * @param out Required owned mount output, empty on failure.
 * @return Zero or negative input/admission/allocation/provider errno. Captures
 * initial attachment defaults only after code/root admission. Execution
 * ownership required; no module/graph lock spans callbacks; rolls back its
 * own root/code pins, leaving context cleanup to caller on creation failure.
 */
int vfs_mount_new(const struct vfs_backend_ops *ops,void *context,struct module *owner,
                   const struct storage_node *root,struct mount **out)
{
    if(!out)return -EINVAL;*out=NULL;
    if(!ops || !ops->lookup || !ops->retain || !ops->release || !ops->same_node ||
       !root || root->type!=RELIEFOS_FS_TYPE_DIR)return -EINVAL;
    if(!try_module_get(owner))return -ENODEV;
    struct mount *mount=kernel_malloc(sizeof(*mount));
    if(!mount){module_put(owner);return -ENOMEM;}
    *mount=(struct mount){.ops=ops,.context=context,.owner=owner,.references=1};
    mount->mnt.mnt_root=kernel_malloc(sizeof(*mount->mnt.mnt_root)+1);
    if(!mount->mnt.mnt_root){kernel_free(mount);module_put(owner);return -ENOMEM;}
    *mount->mnt.mnt_root=(struct dentry){.node=*root,.references=1,
        .name=(char *)(mount->mnt.mnt_root+1)};mount->mnt.mnt_root->name[0]=0;
    int rc=ops->retain(context,root,&mount->mnt.mnt_root->backend_pin);
    if(rc){kernel_free(mount->mnt.mnt_root);kernel_free(mount);module_put(owner);return rc;}
    mount->mnt_id_unique = atomic64_inc_return(&mnt_id_ctr);
    mount->sb = (struct super_block) {
        .s_fs_info = context, .s_root = mount->mnt.mnt_root, .s_user_ns = &init_user_ns,
        .s_flags = vfs_super_flags(mount), .s_blocksize = 4096,
    };
    INIT_LIST_HEAD(&mount->sb.s_mounts);
    list_add_tail(&mount->mnt_instance, &mount->sb.s_mounts);
    mount->mnt.mnt_sb = &mount->sb;
    mount->mnt.mnt_root->d_sb = &mount->sb;
    mount->mnt.mnt_idmap = &nop_mnt_idmap;
    if (ops->mount_flags) set_mount_flags(mount, vfs_policy_bits(ops->mount_flags(context)));
    if(vfs_notify_mount_created)vfs_notify_mount_created(mount);
    if(vfs_notify_dentry_created)vfs_notify_dentry_created(mount,mount->mnt.mnt_root);
    *out=mount;return 0;
}

int vfs_path_anonymous(struct mount *mount,const struct storage_node *node,struct path *out)
{
    if(!out)return -EINVAL;*out=(struct path){0};
    if(!mount || !node || (node->type!=RELIEFOS_FS_TYPE_FILE && node->type!=RELIEFOS_FS_TYPE_FIFO))return -EINVAL;
    struct dentry *dentry=kernel_malloc(sizeof(*dentry));if(!dentry)return -ENOMEM;
    *dentry=(struct dentry){.parent=mount->mnt.mnt_root,.node=*node,.disconnected=true};
    int rc=mount->ops->retain(mount->context,node,&dentry->backend_pin);
    if(rc){kernel_free(dentry);return rc;}
    dentry->d_sb = mount->mnt.mnt_sb;
    ++mount->mnt.mnt_root->references;
    if(vfs_notify_dentry_created)vfs_notify_dentry_created(mount,dentry);
    struct path value={&mount->mnt,dentry};vfs_path_get(&value,out);return 0;
}

/** @brief Observe the next attachment ID without reserving it.
 * @return VFS-wide publication cursor, or zero when exhausted. The caller
 * holds execution ownership, as for all mount graph operations.
 */
uint64_t vfs_mount_next_id(void) {return next_mount_id;}

/** @brief Observe the next globally unique peer group ID without reserving it.
 * @return Next unassigned group or zero when exhausted; execution-owned.
 */
uint64_t vfs_mount_next_peer_id(void) {return next_peer_id;}

/** @brief Retain an unpublished mount as the permanent namespace anchor.
 * @param ns Borrowed empty namespace. @param root Borrowed unpublished root.
 * @return Zero or negative errno, including exhaustion of VFS-wide mount IDs.
 * Previously lazily detached roots are rejected; exposed roots are published.
 */
int vfs_namespace_init(struct mnt_namespace *ns,struct mount *root)
{
    if(!ns || ns->root || ns->mount_list || !root || root->mnt_ns || real_mount(root->point.mnt) || root->lazy_detached)return -EINVAL;
    if(!next_mount_id)return -EOVERFLOW;
    int err = ns_alloc_inum(&ns->ns);
    if (err) return err;
    ns->ns.ops = &mntns_operations;
    refcount_set(&ns->ns.count, 1);
    ++root->references;root->mnt_ns=ns;root->exposed_detached=false;
    root->mnt_id=next_mount_id++;root->next=NULL;
    ns->root=root;ns->mount_list=root;
    mnt_add_to_ns(ns, root);
    return 0;
}

/** @brief Find the attachment immediately covering an exact retained slot.
 * @param ns Borrowed execution-owned namespace.
 * @param path Borrowed parent mount/dentry pair, never a textual pathname.
 * @return Borrowed immediate cover or NULL; does not follow the mount stack.
 */
static struct mount *vfs_covering(const struct mnt_namespace *ns,const struct path *path)
{
    for(struct mount *mount=ns->mount_list;mount;mount=mount->next)
        if(vfs_path_equal(&mount->point,path))return mount;
    return NULL;
}

void vfs_follow_mounts(const struct mnt_namespace *ns,struct path *path)
{
    struct mount *cover;
    while((cover=vfs_covering(ns,path))) {
        struct path next={&cover->mnt,cover->mnt.mnt_root},owned={0};vfs_path_get(&next,&owned);
        vfs_path_put(path);*path=owned;
    }
}

int vfs_namespace_root(const struct mnt_namespace *ns,struct path *out)
{
    if(!out)return -EINVAL;*out=(struct path){0};
    if(!ns || !ns->root)return -ENOENT;
    struct path root={&ns->root->mnt,ns->root->mnt.mnt_root};vfs_path_get(&root,out);
    vfs_follow_mounts(ns,out);return 0;
}

/** @copydoc vfs_mount_detached_root */
int vfs_mount_detached_root(struct mount *mount,struct path *out)
{
    if(!out)return -EINVAL;
    *out=(struct path){0};
    if(!mount || !mount->mnt.mnt_root)return -EINVAL;
    if(mount->mnt_ns || real_mount(mount->point.mnt) || mount->lazy_detached)return -EBUSY;
    struct path root={&mount->mnt,mount->mnt.mnt_root};
    vfs_path_get(&root,out);
    mount->exposed_detached=true;
    return 0;
}

/** @brief Check mount ancestry by retained topology rather than pathname.
 * @param root Borrowed candidate subtree root.
 * @param mount Borrowed attachment to test.
 * @return True if mount is root or reaches it through parent edges.
 */
static bool vfs_mount_below(const struct mount *root,const struct mount *mount)
{
    for(;mount;mount=real_mount(mount->point.mnt))if(mount==root)return true;
    return false;
}

/** @brief Synchronize one live or departing mount's weak list membership.
 * @param mount Attachment with updated namespace and propagation fields.
 * Only shared and slave mounts in a live namespace are registered; no mount
 * or namespace reference is taken. Requires the VFS execution writer.
 */
static void vfs_update_propagation(struct mount *mount)
{
    if (mount->mnt_group_id) {
        mount->mnt.mnt_flags &= ~MNT_SHARED_MASK;
        mount->mnt.mnt_flags |= MNT_SHARED;
    } else mount->mnt.mnt_flags &= ~MNT_SHARED;
    if(mount->mnt_ns && (mount->mnt_group_id || mount->mnt_master)) {
        if(mount->propagation_link)return;
        mount->propagation_next=propagation_mounts;
        mount->propagation_link=&propagation_mounts;
        if(propagation_mounts)propagation_mounts->propagation_link=&mount->propagation_next;
        propagation_mounts=mount;
    } else if(mount->propagation_link) {
        *mount->propagation_link=mount->propagation_next;
        if(mount->propagation_next)mount->propagation_next->propagation_link=mount->propagation_link;
        mount->propagation_link=NULL;mount->propagation_next=NULL;
    }
}

/** @brief Leave a global peer group without orphaning downstream attachments.
 * @param mount Live departing member (a nonmember is unchanged).
 * @return A live peer, or the old master if no peer remains. If the group
 * survives, its receivers stay with the group; otherwise they inherit its
 * master. The caller must finish updating the departing mount's membership.
 * These weak edges never pin a mount or a namespace.
 */
static struct mount *vfs_leave_peer_group(struct mount *mount)
{
    struct mount *upstream=mount->mnt_master;
    if(!mount->mnt_group_id)return upstream;
    for(struct mount *peer=propagation_mounts;peer;peer=peer->propagation_next) {
        if(peer==mount || peer->mnt_group_id!=mount->mnt_group_id)continue;
        upstream=peer;
        if(peer->mnt.mnt_root==mount->mnt.mnt_root)break;
    }
    for(struct mount *other=propagation_mounts,*next;other;other=next) {
        next=other->propagation_next;
        if(other->mnt_master!=mount)continue;
        other->mnt_master=upstream;vfs_update_propagation(other);
        vfs_namespace_changed(other->mnt_ns);
    }
    mount->mnt_group_id=0;
    return upstream;
}

/** @brief Apply one supported propagation type to selected live attachments.
 * @param ns Borrowed namespace under execution ownership.
 * @param path Retained exact root of the selected live mount.
 * @param flags One propagation selector and optional MS_REC.
 * @return Zero or negative errno. The whole change is validated before
 * editing any mount or advancing the global group ID counter. Making a slave
 * retains an upstream group if available; private and unbindable clear the
 * selected attachment's propagation membership. All downstream graphs are
 * relinked before a selected mount loses its group.
 * No allocation, backend callback or access-policy change.
 */
int vfs_mount_set_propagation(struct mnt_namespace *ns,const struct path *path,uint64_t flags)
{
    uint64_t type=flags&~MS_REC;
    if(!type || (type&(type-1)) || (type&~VFS_PROPAGATION_MASK))return -EINVAL;
    if(!ns || !vfs_path_valid(path) || real_mount(path->mnt)->mnt_ns!=ns || path->dentry!=path->mnt->mnt_root)
        return -EINVAL;
    struct mount *root=real_mount(path->mnt);
    bool recursive=(flags&MS_REC)!=0;
    uint64_t next=next_peer_id;
    if(type==MS_SHARED) {
        for(struct mount *mount=recursive ? ns->mount_list : root;mount;
            mount=recursive ? mount->next : NULL) {
            if(mount->mnt_group_id || !vfs_mount_below(root,mount))continue;
            if(!next)return -EOVERFLOW;
            ++next;
        }
    }
    for(struct mount *mount=recursive ? ns->mount_list : root;mount;
        mount=recursive ? mount->next : NULL) {
        if(!vfs_mount_below(root,mount))continue;
        if(type==MS_SHARED) {
            if(!mount->mnt_group_id)mount->mnt_group_id=next_peer_id++;
            mount->mnt.mnt_flags &= ~MNT_UNBINDABLE;
        } else if(type==MS_SLAVE) {
            if(mount->mnt_group_id)mount->mnt_master=vfs_leave_peer_group(mount);
        } else {
            vfs_leave_peer_group(mount);
            mount->mnt_master=NULL;
            if (type == MS_UNBINDABLE) mount->mnt.mnt_flags |= MNT_UNBINDABLE;
            else mount->mnt.mnt_flags &= ~MNT_UNBINDABLE;
        }
        vfs_update_propagation(mount);
    }
    vfs_namespace_changed(ns);
    return 0;
}

/** @brief Prepare an unattached inode view of an existing filesystem.
 * @param view Valid source path; supplies the root and attachment policy.
 * @param backing Retained path to the same dentry, pinned for this view's lifetime.
 * @param propagation True for a replica or snapshot backend lifetime reference.
 * @param out Receives the privately owned clone on success, NULL on failure.
 * @return Zero or negative provider/admission/allocation errno. No new backend
 * is created, and the clone has no namespace membership or inotify registration.
 */
static int vfs_bind_clone(const struct path *view,const struct path *backing,
                           bool propagation,struct mount **out)
{
    *out=NULL;
    struct mount *original=real_mount(view->mnt);
    if(!try_module_get(original->owner))return -ENODEV;
    struct mount *mount=kernel_malloc(sizeof(*mount));
    if(!mount){module_put(original->owner);return -ENOMEM;}
    *mount=(struct mount){.ops=original->ops,.context=original->context,
        .owner=original->owner,.user_ns=get_user_ns(original->user_ns),
        .references=1,.mnt_id_unique=atomic64_inc_return(&mnt_id_ctr),
        .propagation_backing=propagation};
    mount->mnt = original->mnt;
    list_add_tail(&mount->mnt_instance, &mount->mnt.mnt_sb->s_mounts);
    mount->mnt.mnt_flags &= ~MNT_INTERNAL_FLAGS;
    mount->mnt.mnt_idmap = mnt_idmap_get(mnt_idmap(&original->mnt));
    mount->mnt.mnt_root = view->dentry;
    vfs_path_get(backing,&mount->bind_source);
    if(propagation)++real_mount(backing->mnt)->propagation_pins;
    int rc=vfs_mount_describe(mount,original->source ? original->source : "none",
        original->filesystem ? original->filesystem : "none",original->device);
    if(rc)vfs_mount_put(mount);
    else *out=mount;
    return rc;
}

/** @copydoc vfs_mount_clone_root */
int vfs_mount_clone_root(const struct path *root,struct mount **out)
{
    if(!out)return -EINVAL;
    *out=NULL;
    if(!vfs_path_valid(root) || root->dentry!=root->mnt->mnt_root)return -EINVAL;
    return vfs_bind_clone(root,root,false,out);
}

struct vfs_mount_batch {
    struct mount *pending;
    uint64_t next_id,next_peer_id;
};

/** @brief Add one privately owned mount reference to an unpublished batch.
 * @param batch Staging list ordered from newest to oldest for rollback.
 * @param mount Prepared mount; its reference transfers to the batch.
 * @param point Borrowed exact destination, retained by the staged mount.
 */
static void vfs_stage_mount(struct vfs_mount_batch *batch,struct mount *mount,
                            const struct path *point)
{
    mount->mnt_id=batch->next_id++;
    vfs_path_get(point,&mount->point);
    mount->next=batch->pending;batch->pending=mount;
}

/** @brief Transfer an attachment to another exact parent slot.
 * @param mount Live or staged mount whose old mountpoint is retained.
 * @param point Borrowed new slot, retained before releasing the old one.
 * Caller excludes topology cycles and holds both graphs through the update.
 */
static void vfs_replace_mountpoint(struct mount *mount,const struct path *point)
{
    struct path replacement={0},old=mount->point;
    vfs_path_get(point,&replacement);mount->point=replacement;vfs_path_put(&old);
}

/** @brief Roll back all staged mounts or publish them together without allocation.
 * @param snapshot New graph when staging a namespace snapshot, otherwise NULL.
 * @param batch Owned unpublished mounts and tentative ID counters.
 * @param status Nonzero to discard, zero to commit all changes.
 * @return The supplied status. Rollback releases descendants before parents;
 * no graph or ID cursor changes on error. At commit, publish in reverse
 * staging order so a new child can inherit its parent's namespace, or use
 * the supplied snapshot namespace for the entire tree. Rehang existing
 * receiver stacks on their newly inserted mount roots.
 */
static int vfs_finish_mount_batch(struct mnt_namespace *snapshot,struct vfs_mount_batch *batch,int status)
{
    if(status) {
        while(batch->pending) {
            struct mount *mount=batch->pending;batch->pending=mount->next;
            mount->next=NULL;vfs_path_put(&mount->point);vfs_mount_put(mount);
        }
        return status;
    }
    struct mount *ordered=NULL;
    while(batch->pending) {
        struct mount *mount=batch->pending;batch->pending=mount->next;
        mount->next=ordered;ordered=mount;
    }
    while(ordered) {
        struct mount *mount=ordered;ordered=mount->next;
        struct mnt_namespace *ns=snapshot ? snapshot : real_mount(mount->point.mnt)->mnt_ns;
        mount->mnt_ns=ns;mount->exposed_detached=false;
        mount->next=ns->mount_list;ns->mount_list=mount;
        mnt_add_to_ns(ns, mount);
        vfs_update_propagation(mount);
        if(mount->staged_cover) {
            struct path root={&mount->mnt,mount->mnt.mnt_root};
            vfs_replace_mountpoint(mount->staged_cover,&root);
            mount->staged_cover=NULL;
        }
        if(!mount->notify_link && vfs_notify_mount_created)vfs_notify_mount_created(mount);
        vfs_namespace_changed(ns);
    }
    next_mount_id=batch->next_id;next_peer_id=batch->next_peer_id;
    return 0;
}

/** @brief Find a copied attachment by walking two lists in the same order.
 * @param source Parallel original inventory, unchanged during the snapshot.
 * @param copies Prepared mount inventory in the same order as source.
 * @param match Original attachment to map, or NULL.
 * @return Borrowed corresponding copy; NULL for a detached or absent mount.
 * Uses no source scratch fields or depth-dependent stack.
 */
static struct mount *vfs_snapshot_mount(const struct mount *source,
                                            struct mount *copies,const struct mount *match)
{
    if(!match)return NULL;
    for(;source;source=source->next,copies=copies->next)
        if(source==match)return copies;
    return NULL;
}

/** @brief Validate an optional task path before preparing a snapshot.
 * @param source Live source graph, borrowed.
 * @param path Optional owned path slot, borrowed for validation.
 * @return Zero for a source member, already detached path or empty slot;
 * otherwise EINVAL or EXDEV. No reference or state changes.
 */
static int vfs_snapshot_path_check(const struct mnt_namespace *source,const struct path *path)
{
    if(!path || (!real_mount(path->mnt) && !path->dentry))return 0;
    if(!vfs_path_valid(path))return -EINVAL;
    return vfs_path_walkable(source,path) ? 0 : -EXDEV;
}

/** @brief Replace a held task path with the matching snapshot attachment.
 * @param path Optional owned path, unchanged if it has no copy.
 * @param copy Borrowed published attachment for the same held dentry, or NULL.
 * Retains the new pair before releasing the source reference.
 */
static void vfs_snapshot_rebind(struct path *path,struct mount *copy)
{
    if(!copy)return;
    struct path old=*path,replacement={&copy->mnt,old.dentry};
    vfs_path_get(&replacement,path);vfs_path_put(&old);
}

/** @brief Preserve restrictions and coverage inherited from another owner.
 * @param mount Private staged attachment under execution ownership.
 * Captures effective readonly before locking policy, including all atime bits.
 * No allocation or backend changes. Existing locks remain in force.
 */
static void vfs_lock_inherited_mount(struct mount *mount)
{
    unsigned int flags = mount->mnt.mnt_flags;
    if (vfs_super_flags(mount) & MS_RDONLY) flags |= MNT_READONLY;
    if (flags & MNT_READONLY) flags |= MNT_LOCK_READONLY;
    if (flags & MNT_NOEXEC) flags |= MNT_LOCK_NOEXEC;
    if (flags & MNT_NODEV) flags |= MNT_LOCK_NODEV;
    if (flags & MNT_NOSUID) flags |= MNT_LOCK_NOSUID;
    mount->mnt.mnt_flags = flags | MNT_LOCKED | MNT_LOCK_ATIME;
}

/** @brief Clone every attachment and then publish exact graph relationships.
 * @param dest Empty caller-owned namespace at its final address.
 * @param source Live source graph, stable under execution ownership.
 * @param owner Borrowed authority scope retained only after staging succeeds.
 * @param root Optional owned task root to rebind, empty or detached allowed.
 * @param cwd Optional owned working directory to rebind, empty or detached allowed.
 * @return Zero or negative errno before publishing any change. Copies retain
 * the native backing, not intermediate attachment references. Topology is
 * translated only after every allocation succeeds. Changing authority turns
 * shared mounts into downstream slaves and locks inherited restrictions.
 */
static int vfs_namespace_snapshot_owned(struct mnt_namespace *dest,const struct mnt_namespace *source,
                                       struct user_namespace *owner,
                                       struct path *root,struct path *cwd)
{
    if(!dest || !source || dest->root || dest->mount_list || dest->user_ns || !source->root)return -EINVAL;
    if(root==cwd)cwd=NULL;
    int rc=vfs_snapshot_path_check(source,root);
    if(!rc)rc=vfs_snapshot_path_check(source,cwd);
    if(rc)return rc;

    struct vfs_mount_batch batch={.next_id=next_mount_id,.next_peer_id=next_peer_id};
    struct mount **tail=&batch.pending;
    for(struct mount *mount=source->mount_list;mount;mount=mount->next) {
        if(!batch.next_id){rc=-EOVERFLOW;break;}
        struct mount *backing=mount;
        while(real_mount(backing->bind_source.mnt))backing=real_mount(backing->bind_source.mnt);
        struct path view={&mount->mnt,mount->mnt.mnt_root},pin={&backing->mnt,mount->mnt.mnt_root};
        struct mount *copy;
        rc=vfs_bind_clone(&view,&pin,true,&copy);
        if(rc)break;
        *tail=copy;tail=&copy->next;++batch.next_id;
    }
    if (!rc) rc = ns_alloc_inum(&dest->ns);
    if(rc)return vfs_finish_mount_batch(dest,&batch,rc);
    dest->ns.ops = &mntns_operations;
    refcount_set(&dest->ns.count, 1);

    /* Preserve the list's newest-first ID order, not just its topology. A
     * move can leave an attachment under a parent with a higher ID. */
    uint64_t id=batch.next_id;
    struct mount *copy=batch.pending;
    for(const struct mount *mount=source->mount_list;mount;mount=mount->next,copy=copy->next) {
        copy->mnt_id=--id;
        bool different_owner=owner!=source->user_ns;
        copy->mnt_group_id=different_owner ? 0 : mount->mnt_group_id;
        copy->propagation_copy=mount->propagation_copy;
        copy->mnt_master=different_owner && mount->mnt_group_id ? (struct mount *)mount : mount->mnt_master;
        if(different_owner)vfs_lock_inherited_mount(copy);
        struct mount *parent = vfs_snapshot_mount(source->mount_list, batch.pending, real_mount(mount->point.mnt));
        struct path point = { parent ? &parent->mnt : NULL, mount->point.dentry };
        vfs_path_get(&point,&copy->point);
    }
    struct mount *root_copy=root ? vfs_snapshot_mount(source->mount_list,batch.pending,real_mount(root->mnt)) : NULL;
    struct mount *cwd_copy=cwd ? vfs_snapshot_mount(source->mount_list,batch.pending,real_mount(cwd->mnt)) : NULL;
    dest->user_ns=get_user_ns(owner);
    dest->root=vfs_snapshot_mount(source->mount_list,batch.pending,source->root);
    vfs_finish_mount_batch(dest,&batch,0);
    mnt_ns_tree_add(dest);
    vfs_snapshot_rebind(root,root_copy);vfs_snapshot_rebind(cwd,cwd_copy);
    return 0;
}

/** @copydoc vfs_namespace_snapshot */
int vfs_namespace_snapshot(struct mnt_namespace *dest,const struct mnt_namespace *source,
                           struct path *root,struct path *cwd)
{
    return vfs_namespace_snapshot_owned(dest,source,source ? source->user_ns : NULL,root,cwd);
}

/** @brief Retire and free a heap-owned graph when its last reference is gone.
 * @param ns Managed namespace with zero remaining references, execution-owned.
 * Mounts and backends may outlive it through ordinary paths and deferred puts.
 */
static void vfs_namespace_release_snapshot(struct mnt_namespace *ns)
{
    vfs_namespace_retire(ns);kernel_free(ns);
}

/** @brief Prepare a managed snapshot without exposing a partially copied graph.
 * @param source Borrowed live source graph. @param root Optional owned root slot.
 * @param cwd Optional owned cwd slot. @param out Required owned graph output.
 * @return Zero or negative errno; publication transfers one graph reference.
 * Paths are unchanged on failure. Requires VFS execution ownership.
 */
int vfs_namespace_clone(const struct mnt_namespace *source,struct path *root,
                        struct path *cwd,struct mnt_namespace **out)
{
    return vfs_namespace_clone_owned(source,source ? source->user_ns : NULL,root,cwd,out);
}

/** @copydoc vfs_namespace_clone_owned */
int vfs_namespace_clone_owned(const struct mnt_namespace *source,struct user_namespace *owner,
                              struct path *root,struct path *cwd,struct mnt_namespace **out)
{
    if(!out)return -EINVAL;*out=NULL;
    struct mnt_namespace *ns=kernel_malloc(sizeof(*ns));if(!ns)return -ENOMEM;
    *ns=(struct mnt_namespace){0};
    int rc=vfs_namespace_snapshot_owned(ns,source,owner,root,cwd);
    if(rc){kernel_free(ns);return rc;}
    ns->release=vfs_namespace_release_snapshot;
    *out=ns;return 0;
}

/** @brief Test whether one connected dentry lies inside a directory view.
 * @param dentry Borrowed candidate. @param root Borrowed directory boundary.
 * @return True for the boundary itself or a descendant connected to it.
 */
static bool vfs_dentry_below(const struct dentry *dentry,const struct dentry *root)
{
    for (; dentry; dentry = dentry->parent) {
        if (dentry == root) return true;
        if (dentry->disconnected) break;
    }
    return false;
}

/** @brief Check whether a live mount root lies under a retained viewing path.
 * @param mount Borrowed attachment in the viewing root's namespace.
 * @param root Borrowed viewing boundary, which may be inside a mount.
 * @return Whether retained parent and dentry edges reach the boundary.
 * Does not replay paths or follow overmounts.
 */
bool vfs_mount_under_root(const struct mount *mount,const struct path *root)
{
    const struct dentry *dentry=mount->mnt.mnt_root;
    for(;mount!=real_mount(root->mnt);mount=real_mount(mount->point.mnt)) {
        if(!real_mount(mount->point.mnt) || !vfs_dentry_below(dentry,mount->mnt.mnt_root))return false;
        dentry=mount->point.dentry;
    }
    return vfs_dentry_below(dentry,root->dentry);
}

/** @brief Find the closest upstream peer group with a mount in this view.
 * @param mount Borrowed live attachment in the viewing namespace.
 * @param root Retained root of the mount table view.
 * @return Global group ID, even if the master itself is abroad, or zero if
 * no upstream member lies within the view. Requires VFS execution ownership.
 */
uint64_t vfs_mount_dominating_group(const struct mount *mount,const struct path *root)
{
    for(const struct mount *master=mount->mnt_master;master;master=master->mnt_master)
        for(const struct mount *peer=propagation_mounts;peer;peer=peer->propagation_next)
            if(peer->mnt_group_id==master->mnt_group_id && peer->mnt_ns==mount->mnt_ns && vfs_mount_under_root(peer,root))
                return master->mnt_group_id;
    return 0;
}

/** @brief Measure the downward propagation distance from a shared origin.
 * @param origin Borrowed attachment sending the event.
 * @param receiver Borrowed live candidate attachment in any namespace.
 * @param depth Receives zero for peers, positive for downstream groups.
 * @return True for a peer or downstream receiver, including origin itself
 * if shared. Following upstream edges cannot route an event back upstream.
 */
static bool vfs_propagation_depth(const struct mount *origin,const struct mount *receiver,
                                  uint64_t *depth)
{
    *depth=0;
    if(!origin->mnt_group_id)return false;
    for(;receiver;receiver=receiver->mnt_master,++*depth)
        if(receiver->mnt_group_id==origin->mnt_group_id)return true;
    return false;
}

/** @brief Find a staged view from a particular receiver's peer group.
 * @param batch Borrowed batch for this single propagation event.
 * @param receiver Borrowed live shared destination parent.
 * @param origin Event root; a move leaves it live at its old mountpoint until commit.
 * @param target Exact future mountpoint of the event root.
 * @return The event root for the origin group, a prepared receiver, or NULL.
 * Submounts of staged trees cannot match a live destination parent.
 */
static struct mount *vfs_staged_peer(const struct vfs_mount_batch *batch,
                                         const struct mount *receiver,struct mount *origin,
                                         const struct path *target)
{
    if(receiver->mnt_group_id==real_mount(target->mnt)->mnt_group_id)return origin;
    for(struct mount *mount=batch->pending;mount;mount=mount->next) {
        const struct mount *parent=real_mount(mount->point.mnt);
        if(mount->point.dentry==target->dentry && parent->mnt_ns &&
           parent->mnt_group_id==receiver->mnt_group_id)return mount;
    }
    return NULL;
}

/** @brief Find the next direct submount within the selected directory view.
 * @param view The original mount and the directory bounding its subtree.
 * @param candidate Start of a suffix of the unchanged namespace mount list.
 * @param out Receives a borrowed bindable child or NULL at the end.
 * @return Zero or EPERM when pruning an inherited locked unbindable cover
 * would expose underlying content. An unlocked unbindable branch is skipped.
 */
static int vfs_bind_child_mount(const struct path *view,struct mount *candidate,
                                struct mount **out)
{
    *out=NULL;
    for(;candidate;candidate=candidate->next) {
        if(candidate->point.mnt != view->mnt ||
           !vfs_dentry_below(candidate->point.dentry,view->dentry))continue;
        if(!IS_MNT_UNBINDABLE(candidate)){*out=candidate;return 0;}
        if((candidate->mnt.mnt_flags & MNT_LOCKED))return -EPERM;
    }
    return 0;
}

enum vfs_mount_copy { VFS_COPY_BIND,VFS_COPY_PEER,VFS_COPY_SLAVE };

/** @brief Stage one bind tree using previously resolved path identities.
 * @param batch Transaction owning all clones, including partial trees on error.
 * @param source Source view in the live graph or a previously staged tree.
 * @param target Borrowed retained destination for this tree.
 * @param mounts Fixed inventory of source attachments for a recursive walk.
 * @param recursive True to copy bindable child mounts.
 * @param shared True if the destination parent is shared.
 * @param kind A direct bind, or a replay sharing or following the source group.
 * @param lock_tree Lock copies crossing from the event owner's authority.
 * @param out Receives the staged tree root, possibly NULL on failure.
 * @return Zero or negative errno. No backend graph changes or path replay.
 */
static int vfs_stage_bind_tree(struct vfs_mount_batch *batch,const struct path *source,
                              const struct path *target,struct mount *mounts,
                              bool recursive,bool shared,enum vfs_mount_copy kind,bool lock_tree,
                              struct mount **out)
{
    struct path view=*source,point=*target;
    *out=NULL;
    for(;;) {
        if(!batch->next_id)return -EOVERFLOW;
        uint64_t group=kind==VFS_COPY_SLAVE ? 0 :
            (real_mount(view.mnt)->mnt_group_id ? real_mount(view.mnt)->mnt_group_id : real_mount(view.mnt)->staged_peer_group);
        if(shared && !group) {
            if(!batch->next_peer_id)return -EOVERFLOW;
            group=batch->next_peer_id++;
        }
        struct mount *copy;
        /* Parallel views retain the same backing with the same pin type.
         * A replica of a native tree holds an internal lifetime pin, not an
         * ordinary bind that would make the moved mount busy. */
        bool replay=kind!=VFS_COPY_BIND && real_mount(real_mount(view.mnt)->bind_source.mnt);
        bool propagation=kind!=VFS_COPY_BIND && (!replay || real_mount(view.mnt)->propagation_backing);
        const struct path *backing=replay ? &real_mount(view.mnt)->bind_source : &view;
        int rc=vfs_bind_clone(&view,backing,propagation,&copy);
        if(rc)return rc;
        copy->mnt_group_id=group;
        copy->mnt_master=kind==VFS_COPY_SLAVE ? real_mount(view.mnt) : real_mount(view.mnt)->mnt_master;
        copy->propagation_copy=kind!=VFS_COPY_BIND;
        if(lock_tree)vfs_lock_inherited_mount(copy);
        vfs_stage_mount(batch,copy,&point);
        if(!*out){*out=copy;copy->mnt.mnt_flags &= ~MNT_LOCKED;}
        if(!recursive)return 0;

        /* Walk the two trees in step. Their mountpoint dentries are shared;
         * only the parent attachment changes. The inventory stays fixed. */
        struct mount *child=NULL;
        rc=vfs_bind_child_mount(&view,mounts,&child);
        if(rc)return rc;
        while(!child && view.mnt != source->mnt) {
            struct mount *previous=real_mount(view.mnt);
            copy=real_mount(copy->point.mnt);
            view=(struct path){previous->point.mnt,copy->mnt.mnt_root};
            rc=vfs_bind_child_mount(&view,previous->next,&child);
            if(rc)return rc;
        }
        if(!child)return 0;
        view=(struct path){&child->mnt,child->mnt.mnt_root};
        point=(struct path){&copy->mnt,child->point.dentry};
    }
}

/** @brief Stage the peers and downstream receivers in all live namespaces.
 * @param batch Owns all prepared replicas and, for an attach or bind, the origin.
 * @param origin Borrowed event root, live at its old location for a move.
 * @param target Exact destination for the event root.
 * @param recursive True to copy the origin's bindable descendants.
 * @return Zero or negative errno. Parents are visited before their slaves;
 * each receiving peer group shares one new group per copied attachment.
 * A group with no matching directory view is skipped as a recipient but
 * does not block eligible descendants from receiving the event. An existing
 * cover is reparented only at commit so it remains visible above the copy.
 */
static int vfs_stage_propagation(struct vfs_mount_batch *batch,
                                 struct mount *origin,const struct path *target,bool recursive)
{
    if(!real_mount(target->mnt)->mnt_group_id)return 0;
    for(uint64_t level=0;;++level) {
        bool deeper=false;
        for(struct mount *peer=propagation_mounts;peer;peer=peer->propagation_next) {
            uint64_t depth;
            if(peer==real_mount(target->mnt) || !vfs_propagation_depth(real_mount(target->mnt),peer,&depth) ||
               !vfs_dentry_below(target->dentry,peer->mnt.mnt_root))continue;
            if(depth>level){deeper=true;continue;}
            if(depth!=level)continue;
            struct path point={&peer->mnt,target->dentry};

            struct mount *prior=peer->mnt_group_id ? vfs_staged_peer(batch,peer,origin,target) : NULL;
            enum vfs_mount_copy kind=prior ? VFS_COPY_PEER : VFS_COPY_SLAVE;
            for(struct mount *master=peer->mnt_master;!prior && master;master=master->mnt_master)
                prior=vfs_staged_peer(batch,master,origin,target);
            /* Depth guarantees a staged ancestor; the origin always exists. */
            if(!prior)return -EINVAL;
            struct path view={&prior->mnt,prior->mnt.mnt_root};
            struct mount *copy;
            struct mount *inventory=prior->mnt_ns ? prior->mnt_ns->mount_list : batch->pending;
            int rc=vfs_stage_bind_tree(batch,&view,&point,inventory,recursive,peer->mnt_group_id!=0,
                                        kind,peer->mnt_ns->user_ns!=real_mount(target->mnt)->mnt_ns->user_ns,&copy);
            if(rc)return rc;
            struct mount *cover=vfs_covering(peer->mnt_ns,&point);
            if(cover!=origin)copy->staged_cover=cover;
        }
        if(!deeper)return 0;
    }
}

/** @brief Publish a new mount and its downstream copies in one transaction.
 * @param ns Borrowed execution-owned namespace.
 * @param mount Caller-retained unpublished mount; membership takes its own ref.
 * @param target Borrowed retained directory path in ns.
 * @return Zero or negative errno, without consuming IDs or modifying the
 * mount on failure. An existing receiving stack stays above the new copy.
 */
int vfs_mount_attach(struct mnt_namespace *ns,struct mount *mount,const struct path *target)
{
    if(!ns || !ns->root || !mount || !vfs_path_valid(target))return -EINVAL;
    if(real_mount(target->mnt)->mnt_ns!=ns)return -EXDEV;
    if(target->dentry->node.type!=RELIEFOS_FS_TYPE_DIR)return -ENOTDIR;
    if(target->dentry->disconnected)return -ENOENT;
    if(mount->mnt_ns || real_mount(mount->point.mnt) || mount->lazy_detached || vfs_covering(ns,target))return -EBUSY;
    if(!next_mount_id)return -EOVERFLOW;
    struct vfs_mount_batch batch={.next_id=next_mount_id,.next_peer_id=next_peer_id};
    uint64_t old_id=mount->mnt_id,old_group=mount->mnt_group_id;
    if(real_mount(target->mnt)->mnt_group_id) {
        if(!batch.next_peer_id)return -EOVERFLOW;
        mount->mnt_group_id=batch.next_peer_id++;
    }
    ++mount->references;
    vfs_stage_mount(&batch,mount,target);
    int rc=vfs_stage_propagation(&batch,mount,target,false);
    rc=vfs_finish_mount_batch(NULL,&batch,rc);
    if(rc){mount->mnt_id=old_id;mount->mnt_group_id=old_group;}
    return rc;
}

static int attach_recursive_mnt(struct mnt_namespace *ns, struct mount *origin,
                                const struct path *target);

/** @copydoc vfs_mount_attach_path */
int vfs_mount_attach_path(struct mnt_namespace *ns,const struct path *source,
                          const struct path *target)
{
    if(!vfs_path_valid(source) || source->dentry!=source->mnt->mnt_root)return -EINVAL;
    struct mount *mount = real_mount(source->mnt);
    if (is_anon_ns(mount->mnt_ns)) return attach_recursive_mnt(ns, mount, target);
    if (mount->mnt_ns) return vfs_mount_move(ns, source, target);
    if(!real_mount(source->mnt)->exposed_detached || real_mount(source->mnt)->lazy_detached)return -EINVAL;
    return vfs_mount_attach(ns,real_mount(source->mnt),target);
}

/** @brief Publish a bind and all its downstream copies atomically.
 * @param ns Borrowed execution-owned namespace.
 * @param source Borrowed retained source path in ns.
 * @param target Borrowed retained destination path in ns, of compatible type.
 * @param recursive True to copy the source's bindable descendant branches.
 * @return Zero or negative errno without consuming IDs or partially publishing.
 * Rejects EINVAL when a nonrecursive bind omits locked inherited children,
 * and EPERM when recursive copying would prune a locked unbindable child.
 */
static int vfs_bind_tree(struct mnt_namespace *ns,const struct path *source,
                         const struct path *target,bool recursive)
{
    if(!ns || !ns->root || !vfs_path_valid(source) || !vfs_path_valid(target))return -EINVAL;
    bool nsfile = source->dentry->d_op == &ns_dentry_operations;
    if (nsfile) {
        struct ns_common *common = get_proc_ns(d_inode(source->dentry));
        if (common->ops == &mntns_operations &&
            ns->seq >= container_of(common, struct mnt_namespace, ns)->seq) return -EINVAL;
    }
    if ((!nsfile && real_mount(source->mnt)->mnt_ns != ns) || real_mount(target->mnt)->mnt_ns != ns)
        return -EXDEV;
    if((source->mnt->mnt_flags & MNT_UNBINDABLE))return -EINVAL;
    if((source->dentry->node.type==RELIEFOS_FS_TYPE_DIR)!=
       (target->dentry->node.type==RELIEFOS_FS_TYPE_DIR))return -ENOTDIR;
    if ((!nsfile && source->dentry->disconnected) || target->dentry->disconnected) return -ENOENT;
    if(vfs_covering(ns,target))return -EBUSY;
    if(!recursive)
        for(struct mount *child=ns->mount_list;child;child=child->next)
            if(child!=real_mount(source->mnt) && (child->mnt.mnt_flags & MNT_LOCKED) && vfs_mount_under_root(child,source))
                return -EINVAL;

    struct vfs_mount_batch batch={.next_id=next_mount_id,.next_peer_id=next_peer_id};
    struct mount *first;
    bool shared=real_mount(target->mnt)->mnt_group_id!=0;
    int rc=vfs_stage_bind_tree(&batch,source,target,ns->mount_list,recursive,shared,VFS_COPY_BIND,false,&first);
    if(!rc)rc=vfs_stage_propagation(&batch,first,target,recursive);
    return vfs_finish_mount_batch(NULL,&batch,rc);
}

/** @brief Publish one inode view without copying submounts.
 * @param ns Execution-owned namespace. @param source Retained source path.
 * @param target Retained destination path of compatible type.
 * @return Zero or negative errno without partial publication.
 * Omitting locked inherited children returns EINVAL. New root coverage is unlocked.
 */
int vfs_mount_bind(struct mnt_namespace *ns,const struct path *source,const struct path *target)
{
    return vfs_bind_tree(ns,source,target,false);
}

/** @brief Publish an inode view with independent copies of its bindable subtrees.
 * @param ns Execution-owned namespace. @param source Retained subtree root.
 * @param target Retained destination path of compatible type.
 * @return Zero or negative errno without partial publication.
 * Pruning locked unbindable descendants returns EPERM. The new root is
 * detachable; inherited descendant coverage and all policy locks survive.
 */
int vfs_mount_bind_recursive(struct mnt_namespace *ns,const struct path *source,
                              const struct path *target)
{
    return vfs_bind_tree(ns,source,target,true);
}

/** @brief Stage and publish a move into a shared parent and all its receivers.
 * @param ns Borrowed execution-owned namespace.
 * @param origin Live move root in ns; its old parent must not be shared.
 * @param target Retained uncovered path on a shared mount outside the tree.
 * @return Zero or negative errno; no mountpoints, live groups or ID counters
 * change on failure. The original mounts retain their IDs, policy and pins.
 */
static int vfs_move_into_shared(struct mnt_namespace *ns,struct mount *origin,
                                const struct path *target)
{
    for(struct mount *mount=ns->mount_list;mount;mount=mount->next)
        if(IS_MNT_UNBINDABLE(mount) && vfs_mount_below(origin,mount))return -EINVAL;

    struct vfs_mount_batch batch={.next_id=next_mount_id,.next_peer_id=next_peer_id};
    int rc=0;
    for(struct mount *mount=ns->mount_list;mount;mount=mount->next) {
        if(mount->mnt_group_id || !vfs_mount_below(origin,mount))continue;
        if(!batch.next_peer_id){rc=-EOVERFLOW;break;}
        mount->staged_peer_group=batch.next_peer_id++;
    }
    if(!rc)rc=vfs_stage_propagation(&batch,origin,target,true);
    for(struct mount *mount=ns->mount_list;mount;mount=mount->next) {
        if(!mount->staged_peer_group)continue;
        if(!rc){mount->mnt_group_id=mount->staged_peer_group;vfs_update_propagation(mount);}
        mount->staged_peer_group=0;
    }
    if(!rc)vfs_replace_mountpoint(origin,target);
    rc=vfs_finish_mount_batch(NULL,&batch,rc);
    if(!rc)vfs_namespace_changed(ns);
    return rc;
}

/** @brief Relocate a mount tree intact, propagating it under a shared parent.
 * @param ns Borrowed execution-owned namespace.
 * @param source Retained mounted root, excluding the namespace anchor.
 * @param target Retained destination path of compatible type in ns.
 * @return Zero or negative errno before mutation. Moving out of a shared
 * parent or moving any unbindable mount into a shared parent is invalid.
 * A locked inherited root returns EINVAL before staging or graph mutation.
 */
int vfs_mount_move(struct mnt_namespace *ns,const struct path *source,const struct path *target)
{
    if(!ns || !vfs_path_valid(source) || !vfs_path_valid(target))return -EINVAL;
    struct mount *mount=real_mount(source->mnt);
    if(mount->mnt_ns!=ns || real_mount(target->mnt)->mnt_ns!=ns)return -EXDEV;
    if(source->dentry!=mount->mnt.mnt_root)return -EINVAL;
    if((mount->mnt.mnt_flags & MNT_LOCKED))return -EINVAL;
    if(mount==ns->root || !real_mount(mount->point.mnt))return -EBUSY;
    if((source->dentry->node.type==RELIEFOS_FS_TYPE_DIR)!=
       (target->dentry->node.type==RELIEFOS_FS_TYPE_DIR))return -EINVAL;
    if(real_mount(mount->point.mnt)->mnt_group_id)return -EINVAL;
    if(target->dentry->disconnected)return -ENOENT;
    for(struct mount *ancestor=real_mount(target->mnt);ancestor;ancestor=real_mount(ancestor->point.mnt))
        for(struct mount *backing=ancestor;backing;backing=real_mount(backing->bind_source.mnt))
            if(backing==mount)return -ELOOP;
    if(vfs_covering(ns,target))return -EBUSY;
    if(real_mount(target->mnt)->mnt_group_id)return vfs_move_into_shared(ns,mount,target);
    vfs_replace_mountpoint(mount,target);
    vfs_namespace_changed(ns);
    return 0;
}

/** @brief Clear a departing mount's membership and repair weak upstream edges.
 * @param mount Attachment being unlinked under the VFS execution writer.
 * Does not change its list link or release any references.
 */
static void vfs_clear_mount_membership(struct mount *mount)
{
    vfs_leave_peer_group(mount);
    mnt_remove_from_ns(mount);
    mount->mnt_ns=NULL;mount->mnt_master=NULL;mount->mnt.mnt_flags &= ~MNT_UNBINDABLE;mount->propagation_copy=false;
    vfs_update_propagation(mount);
}

/** @brief Unlink one live mount without dropping its retained paths.
 * @param mount Required live member of its namespace list; writer-owned.
 */
static void vfs_unlink_mount(struct mount *mount)
{
    struct mount **link=&mount->mnt_ns->mount_list;
    while(*link!=mount)link=&(*link)->next;
    *link=mount->next;mount->next=NULL;
    vfs_clear_mount_membership(mount);
}

/** @brief Identify a surviving cover that can be lifted out of an unmount batch.
 * @param mount Borrowed candidate mount, whose visible parent might detach.
 * @return True if the candidate covers the root of a propagation receiver and
 * its retained parent edge can be transferred to the receiver's old slot.
 */
static bool vfs_removable_cover_edge(const struct mount *mount)
{
    const struct mount *parent=real_mount(mount->point.mnt);
    return parent && parent->propagation_copy && mount->point.dentry==parent->mnt.mnt_root;
}

/** @brief Add a mount to the current unmount batch once.
 * @param pending Address of the batch head. @param mount Borrowed live mount.
 * Only scratch fields change; no lookup or allocation.
 */
static void vfs_select_unmount(struct mount **pending,struct mount *mount)
{
    if(mount->unmount_selected)return;
    mount->unmount_selected=true;mount->unmount_next=*pending;*pending=mount;
}

/** @brief Mark origin mounts and their exact counterparts in every graph.
 * @param ns Borrowed namespace under execution ownership.
 * @param root Root of the requested unmount.
 * @param subtree True to send events for the entire original subtree.
 * @return Intrusive list of candidates; clear all scratch before returning
 * to the caller. Matching uses parents' groups and retained dentry identity.
 * The parents' peer groups and downstream edges determine delivery. A receiver
 * with an unrelated child stays, except a root cover that can be lifted.
 */
static struct mount *vfs_select_unmounts(struct mnt_namespace *ns,struct mount *root,bool subtree)
{
    struct mount *pending=NULL;
    for(struct mount *event=subtree ? ns->mount_list : root;event;
        event=subtree ? event->next : NULL) {
        if(subtree && !vfs_mount_below(root,event))continue;
        vfs_select_unmount(&pending,event);
        struct mount *parent=real_mount(event->point.mnt);
        if(!parent || !parent->mnt_group_id)continue;
        for(struct mount *receiver=propagation_mounts;receiver;receiver=receiver->propagation_next) {
            uint64_t depth;
            if(receiver==parent || !vfs_propagation_depth(parent,receiver,&depth))continue;
            struct path point={&receiver->mnt,event->point.dentry};
            struct mount *cover=vfs_covering(receiver->mnt_ns,&point);
            if(cover)vfs_select_unmount(&pending,cover);
        }
    }

    /* A veto walks upwards immediately, so it also handles a parent that was
     * visited earlier in the batch. A root cover stops the veto at its edge. */
    for(struct mount *mount=pending;mount;mount=mount->unmount_next) {
        if(!mount->unmount_selected)continue;
        for(struct mount *child=mount->mnt_ns->mount_list;child;child=child->next) {
            if(real_mount(child->point.mnt)!=mount || child->unmount_selected || vfs_removable_cover_edge(child))continue;
            for(struct mount *parent=mount;parent && parent->unmount_selected;parent=real_mount(parent->point.mnt)) {
                parent->unmount_selected=false;
                if(vfs_removable_cover_edge(parent))break;
            }
            break;
        }
    }
    return pending;
}

/** @brief Reject busy mounts before changing any member of an unmount batch.
 * @param pending Borrowed candidates across live graphs, including vetoes.
 * @param root Origin mount with the caller's lookup reference.
 * @return Zero or negative busy/provider errno. Backing lifetime pins and
 * edges disappearing or being reparented in this batch are not external path
 * references. A regular bind outside the batch still pins its source as before.
 */
static int vfs_unmount_preflight(const struct mount *pending,const struct mount *root)
{
    for(const struct mount *mount=pending;mount;mount=mount->unmount_next) {
        if(!mount->unmount_selected)continue;
        uint64_t expected=1+(mount==root)+mount->propagation_pins;
        for(const struct mount *child=mount->mnt_ns->mount_list;child;child=child->next)
            if(real_mount(child->point.mnt)==mount && (child->unmount_selected || vfs_removable_cover_edge(child)))++expected;
        for(const struct mount *other=pending;other;other=other->unmount_next)
            if(other->unmount_selected && real_mount(other->bind_source.mnt)==mount && !other->propagation_backing)++expected;
        if(mount->references!=expected)return -EBUSY;
    }

    /* Check each final backend once, counting the selected lifetime views in
     * all namespaces. The native attachment may already be detached. */
    for(const struct mount *mount=pending;mount;mount=mount->unmount_next) {
        if(!mount->unmount_selected)continue;
        const struct mount *backing=mount->propagation_backing ? real_mount(mount->bind_source.mnt) : mount;
        if(!backing->ops->can_unmount)continue;
        if(mount->propagation_backing ? backing->mnt_ns || backing->references!=backing->propagation_pins :
                                      real_mount(mount->bind_source.mnt)!=NULL)continue;
        uint64_t replicas=0;
        bool first_replica=true;
        for(const struct mount *other=pending;other;other=other->unmount_next) {
            if(!other->unmount_selected)continue;
            if(real_mount(other->bind_source.mnt)==backing && other->propagation_backing) {
                ++replicas;
                if(other->mnt_id<mount->mnt_id)first_replica=false;
            }
        }
        if((!mount->propagation_backing || first_replica) && replicas==backing->propagation_pins) {
            int rc=backing->ops->can_unmount(backing->context,backing->mnt.mnt_root->backend_pin);
            if(rc)return rc;
        }
    }
    return 0;
}

/** @brief Release mountpoint and membership references after disconnecting a list.
 * @param detached List of formerly published attachments, owned and consumed.
 * No namespace edges still reach the list. Lazy attachments queue their
 * final backend teardown; ordinary unmount can finish in this caller.
 */
static void vfs_release_detached_mounts(struct mount *detached)
{
    while(detached) {
        struct mount *mount=detached;detached=mount->next;mount->next=NULL;
        vfs_path_put(&mount->point);vfs_mount_put(mount);
    }
}

/** @brief Commit or discard one cross-namespace unmount batch.
 * @param pending Intrusive list of live candidates, consumed and cleared.
 * @param status Nonzero to discard the batch without topology changes.
 * @param lazy True to keep external paths walkable and defer final teardown.
 * Reparent preserved covers and repair weak propagation edges in all graphs
 * before dropping any membership references. No allocation is needed.
 */
static void vfs_finish_unmounts(struct mount *pending,int status,bool lazy)
{
    if(!status)for(struct mount *mount=pending;mount;mount=mount->unmount_next) {
        if(!mount->unmount_selected)continue;
        const struct path *point=&mount->point;
        while(real_mount(point->mnt)->unmount_selected)point=&real_mount(point->mnt)->point;
        for(struct mount *child=mount->mnt_ns->mount_list;child;child=child->next)
            if(real_mount(child->point.mnt)==mount && !child->unmount_selected && vfs_removable_cover_edge(child))
                vfs_replace_mountpoint(child,point);
    }
    struct mount *detached=NULL;
    while(pending) {
        struct mount *mount=pending;pending=mount->unmount_next;mount->unmount_next=NULL;
        bool selected=mount->unmount_selected;mount->unmount_selected=false;
        if(status || !selected)continue;
        vfs_namespace_changed(mount->mnt_ns);
        vfs_unlink_mount(mount);
        mount->lazy_detached=lazy;mount->next=detached;detached=mount;
    }
    vfs_release_detached_mounts(detached);
}

/** @brief Detach one idle mount and all removable counterparts atomically.
 * @param ns Borrowed execution-owned namespace.
 * @param path Retained origin root, excluding the permanent anchor.
 * @return Zero or negative errno; failures leave all attachments intact.
 * A locked inherited root returns EINVAL before provider preflight.
 */
int vfs_mount_unmount(struct mnt_namespace *ns,const struct path *path)
{
    if(!ns || !vfs_path_valid(path))return -EINVAL;
    struct mount *root=real_mount(path->mnt);
    if(root->mnt_ns!=ns)return -EXDEV;
    if(path->dentry!=root->mnt.mnt_root)return -EINVAL;
    if((root->mnt.mnt_flags & MNT_LOCKED))return -EINVAL;
    if(root==ns->root || !real_mount(root->point.mnt))return -EBUSY;
    for(struct mount *child=ns->mount_list;child;child=child->next)
        if(real_mount(child->point.mnt)==root)return -EBUSY;

    struct mount *pending=vfs_select_unmounts(ns,root,false);
    int rc=vfs_unmount_preflight(pending,root);
    vfs_finish_unmounts(pending,rc,false);
    return rc;
}

/** @brief Disconnect a visible subtree and its removable propagated counterparts.
 * @param ns Borrowed namespace under execution ownership.
 * @param path Held selected mount root, excluding the permanent anchor.
 * @return Zero or negative errno before mutation. Retained paths keep their
 * objects; no allocation, sync, busy preflight or final backend finish here.
 * A locked inherited root returns EINVAL; an unlocked root may detach its
 * entire tree while locked descendant coverage remains intact.
 */
int vfs_mount_unmount_lazy(struct mnt_namespace *ns,const struct path *path)
{
    if(!ns || !vfs_path_valid(path))return -EINVAL;
    struct mount *root=real_mount(path->mnt);
    if(root->mnt_ns!=ns || path->dentry!=root->mnt.mnt_root)return -EINVAL;
    if((root->mnt.mnt_flags & MNT_LOCKED))return -EINVAL;
    if(root==ns->root || !real_mount(root->point.mnt))return -EBUSY;
    vfs_finish_unmounts(vfs_select_unmounts(ns,root,true),0,true);return 0;
}

/** @brief Detach the complete graph and give up its mountpoint and membership pins.
 * @param ns Last-owner namespace storage, or NULL, under VFS execution.
 * @param lazy True to defer backend finish even after the last path is gone.
 * Repairs weak propagation links before releasing paths. Does not propagate
 * unmount or run provider busy checks against mountpoint pins from this graph.
 * Releases the graph's retained user owner after disconnecting attachments.
 */
static void vfs_detach_namespace(struct mnt_namespace *ns,bool lazy)
{
    if(!ns)return;
    struct mount *mounts=ns->mount_list;
    struct user_namespace *owner=ns->user_ns;
    for(struct mount *mount=mounts;mount;mount=mount->next) {
        vfs_clear_mount_membership(mount);mount->lazy_detached=lazy;
    }
    mnt_ns_tree_remove(ns);
    ns_free_inum(&ns->ns);
    *ns=(struct mnt_namespace){0};
    vfs_release_detached_mounts(mounts);
    put_user_ns(owner);
}

/** @brief Retire the complete graph locally, including the namespace anchor.
 * @param ns Last-owner namespace storage, or NULL, under VFS execution.
 * Held paths survive; releases the user owner without waiting for backend finish.
 */
void vfs_namespace_retire(struct mnt_namespace *ns)
{vfs_detach_namespace(ns,true);}

/** @brief Roll back an initial graph that was never exposed to path users.
 * @param ns Unpublished boot graph, exclusively owned by its builder.
 * Retires graph-owned pins before finishing each backend. As with any final
 * mount put, a failed backend finish retains the mount on the retry queue.
 */
void vfs_namespace_abort_bootstrap(struct mnt_namespace *ns)
{vfs_detach_namespace(ns,false);}

/** @brief Destroy an externally owned graph only if no paths or users remain.
 * @param ns Boot/fixture storage with stable address, under execution ownership.
 * @return Zero, EINVAL for invalid storage, EBUSY for live references, or the
 * provider's preflight error. Failure leaves the entire graph attached.
 * Successful destruction releases the graph's retained user owner.
 */
int vfs_namespace_destroy(struct mnt_namespace *ns)
{
    if(!ns)return -EINVAL;
    if (refcount_read(&ns->ns.count) > 1) return -EBUSY;
    /* Preflight the entire graph so a busy child cannot cause partial detach. */
    for(struct mount *mount=ns->mount_list;mount;mount=mount->next) {
        uint64_t expected=1;
        for(struct mount *child=ns->mount_list;child;child=child->next)
            {if(real_mount(child->point.mnt)==mount)++expected;if(real_mount(child->bind_source.mnt)==mount)++expected;}
        if(mount->references!=expected)return -EBUSY;
        if(!real_mount(mount->bind_source.mnt) && mount->ops->can_unmount) {
            int rc=mount->ops->can_unmount(mount->context,mount->mnt.mnt_root->backend_pin);if(rc)return rc;
        }
    }
    while(ns->mount_list) {
        struct mount *leaf=ns->mount_list;
        for(;;) {
            struct mount *child=ns->mount_list;
            while(child && real_mount(child->point.mnt)!=leaf && real_mount(child->bind_source.mnt)!=leaf)child=child->next;
            if(!child)break;leaf=child;
        }
        vfs_unlink_mount(leaf);vfs_release_detached_mounts(leaf);
    }
    struct user_namespace *owner=ns->user_ns;
    mnt_ns_tree_remove(ns);
    ns_free_inum(&ns->ns);
    *ns=(struct mnt_namespace){0};put_user_ns(owner);return 0;
}

/** @brief Look up a component, optionally using only the resident name cache.
 * @param parent Retained directory. @param name Literal component.
 * @param cached_only Forbid revalidation and providers that may read storage.
 * @param out Receives the owned child path on success.
 * @return Zero, kernel retry marker for an unresolved cache-only name, or errno.
 */
int vfs_path_lookup_child_for_walk(const struct path *parent,const char *name,
                                  bool cached_only,struct path *out)
{
    if(!out)return -EINVAL;*out=(struct path){0};
    if(!vfs_path_valid(parent) || !name || !name[0] || !__builtin_strcmp(name,".") || !__builtin_strcmp(name,".."))
        return -EINVAL;
    if(parent->dentry->node.type!=RELIEFOS_FS_TYPE_DIR)return -ENOTDIR;
    if(parent->dentry->disconnected)return -ENOENT;
    for(size_t i=0;name[i];++i) {
        if(name[i]=='/')return -EINVAL;
        if(i>=VFS_NAME_MAX)return -ENAMETOOLONG;
    }
    struct mount *mount=real_mount(parent->mnt);struct storage_node node;
    uint64_t generation=mount->ops->lookup_generation ? mount->ops->lookup_generation(mount->context) : 0;
    int cached=vfs_lookup_cache_get(parent,name,generation,&node);
    if(cached<0)return cached;
    if (cached_only && (!cached || !(node.flags & STORAGE_NODE_FLAG_TMPFS)))
        return KERNEL_SYSCALL_PATH_RETRY;
    if(cached) {
        int rc=vfs_bind_child(parent,name,&node,out);
        if(rc!=-ENOENT && rc!=-ESTALE)return rc;
        /* Clustered providers may recycle an unused inode-key cache record
         * without changing the directory. Revalidate the name rather than
         * exposing a stale cached incarnation as a missing existing file. */
        vfs_lookup_cache_purge(mount);
        if (cached_only) return KERNEL_SYSCALL_PATH_RETRY;
        generation=mount->ops->lookup_generation(mount->context);
    }
    int rc=mount->ops->lookup(mount->context,&parent->dentry->node,name,&node);
    bool absent=rc==-ENOENT;
    if(!rc)rc=vfs_bind_child(parent,name,&node,out);
    if(generation && (!rc || absent) && generation==mount->ops->lookup_generation(mount->context))
        vfs_lookup_cache_store(parent,name,generation,absent ? NULL : &node);
    return rc;
}

int vfs_path_lookup_child(const struct path *parent,const char *name,struct path *out)
{
    int rc=vfs_path_lookup_child_for_walk(parent,name,false,out);
    return rc==VFS_NATIVE_LOOKUP_RECLAIM ? -ENOMEM : rc;
}

int vfs_bind_child(const struct path *parent,const char *name,
                       const struct storage_node *metadata,struct path *out)
{
    struct mount *mount=real_mount(parent->mnt);struct storage_node node=*metadata;
    int rc;
    struct dentry *dentry=parent->dentry->children;
    for(;dentry;dentry=dentry->next)
        if(!dentry->disconnected && !__builtin_strcmp(dentry->name,name) &&
           mount->ops->same_node(mount->context,&dentry->node,&node))break;
    if(!dentry) {
        size_t length=__builtin_strlen(name);
        dentry=kernel_malloc(sizeof(*dentry));
        if(!dentry){return -ENOMEM;}
        *dentry=(struct dentry){.parent=parent->dentry,.node=node};
        dentry->name=kernel_malloc(length+1);
        if(!dentry->name){kernel_free(dentry);return -ENOMEM;}
        __builtin_memcpy(dentry->name,name,length+1);
        rc=mount->ops->retain(mount->context,&node,&dentry->backend_pin);
        if(rc){kernel_free(dentry->name);kernel_free(dentry);return rc;}
        ++parent->dentry->references;
        dentry->next=parent->dentry->children;parent->dentry->children=dentry;
        dentry->d_sb = mount->mnt.mnt_sb;
        if(vfs_notify_dentry_created)vfs_notify_dentry_created(mount,dentry);
    }
    /* The inode identity stays pinned, while size/type/permission metadata
     * may have changed since an older directory handle was acquired. */
    dentry->node=node;
    struct path value={&mount->mnt,dentry};vfs_path_get(&value,out);return 0;
}

/** @brief Walk one parent step across visible edges or stop at a detached root.
 * @param root Borrowed task lookup boundary.
 * @param path Owned current path, replaced with an equally owned parent.
 * Unattached bind roots do not expose the backing dentry's outside parent.
 */
void vfs_path_parent(const struct path *root,struct path *path)
{
    if(vfs_path_equal(root,path))return;
    struct path next=*path;
    while(next.dentry==next.mnt->mnt_root && real_mount(real_mount(next.mnt)->point.mnt)) {
        next=real_mount(next.mnt)->point;
        if(vfs_path_equal(root,&next))break;
    }
    if(!vfs_path_equal(root,&next) && next.dentry!=next.mnt->mnt_root && next.dentry->parent)
        next.dentry=next.dentry->parent;
    struct path owned={0};vfs_path_get(&next,&owned);vfs_path_put(path);*path=owned;
}

/** @copydoc vfs_path_within */
bool vfs_path_within(const struct path *root,const struct path *path)
{
    if (!vfs_path_valid(root) || !vfs_path_valid(path)) return false;
    struct path current = *path;
    while (!vfs_path_equal(root, &current)) {
        if (current.dentry == current.mnt->mnt_root) {
            if (!real_mount(real_mount(current.mnt)->point.mnt)) return false;
            current = real_mount(current.mnt)->point;
        } else {
            if (!current.dentry->parent) return false;
            current.dentry = current.dentry->parent;
        }
    }
    return true;
}

struct vfsmount *mntget(struct vfsmount *mnt)
{
    if (mnt) ++real_mount(mnt)->references;
    return mnt;
}
EXPORT_SYMBOL(mntget);

void mntput(struct vfsmount *mnt)
{
    if (mnt) vfs_mount_put(real_mount(mnt));
}
EXPORT_SYMBOL(mntput);

bool mnt_is_readonly(struct vfsmount *mnt)
{
    struct mount *mount = real_mount(mnt);
    return (mnt->mnt_flags & MNT_READONLY) || (vfs_super_flags(mount) & MS_RDONLY);
}
EXPORT_SYMBOL(mnt_is_readonly);

int mnt_want_write(struct vfsmount *mnt)
{
    struct mount *mount = real_mount(mnt);
    if (mnt_is_readonly(mnt)) return -EROFS;
    if (mount->writers == UINT64_MAX) return -EOVERFLOW;
    ++mount->writers;
    return 0;
}
EXPORT_SYMBOL_GPL(mnt_want_write);

void mnt_drop_write(struct vfsmount *mnt)
{
    --real_mount(mnt)->writers;
}
EXPORT_SYMBOL_GPL(mnt_drop_write);

void path_get(const struct path *path)
{
    mntget(path->mnt);
    if (path->dentry) ++path->dentry->references;
}
EXPORT_SYMBOL(path_get);

void path_put(const struct path *path)
{
    if (path->dentry) vfs_dentry_put(real_mount(path->mnt), path->dentry);
    mntput(path->mnt);
}
EXPORT_SYMBOL(path_put);

static bool mnt_ns_loop(const struct mnt_namespace *ns, const struct dentry *dentry)
{
    if (dentry->d_op != &ns_dentry_operations) return false;
    struct ns_common *common = get_proc_ns(d_inode(dentry));
    return common->ops == &mntns_operations &&
           ns->seq >= container_of(common, struct mnt_namespace, ns)->seq;
}

struct file *open_detached_copy(const struct path *path, bool recursive)
{
    struct mount *source = real_mount(path->mnt);
    struct mnt_namespace *owner = sched_current_task()->nsproxy->mnt_ns;
    if (source->mnt_ns != owner && !source->exposed_detached &&
        path->dentry->d_op != &ns_dentry_operations) return ERR_PTR(-EINVAL);
    if (IS_MNT_UNBINDABLE(source) || mnt_ns_loop(owner, path->dentry)) return ERR_PTR(-EINVAL);
    if (!recursive && source->mnt_ns) {
        for (struct mount *m = source->mnt_ns->mount_list; m; m = m->next)
            if (m != source && (m->mnt.mnt_flags & MNT_LOCKED) && vfs_mount_under_root(m, path))
                return ERR_PTR(-EINVAL);
    }
    struct mnt_namespace *ns = kernel_malloc(sizeof(*ns));
    if (!ns) return ERR_PTR(-ENOMEM);
    *ns = (struct mnt_namespace) {
        .ns.count = REFCOUNT_INIT(1), .anon = true, .user_ns = get_user_ns(owner->user_ns),
        .release = vfs_namespace_release_snapshot,
    };
    struct vfs_mount_batch batch = { .next_id = next_mount_id, .next_peer_id = next_peer_id };
    struct path empty = {0};
    struct mount *inventory = source->mnt_ns ? source->mnt_ns->mount_list : NULL;
    int err = vfs_stage_bind_tree(&batch, path, &empty, inventory, recursive, false,
                                  VFS_COPY_BIND, false, &ns->root);
    err = vfs_finish_mount_batch(ns, &batch, err);
    if (err) {
        ns->root = NULL;
        put_mnt_ns(ns);
        return ERR_PTR(err);
    }
    struct path root = { &ns->root->mnt, ns->root->mnt.mnt_root };
    struct file *file = dentry_open(&root, O_PATH, current_cred());
    if (IS_ERR(file)) put_mnt_ns(ns);
    else file->f_mode |= FMODE_NEED_UNMOUNT;
    return file;
}

void dissolve_on_fput(struct vfsmount *mnt)
{
    struct mnt_namespace *ns = real_mount(mnt)->mnt_ns;
    if (is_anon_ns(ns) && ns->root == real_mount(mnt)) put_mnt_ns(ns);
}

/* Validate and propagate before detaching the anonymous tree. Membership
 * references are transferred intact, so open_tree IDs survive move_mount. */
static int attach_recursive_mnt(struct mnt_namespace *ns, struct mount *origin,
                                const struct path *target)
{
    struct mnt_namespace *old = origin->mnt_ns;
    if (!vfs_path_valid(target) || old->root != origin) return -EINVAL;
    struct mount *parent = real_mount(target->mnt);
    if (parent->mnt_ns != ns) return -EXDEV;
    if (target->dentry->disconnected) return -ENOENT;
    if (vfs_covering(ns, target)) return -EBUSY;
    if ((origin->mnt.mnt_root->node.type == RELIEFOS_FS_TYPE_DIR) !=
        (target->dentry->node.type == RELIEFOS_FS_TYPE_DIR)) return -EINVAL;
    for (struct mount *m = old->mount_list; m; m = m->next)
        if (mnt_ns_loop(ns, m->mnt.mnt_root)) return -EINVAL;
    if (IS_MNT_SHARED(parent)) {
        int err = vfs_move_into_shared(old, origin, target);
        if (err) return err;
    } else vfs_replace_mountpoint(origin, target);

    struct mount *tail = NULL;
    for (struct mount *m = old->mount_list; m; m = m->next) {
        mnt_remove_from_ns(m);
        m->mnt_ns = ns;
        mnt_add_to_ns(ns, m);
        vfs_update_propagation(m);
        tail = m;
    }
    tail->next = ns->mount_list;
    ns->mount_list = old->mount_list;
    old->mount_list = old->root = NULL;
    put_mnt_ns(old);
    vfs_namespace_changed(ns);
    return 0;
}
