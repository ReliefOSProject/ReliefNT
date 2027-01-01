/* SPDX-License-Identifier: Apache-2.0 */
#include "mount_internal.h"
#include <reliefnt/syscall_internal.h>
#include <reliefnt/deferred.h>
#include <reliefnt/wait.h>
#include <reliefnt/user_namespace.h>

/* Standalone VFS fixtures can omit the scheduler's poll wait queue. */
extern void kernel_poll_readiness_notify(void) __attribute__((weak));

/** @brief Publish a committed graph change to its captured proc views.
 * @param ns Borrowed live namespace, NULL is ignored.
 * Execution ownership serializes the generation with every observer.
 */
void vfs_namespace_changed(struct vfs_namespace *ns)
{
    if(!ns)return;
    ++ns->mount_generation;
    if(kernel_poll_readiness_notify)kernel_poll_readiness_notify();
}

/* Detached mounts reuse next only after losing namespace membership. The
 * private queue retains context/ops/module lifetime without any public path. */
static struct vfs_mount *retired_mounts,**retired_tail=&retired_mounts;
static uint64_t retired_count;
static bool reclaim_active;
static uint64_t next_mount_id=1,next_peer_id=1;
/* Only published shared/slave attachments participate, in any namespace.
 * The kernel execution writer serializes every mutation and teardown. */
static struct vfs_mount *propagation_mounts;

/** @brief Append one detached, rootless mount to the execution-owned FIFO.
 * @param mount Privately owned final mount, not already queued; next is unused.
 * @return None. Transfers ownership to the FIFO without allocation/callbacks.
 */
static void vfs_queue_retirement(struct vfs_mount *mount)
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
static bool vfs_finish_retirement(struct vfs_mount *mount)
{
    if(mount->bind_source.mount) {
        struct vfs_path backing=mount->bind_source;
        if(mount->propagation_backing)--backing.mount->propagation_pins;
        if(vfs_notify_mount_retired)vfs_notify_mount_retired(mount);
        struct module *owner=mount->owner;
        struct user_namespace *user_ns=mount->user_ns;
        kernel_free(mount->source);kernel_free(mount);
        vfs_path_put(&backing);user_namespace_put(user_ns);module_put(owner);return true;
    }
    if(mount->ops->finish && mount->ops->finish(mount->context))return false;
    if(vfs_notify_mount_retired)vfs_notify_mount_retired(mount);
    struct module *owner=mount->owner;
    struct user_namespace *user_ns=mount->user_ns;
    if(mount->ops->destroy)mount->ops->destroy(mount->context);
    kernel_free(mount->source);kernel_free(mount);user_namespace_put(user_ns);module_put(owner);return true;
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
        struct vfs_mount *mount=retired_mounts;retired_mounts=mount->next;--retired_count;
        if(!retired_mounts)retired_tail=&retired_mounts;
        mount->next=NULL;
        if(vfs_finish_retirement(mount))++reclaimed;
        else vfs_queue_retirement(mount);
    }
    reclaim_active=false;return reclaimed;
}

bool vfs_path_valid(const struct vfs_path *path)
{return path && path->mount && path->dentry;}

bool vfs_path_equal(const struct vfs_path *left,const struct vfs_path *right)
{return vfs_path_valid(left) && vfs_path_valid(right) && left->mount==right->mount && left->dentry==right->dentry;}

/** @copydoc vfs_path_is_mount_root */
bool vfs_path_is_mount_root(const struct vfs_path *path)
{return vfs_path_valid(path) && path->dentry==path->mount->root;}

/** @copydoc vfs_path_mount_locked */
bool vfs_path_mount_locked(const struct vfs_path *path)
{return vfs_path_valid(path) && path->mount->locked_topology;}

const struct storage_node *vfs_path_node(const struct vfs_path *path)
{return vfs_path_valid(path) ? &path->dentry->node : NULL;}
void *vfs_path_context(const struct vfs_path *path)
{return vfs_path_valid(path) ? path->mount->context : NULL;}
/** @copydoc vfs_path_backend_context */
void *vfs_path_backend_context(const struct vfs_path *path,const struct vfs_backend_ops *ops)
{return vfs_path_valid(path) && path->mount->ops==ops ? path->mount->context : NULL;}

/** @copydoc vfs_path_user_namespace */
struct user_namespace *vfs_path_user_namespace(const struct vfs_path *path)
{return vfs_path_valid(path) ? path->mount->user_ns : NULL;}

void vfs_path_get(const struct vfs_path *source,struct vfs_path *out)
{
    if(!out || source==out)return;
    *out=(struct vfs_path){0};if(!vfs_path_valid(source))return;
    *out=*source;++out->mount->references;++out->dentry->references;
}

/** @brief Admit a writer on the exact attachment held by a regular-file OFD.
 * @param path Borrowed retained path, held until the matching release.
 * @return Zero, EINVAL for an invalid path, EROFS for either readonly layer,
 * or EOVERFLOW. Execution ownership serializes admission with remount; this
 * acquires no path, inode, backend write lease or allocation of its own.
 */
int vfs_path_write_get(const struct vfs_path *path)
{
    if(!vfs_path_valid(path))return -EINVAL;
    struct vfs_mount *mount=path->mount;
    if((mount->policy|vfs_super_flags(mount))&MS_RDONLY)return -EROFS;
    if(mount->writers==UINT64_MAX)return -EOVERFLOW;
    ++mount->writers;return 0;
}

/** @brief Retire one attachment writer before giving up its holding path.
 * @param path Live retained path whose attachment owns the writer charge.
 * Execution ownership is required; no inode or path reference is consumed.
 */
void vfs_path_write_put(const struct vfs_path *path)
{
    --path->mount->writers;
}

/* The root has one permanent mount-owned reference. A child retains its
 * parent dentry once, independently of the number of paths to the child. */
void vfs_dentry_put(struct vfs_mount *mount,struct vfs_dentry *dentry)
{
    while(dentry && !--dentry->references) {
        struct vfs_dentry *parent=dentry->parent;
        if(parent) {
            struct vfs_dentry **link=&parent->children;
            while(*link && *link!=dentry)link=&(*link)->next;
            if(*link)*link=dentry->next;
        }
        if(vfs_notify_dentry_retired)vfs_notify_dentry_retired(mount,dentry);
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
void vfs_mount_put(struct vfs_mount *mount)
{
    if(!mount || --mount->references)return;
    vfs_lookup_cache_purge(mount);
    if(!mount->bind_source.mount)vfs_dentry_put(mount,mount->root);
    mount->root=NULL;
    if(mount->lazy_detached || !vfs_finish_retirement(mount))vfs_queue_retirement(mount);
}

void vfs_path_put(struct vfs_path *path)
{
    if(!vfs_path_valid(path))return;
    struct vfs_path old=*path;*path=(struct vfs_path){0};
    vfs_dentry_put(old.mount,old.dentry);vfs_mount_put(old.mount);
}

/** @brief Set diagnostic identity on a private unpublished mount.
 * @param mount Owned mount never exposed or published in a namespace.
 * @param source Backing label, which may be empty. @param filesystem Nonempty type name.
 * @param device Linux encoded device number.
 * @return Zero or negative errno; exposed or lazily detached mounts are busy.
 */
int vfs_mount_describe(struct vfs_mount *mount,const char *source,const char *filesystem,uint64_t device)
{
    if(!mount || !source || !filesystem || !filesystem[0])return -EINVAL;
    if(mount->ns || mount->point.mount || mount->lazy_detached || mount->exposed_detached)return -EBUSY;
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
    mount->filesystem=identity+source_length+1;mount->device=device;kernel_free(old);return 0;
}

/** @copydoc vfs_mount_set_source */
int vfs_mount_set_source(struct vfs_mount *mount,const char *source)
{
    if(!mount)return -EINVAL;
    return vfs_mount_describe(mount,source,mount->filesystem ? mount->filesystem : "none",mount->device);
}

/** @copydoc vfs_mount_set_user_namespace */
int vfs_mount_set_user_namespace(struct vfs_mount *mount,struct user_namespace *owner)
{
    if(!mount)return -EINVAL;
    if(mount->ns || mount->point.mount || mount->bind_source.mount ||
       mount->lazy_detached || mount->exposed_detached)return -EBUSY;
    struct user_namespace *old=mount->user_ns;
    mount->user_ns=user_namespace_get(owner);
    user_namespace_put(old);return 0;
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
                   const struct storage_node *root,struct vfs_mount **out)
{
    if(!out)return -EINVAL;*out=NULL;
    if(!ops || !ops->lookup || !ops->retain || !ops->release || !ops->same_node ||
       !root || root->type!=RELIEFOS_FS_TYPE_DIR)return -EINVAL;
    if(!try_module_get(owner))return -ENODEV;
    struct vfs_mount *mount=kernel_malloc(sizeof(*mount));
    if(!mount){module_put(owner);return -ENOMEM;}
    *mount=(struct vfs_mount){.ops=ops,.context=context,.owner=owner,.references=1};
    mount->root=kernel_malloc(sizeof(*mount->root)+1);
    if(!mount->root){kernel_free(mount);module_put(owner);return -ENOMEM;}
    *mount->root=(struct vfs_dentry){.node=*root,.references=1,
        .name=(char *)(mount->root+1)};mount->root->name[0]=0;
    int rc=ops->retain(context,root,&mount->root->backend_pin);
    if(rc){kernel_free(mount->root);kernel_free(mount);module_put(owner);return rc;}
    mount->policy=ops->mount_flags ? vfs_policy_bits(ops->mount_flags(context)) : 0;
    if(vfs_notify_mount_created)vfs_notify_mount_created(mount);
    if(vfs_notify_dentry_created)vfs_notify_dentry_created(mount,mount->root);
    *out=mount;return 0;
}

int vfs_path_anonymous(struct vfs_mount *mount,const struct storage_node *node,struct vfs_path *out)
{
    if(!out)return -EINVAL;*out=(struct vfs_path){0};
    if(!mount || !node || (node->type!=RELIEFOS_FS_TYPE_FILE && node->type!=RELIEFOS_FS_TYPE_FIFO))return -EINVAL;
    struct vfs_dentry *dentry=kernel_malloc(sizeof(*dentry));if(!dentry)return -ENOMEM;
    *dentry=(struct vfs_dentry){.parent=mount->root,.node=*node,.disconnected=true};
    int rc=mount->ops->retain(mount->context,node,&dentry->backend_pin);
    if(rc){kernel_free(dentry);return rc;}
    ++mount->root->references;
    if(vfs_notify_dentry_created)vfs_notify_dentry_created(mount,dentry);
    struct vfs_path value={mount,dentry};vfs_path_get(&value,out);return 0;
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
int vfs_namespace_init(struct vfs_namespace *ns,struct vfs_mount *root)
{
    if(!ns || ns->root || ns->mounts || !root || root->ns || root->point.mount || root->lazy_detached)return -EINVAL;
    if(!next_mount_id)return -EOVERFLOW;
    ++root->references;root->ns=ns;root->exposed_detached=false;
    root->id=next_mount_id++;root->next=NULL;
    ns->root=root;ns->mounts=root;return 0;
}

/** @brief Find the attachment immediately covering an exact retained slot.
 * @param ns Borrowed execution-owned namespace.
 * @param path Borrowed parent mount/dentry pair, never a textual pathname.
 * @return Borrowed immediate cover or NULL; does not follow the mount stack.
 */
static struct vfs_mount *vfs_covering(const struct vfs_namespace *ns,const struct vfs_path *path)
{
    for(struct vfs_mount *mount=ns->mounts;mount;mount=mount->next)
        if(vfs_path_equal(&mount->point,path))return mount;
    return NULL;
}

void vfs_follow_mounts(const struct vfs_namespace *ns,struct vfs_path *path)
{
    struct vfs_mount *cover;
    while((cover=vfs_covering(ns,path))) {
        struct vfs_path next={cover,cover->root},owned={0};vfs_path_get(&next,&owned);
        vfs_path_put(path);*path=owned;
    }
}

int vfs_namespace_root(const struct vfs_namespace *ns,struct vfs_path *out)
{
    if(!out)return -EINVAL;*out=(struct vfs_path){0};
    if(!ns || !ns->root)return -ENOENT;
    struct vfs_path root={ns->root,ns->root->root};vfs_path_get(&root,out);
    vfs_follow_mounts(ns,out);return 0;
}

/** @copydoc vfs_mount_detached_root */
int vfs_mount_detached_root(struct vfs_mount *mount,struct vfs_path *out)
{
    if(!out)return -EINVAL;
    *out=(struct vfs_path){0};
    if(!mount || !mount->root)return -EINVAL;
    if(mount->ns || mount->point.mount || mount->lazy_detached)return -EBUSY;
    struct vfs_path root={mount,mount->root};
    vfs_path_get(&root,out);
    mount->exposed_detached=true;
    return 0;
}

/** @brief Check mount ancestry by retained topology rather than pathname.
 * @param root Borrowed candidate subtree root.
 * @param mount Borrowed attachment to test.
 * @return True if mount is root or reaches it through parent edges.
 */
static bool vfs_mount_below(const struct vfs_mount *root,const struct vfs_mount *mount)
{
    for(;mount;mount=mount->point.mount)if(mount==root)return true;
    return false;
}

/** @brief Synchronize one live or departing mount's weak list membership.
 * @param mount Attachment with updated namespace and propagation fields.
 * Only shared and slave mounts in a live namespace are registered; no mount
 * or namespace reference is taken. Requires the VFS execution writer.
 */
static void vfs_update_propagation(struct vfs_mount *mount)
{
    if(mount->ns && (mount->peer_group || mount->master)) {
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
static struct vfs_mount *vfs_leave_peer_group(struct vfs_mount *mount)
{
    struct vfs_mount *upstream=mount->master;
    if(!mount->peer_group)return upstream;
    for(struct vfs_mount *peer=propagation_mounts;peer;peer=peer->propagation_next) {
        if(peer==mount || peer->peer_group!=mount->peer_group)continue;
        upstream=peer;
        if(peer->root==mount->root)break;
    }
    for(struct vfs_mount *other=propagation_mounts,*next;other;other=next) {
        next=other->propagation_next;
        if(other->master!=mount)continue;
        other->master=upstream;vfs_update_propagation(other);
        vfs_namespace_changed(other->ns);
    }
    mount->peer_group=0;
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
int vfs_mount_set_propagation(struct vfs_namespace *ns,const struct vfs_path *path,uint64_t flags)
{
    uint64_t type=flags&~MS_REC;
    if(!type || (type&(type-1)) || (type&~VFS_PROPAGATION_MASK))return -EINVAL;
    if(!ns || !vfs_path_valid(path) || path->mount->ns!=ns || path->dentry!=path->mount->root)
        return -EINVAL;
    struct vfs_mount *root=path->mount;
    bool recursive=(flags&MS_REC)!=0;
    uint64_t next=next_peer_id;
    if(type==MS_SHARED) {
        for(struct vfs_mount *mount=recursive ? ns->mounts : root;mount;
            mount=recursive ? mount->next : NULL) {
            if(mount->peer_group || !vfs_mount_below(root,mount))continue;
            if(!next)return -EOVERFLOW;
            ++next;
        }
    }
    for(struct vfs_mount *mount=recursive ? ns->mounts : root;mount;
        mount=recursive ? mount->next : NULL) {
        if(!vfs_mount_below(root,mount))continue;
        if(type==MS_SHARED) {
            if(!mount->peer_group)mount->peer_group=next_peer_id++;
            mount->unbindable=false;
        } else if(type==MS_SLAVE) {
            if(mount->peer_group)mount->master=vfs_leave_peer_group(mount);
        } else {
            vfs_leave_peer_group(mount);
            mount->master=NULL;
            mount->unbindable=type==MS_UNBINDABLE;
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
static int vfs_bind_clone(const struct vfs_path *view,const struct vfs_path *backing,
                           bool propagation,struct vfs_mount **out)
{
    *out=NULL;
    struct vfs_mount *original=view->mount;
    if(!try_module_get(original->owner))return -ENODEV;
    struct vfs_mount *mount=kernel_malloc(sizeof(*mount));
    if(!mount){module_put(original->owner);return -ENOMEM;}
    *mount=(struct vfs_mount){.ops=original->ops,.context=original->context,
        .owner=original->owner,.user_ns=user_namespace_get(original->user_ns),
        .references=1,.root=view->dentry,.policy=original->policy,
        .locked_policy=original->locked_policy,.locked_topology=original->locked_topology,
        .propagation_backing=propagation};
    vfs_path_get(backing,&mount->bind_source);
    if(propagation)++backing->mount->propagation_pins;
    int rc=vfs_mount_describe(mount,original->source ? original->source : "none",
        original->filesystem ? original->filesystem : "none",original->device);
    if(rc)vfs_mount_put(mount);
    else *out=mount;
    return rc;
}

/** @copydoc vfs_mount_clone_root */
int vfs_mount_clone_root(const struct vfs_path *root,struct vfs_mount **out)
{
    if(!out)return -EINVAL;
    *out=NULL;
    if(!vfs_path_valid(root) || root->dentry!=root->mount->root)return -EINVAL;
    return vfs_bind_clone(root,root,false,out);
}

struct vfs_mount_batch {
    struct vfs_mount *pending;
    uint64_t next_id,next_peer_id;
};

/** @brief Add one privately owned mount reference to an unpublished batch.
 * @param batch Staging list ordered from newest to oldest for rollback.
 * @param mount Prepared mount; its reference transfers to the batch.
 * @param point Borrowed exact destination, retained by the staged mount.
 */
static void vfs_stage_mount(struct vfs_mount_batch *batch,struct vfs_mount *mount,
                            const struct vfs_path *point)
{
    mount->id=batch->next_id++;
    vfs_path_get(point,&mount->point);
    mount->next=batch->pending;batch->pending=mount;
}

/** @brief Transfer an attachment to another exact parent slot.
 * @param mount Live or staged mount whose old mountpoint is retained.
 * @param point Borrowed new slot, retained before releasing the old one.
 * Caller excludes topology cycles and holds both graphs through the update.
 */
static void vfs_replace_mountpoint(struct vfs_mount *mount,const struct vfs_path *point)
{
    struct vfs_path replacement={0},old=mount->point;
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
static int vfs_finish_mount_batch(struct vfs_namespace *snapshot,struct vfs_mount_batch *batch,int status)
{
    if(status) {
        while(batch->pending) {
            struct vfs_mount *mount=batch->pending;batch->pending=mount->next;
            mount->next=NULL;vfs_path_put(&mount->point);vfs_mount_put(mount);
        }
        return status;
    }
    struct vfs_mount *ordered=NULL;
    while(batch->pending) {
        struct vfs_mount *mount=batch->pending;batch->pending=mount->next;
        mount->next=ordered;ordered=mount;
    }
    while(ordered) {
        struct vfs_mount *mount=ordered;ordered=mount->next;
        struct vfs_namespace *ns=snapshot ? snapshot : mount->point.mount->ns;
        mount->ns=ns;mount->exposed_detached=false;
        mount->next=ns->mounts;ns->mounts=mount;
        vfs_update_propagation(mount);
        if(mount->staged_cover) {
            struct vfs_path root={mount,mount->root};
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
static struct vfs_mount *vfs_snapshot_mount(const struct vfs_mount *source,
                                            struct vfs_mount *copies,const struct vfs_mount *match)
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
static int vfs_snapshot_path_check(const struct vfs_namespace *source,const struct vfs_path *path)
{
    if(!path || (!path->mount && !path->dentry))return 0;
    if(!vfs_path_valid(path))return -EINVAL;
    return vfs_path_walkable(source,path) ? 0 : -EXDEV;
}

/** @brief Replace a held task path with the matching snapshot attachment.
 * @param path Optional owned path, unchanged if it has no copy.
 * @param copy Borrowed published attachment for the same held dentry, or NULL.
 * Retains the new pair before releasing the source reference.
 */
static void vfs_snapshot_rebind(struct vfs_path *path,struct vfs_mount *copy)
{
    if(!copy)return;
    struct vfs_path old=*path,replacement={copy,old.dentry};
    vfs_path_get(&replacement,path);vfs_path_put(&old);
}

/** @brief Preserve restrictions and coverage inherited from another owner.
 * @param mount Private staged attachment under execution ownership.
 * Captures effective readonly before locking policy, including all atime bits.
 * No allocation or backend changes. Existing locks remain in force.
 */
static void vfs_lock_inherited_mount(struct vfs_mount *mount)
{
    mount->policy|=vfs_super_flags(mount)&MS_RDONLY;
    mount->locked_policy|=(mount->policy&(MS_RDONLY|MS_NOSUID|MS_NODEV|MS_NOEXEC))|
        MS_NOATIME|MS_NODIRATIME|MS_RELATIME;
    mount->locked_topology=true;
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
static int vfs_namespace_snapshot_owned(struct vfs_namespace *dest,const struct vfs_namespace *source,
                                       struct user_namespace *owner,
                                       struct vfs_path *root,struct vfs_path *cwd)
{
    if(!dest || !source || dest->root || dest->mounts || dest->user_ns || !source->root)return -EINVAL;
    if(root==cwd)cwd=NULL;
    int rc=vfs_snapshot_path_check(source,root);
    if(!rc)rc=vfs_snapshot_path_check(source,cwd);
    if(rc)return rc;

    struct vfs_mount_batch batch={.next_id=next_mount_id,.next_peer_id=next_peer_id};
    struct vfs_mount **tail=&batch.pending;
    for(struct vfs_mount *mount=source->mounts;mount;mount=mount->next) {
        if(!batch.next_id){rc=-EOVERFLOW;break;}
        struct vfs_mount *backing=mount;
        while(backing->bind_source.mount)backing=backing->bind_source.mount;
        struct vfs_path view={mount,mount->root},pin={backing,mount->root};
        struct vfs_mount *copy;
        rc=vfs_bind_clone(&view,&pin,true,&copy);
        if(rc)break;
        *tail=copy;tail=&copy->next;++batch.next_id;
    }
    if(rc)return vfs_finish_mount_batch(dest,&batch,rc);

    /* Preserve the list's newest-first ID order, not just its topology. A
     * move can leave an attachment under a parent with a higher ID. */
    uint64_t id=batch.next_id;
    struct vfs_mount *copy=batch.pending;
    for(const struct vfs_mount *mount=source->mounts;mount;mount=mount->next,copy=copy->next) {
        copy->id=--id;
        bool different_owner=owner!=source->user_ns;
        copy->peer_group=different_owner ? 0 : mount->peer_group;
        copy->unbindable=mount->unbindable;
        copy->propagation_copy=mount->propagation_copy;
        copy->master=different_owner && mount->peer_group ? (struct vfs_mount *)mount : mount->master;
        if(different_owner)vfs_lock_inherited_mount(copy);
        struct vfs_path point={vfs_snapshot_mount(source->mounts,batch.pending,mount->point.mount),
                               mount->point.dentry};
        vfs_path_get(&point,&copy->point);
    }
    struct vfs_mount *root_copy=root ? vfs_snapshot_mount(source->mounts,batch.pending,root->mount) : NULL;
    struct vfs_mount *cwd_copy=cwd ? vfs_snapshot_mount(source->mounts,batch.pending,cwd->mount) : NULL;
    dest->user_ns=user_namespace_get(owner);
    dest->root=vfs_snapshot_mount(source->mounts,batch.pending,source->root);
    vfs_finish_mount_batch(dest,&batch,0);
    vfs_snapshot_rebind(root,root_copy);vfs_snapshot_rebind(cwd,cwd_copy);
    return 0;
}

/** @copydoc vfs_namespace_snapshot */
int vfs_namespace_snapshot(struct vfs_namespace *dest,const struct vfs_namespace *source,
                           struct vfs_path *root,struct vfs_path *cwd)
{
    return vfs_namespace_snapshot_owned(dest,source,source ? source->user_ns : NULL,root,cwd);
}

/** @brief Retire and free a heap-owned graph when its last reference is gone.
 * @param ns Managed namespace with zero remaining references, execution-owned.
 * Mounts and backends may outlive it through ordinary paths and deferred puts.
 */
static void vfs_namespace_release_snapshot(struct vfs_namespace *ns)
{
    vfs_namespace_retire(ns);kernel_free(ns);
}

/** @brief Prepare a managed snapshot without exposing a partially copied graph.
 * @param source Borrowed live source graph. @param root Optional owned root slot.
 * @param cwd Optional owned cwd slot. @param out Required owned graph output.
 * @return Zero or negative errno; publication transfers one graph reference.
 * Paths are unchanged on failure. Requires VFS execution ownership.
 */
int vfs_namespace_clone(const struct vfs_namespace *source,struct vfs_path *root,
                        struct vfs_path *cwd,struct vfs_namespace **out)
{
    return vfs_namespace_clone_owned(source,source ? source->user_ns : NULL,root,cwd,out);
}

/** @copydoc vfs_namespace_clone_owned */
int vfs_namespace_clone_owned(const struct vfs_namespace *source,struct user_namespace *owner,
                              struct vfs_path *root,struct vfs_path *cwd,struct vfs_namespace **out)
{
    if(!out)return -EINVAL;*out=NULL;
    struct vfs_namespace *ns=kernel_malloc(sizeof(*ns));if(!ns)return -ENOMEM;
    *ns=(struct vfs_namespace){0};
    int rc=vfs_namespace_snapshot_owned(ns,source,owner,root,cwd);
    if(rc){kernel_free(ns);return rc;}
    ns->release=vfs_namespace_release_snapshot;
    *out=vfs_namespace_get(ns);return 0;
}

/** @brief Test whether one connected dentry lies inside a directory view.
 * @param dentry Borrowed candidate. @param root Borrowed directory boundary.
 * @return True for the boundary itself or a descendant connected to it.
 */
static bool vfs_dentry_below(const struct vfs_dentry *dentry,const struct vfs_dentry *root)
{
    for(;dentry && !dentry->disconnected;dentry=dentry->parent)
        if(dentry==root)return true;
    return false;
}

/** @brief Check whether a live mount root lies under a retained viewing path.
 * @param mount Borrowed attachment in the viewing root's namespace.
 * @param root Borrowed viewing boundary, which may be inside a mount.
 * @return Whether retained parent and dentry edges reach the boundary.
 * Does not replay paths or follow overmounts.
 */
static bool vfs_mount_under_root(const struct vfs_mount *mount,const struct vfs_path *root)
{
    const struct vfs_dentry *dentry=mount->root;
    for(;mount!=root->mount;mount=mount->point.mount) {
        if(!mount->point.mount || !vfs_dentry_below(dentry,mount->root))return false;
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
uint64_t vfs_mount_dominating_group(const struct vfs_mount *mount,const struct vfs_path *root)
{
    for(const struct vfs_mount *master=mount->master;master;master=master->master)
        for(const struct vfs_mount *peer=propagation_mounts;peer;peer=peer->propagation_next)
            if(peer->peer_group==master->peer_group && peer->ns==mount->ns && vfs_mount_under_root(peer,root))
                return master->peer_group;
    return 0;
}

/** @brief Measure the downward propagation distance from a shared origin.
 * @param origin Borrowed attachment sending the event.
 * @param receiver Borrowed live candidate attachment in any namespace.
 * @param depth Receives zero for peers, positive for downstream groups.
 * @return True for a peer or downstream receiver, including origin itself
 * if shared. Following upstream edges cannot route an event back upstream.
 */
static bool vfs_propagation_depth(const struct vfs_mount *origin,const struct vfs_mount *receiver,
                                  uint64_t *depth)
{
    *depth=0;
    if(!origin->peer_group)return false;
    for(;receiver;receiver=receiver->master,++*depth)
        if(receiver->peer_group==origin->peer_group)return true;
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
static struct vfs_mount *vfs_staged_peer(const struct vfs_mount_batch *batch,
                                         const struct vfs_mount *receiver,struct vfs_mount *origin,
                                         const struct vfs_path *target)
{
    if(receiver->peer_group==target->mount->peer_group)return origin;
    for(struct vfs_mount *mount=batch->pending;mount;mount=mount->next) {
        const struct vfs_mount *parent=mount->point.mount;
        if(mount->point.dentry==target->dentry && parent->ns &&
           parent->peer_group==receiver->peer_group)return mount;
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
static int vfs_bind_child_mount(const struct vfs_path *view,struct vfs_mount *candidate,
                                struct vfs_mount **out)
{
    *out=NULL;
    for(;candidate;candidate=candidate->next) {
        if(candidate->point.mount!=view->mount ||
           !vfs_dentry_below(candidate->point.dentry,view->dentry))continue;
        if(!candidate->unbindable){*out=candidate;return 0;}
        if(candidate->locked_topology)return -EPERM;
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
static int vfs_stage_bind_tree(struct vfs_mount_batch *batch,const struct vfs_path *source,
                              const struct vfs_path *target,struct vfs_mount *mounts,
                              bool recursive,bool shared,enum vfs_mount_copy kind,bool lock_tree,
                              struct vfs_mount **out)
{
    struct vfs_path view=*source,point=*target;
    *out=NULL;
    for(;;) {
        if(!batch->next_id)return -EOVERFLOW;
        uint64_t group=kind==VFS_COPY_SLAVE ? 0 :
            (view.mount->peer_group ? view.mount->peer_group : view.mount->staged_peer_group);
        if(shared && !group) {
            if(!batch->next_peer_id)return -EOVERFLOW;
            group=batch->next_peer_id++;
        }
        struct vfs_mount *copy;
        /* Parallel views retain the same backing with the same pin type.
         * A replica of a native tree holds an internal lifetime pin, not an
         * ordinary bind that would make the moved mount busy. */
        bool replay=kind!=VFS_COPY_BIND && view.mount->bind_source.mount;
        bool propagation=kind!=VFS_COPY_BIND && (!replay || view.mount->propagation_backing);
        const struct vfs_path *backing=replay ? &view.mount->bind_source : &view;
        int rc=vfs_bind_clone(&view,backing,propagation,&copy);
        if(rc)return rc;
        copy->peer_group=group;
        copy->master=kind==VFS_COPY_SLAVE ? view.mount : view.mount->master;
        copy->propagation_copy=kind!=VFS_COPY_BIND;
        if(lock_tree)vfs_lock_inherited_mount(copy);
        vfs_stage_mount(batch,copy,&point);
        if(!*out){*out=copy;copy->locked_topology=false;}
        if(!recursive)return 0;

        /* Walk the two trees in step. Their mountpoint dentries are shared;
         * only the parent attachment changes. The inventory stays fixed. */
        struct vfs_mount *child=NULL;
        rc=vfs_bind_child_mount(&view,mounts,&child);
        if(rc)return rc;
        while(!child && view.mount!=source->mount) {
            struct vfs_mount *previous=view.mount;
            copy=copy->point.mount;
            view=(struct vfs_path){previous->point.mount,copy->root};
            rc=vfs_bind_child_mount(&view,previous->next,&child);
            if(rc)return rc;
        }
        if(!child)return 0;
        view=(struct vfs_path){child,child->root};
        point=(struct vfs_path){copy,child->point.dentry};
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
                                 struct vfs_mount *origin,const struct vfs_path *target,bool recursive)
{
    if(!target->mount->peer_group)return 0;
    for(uint64_t level=0;;++level) {
        bool deeper=false;
        for(struct vfs_mount *peer=propagation_mounts;peer;peer=peer->propagation_next) {
            uint64_t depth;
            if(peer==target->mount || !vfs_propagation_depth(target->mount,peer,&depth) ||
               !vfs_dentry_below(target->dentry,peer->root))continue;
            if(depth>level){deeper=true;continue;}
            if(depth!=level)continue;
            struct vfs_path point={peer,target->dentry};

            struct vfs_mount *prior=peer->peer_group ? vfs_staged_peer(batch,peer,origin,target) : NULL;
            enum vfs_mount_copy kind=prior ? VFS_COPY_PEER : VFS_COPY_SLAVE;
            for(struct vfs_mount *master=peer->master;!prior && master;master=master->master)
                prior=vfs_staged_peer(batch,master,origin,target);
            /* Depth guarantees a staged ancestor; the origin always exists. */
            if(!prior)return -EINVAL;
            struct vfs_path view={prior,prior->root};
            struct vfs_mount *copy;
            struct vfs_mount *inventory=prior->ns ? prior->ns->mounts : batch->pending;
            int rc=vfs_stage_bind_tree(batch,&view,&point,inventory,recursive,peer->peer_group!=0,
                                        kind,peer->ns->user_ns!=target->mount->ns->user_ns,&copy);
            if(rc)return rc;
            struct vfs_mount *cover=vfs_covering(peer->ns,&point);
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
int vfs_mount_attach(struct vfs_namespace *ns,struct vfs_mount *mount,const struct vfs_path *target)
{
    if(!ns || !ns->root || !mount || !vfs_path_valid(target))return -EINVAL;
    if(target->mount->ns!=ns)return -EXDEV;
    if(target->dentry->node.type!=RELIEFOS_FS_TYPE_DIR)return -ENOTDIR;
    if(target->dentry->disconnected)return -ENOENT;
    if(mount->ns || mount->point.mount || mount->lazy_detached || vfs_covering(ns,target))return -EBUSY;
    if(!next_mount_id)return -EOVERFLOW;
    struct vfs_mount_batch batch={.next_id=next_mount_id,.next_peer_id=next_peer_id};
    uint64_t old_id=mount->id,old_group=mount->peer_group;
    if(target->mount->peer_group) {
        if(!batch.next_peer_id)return -EOVERFLOW;
        mount->peer_group=batch.next_peer_id++;
    }
    ++mount->references;
    vfs_stage_mount(&batch,mount,target);
    int rc=vfs_stage_propagation(&batch,mount,target,false);
    rc=vfs_finish_mount_batch(NULL,&batch,rc);
    if(rc){mount->id=old_id;mount->peer_group=old_group;}
    return rc;
}

/** @copydoc vfs_mount_attach_path */
int vfs_mount_attach_path(struct vfs_namespace *ns,const struct vfs_path *source,
                          const struct vfs_path *target)
{
    if(!vfs_path_valid(source) || source->dentry!=source->mount->root)return -EINVAL;
    if(source->mount->ns)return vfs_mount_move(ns,source,target);
    if(!source->mount->exposed_detached || source->mount->lazy_detached)return -EINVAL;
    return vfs_mount_attach(ns,source->mount,target);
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
static int vfs_bind_tree(struct vfs_namespace *ns,const struct vfs_path *source,
                         const struct vfs_path *target,bool recursive)
{
    if(!ns || !ns->root || !vfs_path_valid(source) || !vfs_path_valid(target))return -EINVAL;
    if(source->mount->ns!=ns || target->mount->ns!=ns)return -EXDEV;
    if(source->mount->unbindable)return -EINVAL;
    if((source->dentry->node.type==RELIEFOS_FS_TYPE_DIR)!=
       (target->dentry->node.type==RELIEFOS_FS_TYPE_DIR))return -ENOTDIR;
    if(source->dentry->disconnected || target->dentry->disconnected)return -ENOENT;
    if(vfs_covering(ns,target))return -EBUSY;
    if(!recursive)
        for(struct vfs_mount *child=ns->mounts;child;child=child->next)
            if(child!=source->mount && child->locked_topology && vfs_mount_under_root(child,source))
                return -EINVAL;

    struct vfs_mount_batch batch={.next_id=next_mount_id,.next_peer_id=next_peer_id};
    struct vfs_mount *first;
    bool shared=target->mount->peer_group!=0;
    int rc=vfs_stage_bind_tree(&batch,source,target,ns->mounts,recursive,shared,VFS_COPY_BIND,false,&first);
    if(!rc)rc=vfs_stage_propagation(&batch,first,target,recursive);
    return vfs_finish_mount_batch(NULL,&batch,rc);
}

/** @brief Publish one inode view without copying submounts.
 * @param ns Execution-owned namespace. @param source Retained source path.
 * @param target Retained destination path of compatible type.
 * @return Zero or negative errno without partial publication.
 * Omitting locked inherited children returns EINVAL. New root coverage is unlocked.
 */
int vfs_mount_bind(struct vfs_namespace *ns,const struct vfs_path *source,const struct vfs_path *target)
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
int vfs_mount_bind_recursive(struct vfs_namespace *ns,const struct vfs_path *source,
                              const struct vfs_path *target)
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
static int vfs_move_into_shared(struct vfs_namespace *ns,struct vfs_mount *origin,
                                const struct vfs_path *target)
{
    for(struct vfs_mount *mount=ns->mounts;mount;mount=mount->next)
        if(mount->unbindable && vfs_mount_below(origin,mount))return -EINVAL;

    struct vfs_mount_batch batch={.next_id=next_mount_id,.next_peer_id=next_peer_id};
    int rc=0;
    for(struct vfs_mount *mount=ns->mounts;mount;mount=mount->next) {
        if(mount->peer_group || !vfs_mount_below(origin,mount))continue;
        if(!batch.next_peer_id){rc=-EOVERFLOW;break;}
        mount->staged_peer_group=batch.next_peer_id++;
    }
    if(!rc)rc=vfs_stage_propagation(&batch,origin,target,true);
    for(struct vfs_mount *mount=ns->mounts;mount;mount=mount->next) {
        if(!mount->staged_peer_group)continue;
        if(!rc){mount->peer_group=mount->staged_peer_group;vfs_update_propagation(mount);}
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
int vfs_mount_move(struct vfs_namespace *ns,const struct vfs_path *source,const struct vfs_path *target)
{
    if(!ns || !vfs_path_valid(source) || !vfs_path_valid(target))return -EINVAL;
    struct vfs_mount *mount=source->mount;
    if(mount->ns!=ns || target->mount->ns!=ns)return -EXDEV;
    if(source->dentry!=mount->root)return -EINVAL;
    if(mount->locked_topology)return -EINVAL;
    if(mount==ns->root || !mount->point.mount)return -EBUSY;
    if((source->dentry->node.type==RELIEFOS_FS_TYPE_DIR)!=
       (target->dentry->node.type==RELIEFOS_FS_TYPE_DIR))return -EINVAL;
    if(mount->point.mount->peer_group)return -EINVAL;
    if(target->dentry->disconnected)return -ENOENT;
    for(struct vfs_mount *ancestor=target->mount;ancestor;ancestor=ancestor->point.mount)
        for(struct vfs_mount *backing=ancestor;backing;backing=backing->bind_source.mount)
            if(backing==mount)return -ELOOP;
    if(vfs_covering(ns,target))return -EBUSY;
    if(target->mount->peer_group)return vfs_move_into_shared(ns,mount,target);
    vfs_replace_mountpoint(mount,target);
    vfs_namespace_changed(ns);
    return 0;
}

/** @brief Clear a departing mount's membership and repair weak upstream edges.
 * @param mount Attachment being unlinked under the VFS execution writer.
 * Does not change its list link or release any references.
 */
static void vfs_clear_mount_membership(struct vfs_mount *mount)
{
    vfs_leave_peer_group(mount);
    mount->ns=NULL;mount->master=NULL;mount->unbindable=false;mount->propagation_copy=false;
    vfs_update_propagation(mount);
}

/** @brief Unlink one live mount without dropping its retained paths.
 * @param mount Required live member of its namespace list; writer-owned.
 */
static void vfs_unlink_mount(struct vfs_mount *mount)
{
    struct vfs_mount **link=&mount->ns->mounts;
    while(*link!=mount)link=&(*link)->next;
    *link=mount->next;mount->next=NULL;
    vfs_clear_mount_membership(mount);
}

/** @brief Identify a surviving cover that can be lifted out of an unmount batch.
 * @param mount Borrowed candidate mount, whose visible parent might detach.
 * @return True if the candidate covers the root of a propagation receiver and
 * its retained parent edge can be transferred to the receiver's old slot.
 */
static bool vfs_removable_cover_edge(const struct vfs_mount *mount)
{
    const struct vfs_mount *parent=mount->point.mount;
    return parent && parent->propagation_copy && mount->point.dentry==parent->root;
}

/** @brief Add a mount to the current unmount batch once.
 * @param pending Address of the batch head. @param mount Borrowed live mount.
 * Only scratch fields change; no lookup or allocation.
 */
static void vfs_select_unmount(struct vfs_mount **pending,struct vfs_mount *mount)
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
static struct vfs_mount *vfs_select_unmounts(struct vfs_namespace *ns,struct vfs_mount *root,bool subtree)
{
    struct vfs_mount *pending=NULL;
    for(struct vfs_mount *event=subtree ? ns->mounts : root;event;
        event=subtree ? event->next : NULL) {
        if(subtree && !vfs_mount_below(root,event))continue;
        vfs_select_unmount(&pending,event);
        struct vfs_mount *parent=event->point.mount;
        if(!parent || !parent->peer_group)continue;
        for(struct vfs_mount *receiver=propagation_mounts;receiver;receiver=receiver->propagation_next) {
            uint64_t depth;
            if(receiver==parent || !vfs_propagation_depth(parent,receiver,&depth))continue;
            struct vfs_path point={receiver,event->point.dentry};
            struct vfs_mount *cover=vfs_covering(receiver->ns,&point);
            if(cover)vfs_select_unmount(&pending,cover);
        }
    }

    /* A veto walks upwards immediately, so it also handles a parent that was
     * visited earlier in the batch. A root cover stops the veto at its edge. */
    for(struct vfs_mount *mount=pending;mount;mount=mount->unmount_next) {
        if(!mount->unmount_selected)continue;
        for(struct vfs_mount *child=mount->ns->mounts;child;child=child->next) {
            if(child->point.mount!=mount || child->unmount_selected || vfs_removable_cover_edge(child))continue;
            for(struct vfs_mount *parent=mount;parent && parent->unmount_selected;parent=parent->point.mount) {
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
static int vfs_unmount_preflight(const struct vfs_mount *pending,const struct vfs_mount *root)
{
    for(const struct vfs_mount *mount=pending;mount;mount=mount->unmount_next) {
        if(!mount->unmount_selected)continue;
        uint64_t expected=1+(mount==root)+mount->propagation_pins;
        for(const struct vfs_mount *child=mount->ns->mounts;child;child=child->next)
            if(child->point.mount==mount && (child->unmount_selected || vfs_removable_cover_edge(child)))++expected;
        for(const struct vfs_mount *other=pending;other;other=other->unmount_next)
            if(other->unmount_selected && other->bind_source.mount==mount && !other->propagation_backing)++expected;
        if(mount->references!=expected)return -EBUSY;
    }

    /* Check each final backend once, counting the selected lifetime views in
     * all namespaces. The native attachment may already be detached. */
    for(const struct vfs_mount *mount=pending;mount;mount=mount->unmount_next) {
        if(!mount->unmount_selected)continue;
        const struct vfs_mount *backing=mount->propagation_backing ? mount->bind_source.mount : mount;
        if(!backing->ops->can_unmount)continue;
        if(mount->propagation_backing ? backing->ns || backing->references!=backing->propagation_pins :
                                      mount->bind_source.mount!=NULL)continue;
        uint64_t replicas=0;
        bool first_replica=true;
        for(const struct vfs_mount *other=pending;other;other=other->unmount_next) {
            if(!other->unmount_selected)continue;
            if(other->bind_source.mount==backing && other->propagation_backing) {
                ++replicas;
                if(other->id<mount->id)first_replica=false;
            }
        }
        if((!mount->propagation_backing || first_replica) && replicas==backing->propagation_pins) {
            int rc=backing->ops->can_unmount(backing->context,backing->root->backend_pin);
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
static void vfs_release_detached_mounts(struct vfs_mount *detached)
{
    while(detached) {
        struct vfs_mount *mount=detached;detached=mount->next;mount->next=NULL;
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
static void vfs_finish_unmounts(struct vfs_mount *pending,int status,bool lazy)
{
    if(!status)for(struct vfs_mount *mount=pending;mount;mount=mount->unmount_next) {
        if(!mount->unmount_selected)continue;
        const struct vfs_path *point=&mount->point;
        while(point->mount->unmount_selected)point=&point->mount->point;
        for(struct vfs_mount *child=mount->ns->mounts;child;child=child->next)
            if(child->point.mount==mount && !child->unmount_selected && vfs_removable_cover_edge(child))
                vfs_replace_mountpoint(child,point);
    }
    struct vfs_mount *detached=NULL;
    while(pending) {
        struct vfs_mount *mount=pending;pending=mount->unmount_next;mount->unmount_next=NULL;
        bool selected=mount->unmount_selected;mount->unmount_selected=false;
        if(status || !selected)continue;
        vfs_namespace_changed(mount->ns);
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
int vfs_mount_unmount(struct vfs_namespace *ns,const struct vfs_path *path)
{
    if(!ns || !vfs_path_valid(path))return -EINVAL;
    struct vfs_mount *root=path->mount;
    if(root->ns!=ns)return -EXDEV;
    if(path->dentry!=root->root)return -EINVAL;
    if(root->locked_topology)return -EINVAL;
    if(root==ns->root || !root->point.mount)return -EBUSY;
    for(struct vfs_mount *child=ns->mounts;child;child=child->next)
        if(child->point.mount==root)return -EBUSY;

    struct vfs_mount *pending=vfs_select_unmounts(ns,root,false);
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
int vfs_mount_unmount_lazy(struct vfs_namespace *ns,const struct vfs_path *path)
{
    if(!ns || !vfs_path_valid(path))return -EINVAL;
    struct vfs_mount *root=path->mount;
    if(root->ns!=ns || path->dentry!=root->root)return -EINVAL;
    if(root->locked_topology)return -EINVAL;
    if(root==ns->root || !root->point.mount)return -EBUSY;
    vfs_finish_unmounts(vfs_select_unmounts(ns,root,true),0,true);return 0;
}

/** @brief Detach the complete graph and give up its mountpoint and membership pins.
 * @param ns Last-owner namespace storage, or NULL, under VFS execution.
 * @param lazy True to defer backend finish even after the last path is gone.
 * Repairs weak propagation links before releasing paths. Does not propagate
 * unmount or run provider busy checks against mountpoint pins from this graph.
 * Releases the graph's retained user owner after disconnecting attachments.
 */
static void vfs_detach_namespace(struct vfs_namespace *ns,bool lazy)
{
    if(!ns)return;
    struct vfs_mount *mounts=ns->mounts;
    struct user_namespace *owner=ns->user_ns;
    for(struct vfs_mount *mount=mounts;mount;mount=mount->next) {
        vfs_clear_mount_membership(mount);mount->lazy_detached=lazy;
    }
    *ns=(struct vfs_namespace){0};
    vfs_release_detached_mounts(mounts);
    user_namespace_put(owner);
}

/** @brief Retire the complete graph locally, including the namespace anchor.
 * @param ns Last-owner namespace storage, or NULL, under VFS execution.
 * Held paths survive; releases the user owner without waiting for backend finish.
 */
void vfs_namespace_retire(struct vfs_namespace *ns)
{vfs_detach_namespace(ns,true);}

/** @brief Roll back an initial graph that was never exposed to path users.
 * @param ns Unpublished boot graph, exclusively owned by its builder.
 * Retires graph-owned pins before finishing each backend. As with any final
 * mount put, a failed backend finish retains the mount on the retry queue.
 */
void vfs_namespace_abort_bootstrap(struct vfs_namespace *ns)
{vfs_detach_namespace(ns,false);}

/** @brief Destroy an externally owned graph only if no paths or users remain.
 * @param ns Boot/fixture storage with stable address, under execution ownership.
 * @return Zero, EINVAL for invalid storage, EBUSY for live references, or the
 * provider's preflight error. Failure leaves the entire graph attached.
 * Successful destruction releases the graph's retained user owner.
 */
int vfs_namespace_destroy(struct vfs_namespace *ns)
{
    if(!ns)return -EINVAL;
    if(ns->references)return -EBUSY;
    /* Preflight the entire graph so a busy child cannot cause partial detach. */
    for(struct vfs_mount *mount=ns->mounts;mount;mount=mount->next) {
        uint64_t expected=1;
        for(struct vfs_mount *child=ns->mounts;child;child=child->next)
            {if(child->point.mount==mount)++expected;if(child->bind_source.mount==mount)++expected;}
        if(mount->references!=expected)return -EBUSY;
        if(!mount->bind_source.mount && mount->ops->can_unmount) {
            int rc=mount->ops->can_unmount(mount->context,mount->root->backend_pin);if(rc)return rc;
        }
    }
    while(ns->mounts) {
        struct vfs_mount *leaf=ns->mounts;
        for(;;) {
            struct vfs_mount *child=ns->mounts;
            while(child && child->point.mount!=leaf && child->bind_source.mount!=leaf)child=child->next;
            if(!child)break;leaf=child;
        }
        vfs_unlink_mount(leaf);vfs_release_detached_mounts(leaf);
    }
    struct user_namespace *owner=ns->user_ns;
    *ns=(struct vfs_namespace){0};user_namespace_put(owner);return 0;
}

/** @brief Look up a component, optionally using only the resident name cache.
 * @param parent Retained directory. @param name Literal component.
 * @param cached_only Forbid revalidation and providers that may read storage.
 * @param out Receives the owned child path on success.
 * @return Zero, kernel retry marker for an unresolved cache-only name, or errno.
 */
int vfs_path_lookup_child_for_walk(const struct vfs_path *parent,const char *name,
                                  bool cached_only,struct vfs_path *out)
{
    if(!out)return -EINVAL;*out=(struct vfs_path){0};
    if(!vfs_path_valid(parent) || !name || !name[0] || !__builtin_strcmp(name,".") || !__builtin_strcmp(name,".."))
        return -EINVAL;
    if(parent->dentry->node.type!=RELIEFOS_FS_TYPE_DIR)return -ENOTDIR;
    if(parent->dentry->disconnected)return -ENOENT;
    for(size_t i=0;name[i];++i) {
        if(name[i]=='/')return -EINVAL;
        if(i>=VFS_NAME_MAX)return -ENAMETOOLONG;
    }
    struct vfs_mount *mount=parent->mount;struct storage_node node;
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

int vfs_path_lookup_child(const struct vfs_path *parent,const char *name,struct vfs_path *out)
{
    int rc=vfs_path_lookup_child_for_walk(parent,name,false,out);
    return rc==VFS_NATIVE_LOOKUP_RECLAIM ? -ENOMEM : rc;
}

int vfs_bind_child(const struct vfs_path *parent,const char *name,
                       const struct storage_node *metadata,struct vfs_path *out)
{
    struct vfs_mount *mount=parent->mount;struct storage_node node=*metadata;
    int rc;
    struct vfs_dentry *dentry=parent->dentry->children;
    for(;dentry;dentry=dentry->next)
        if(!dentry->disconnected && !__builtin_strcmp(dentry->name,name) &&
           mount->ops->same_node(mount->context,&dentry->node,&node))break;
    if(!dentry) {
        size_t length=__builtin_strlen(name);
        dentry=kernel_malloc(sizeof(*dentry));
        if(!dentry){return -ENOMEM;}
        *dentry=(struct vfs_dentry){.parent=parent->dentry,.node=node};
        dentry->name=kernel_malloc(length+1);
        if(!dentry->name){kernel_free(dentry);return -ENOMEM;}
        __builtin_memcpy(dentry->name,name,length+1);
        rc=mount->ops->retain(mount->context,&node,&dentry->backend_pin);
        if(rc){kernel_free(dentry->name);kernel_free(dentry);return rc;}
        ++parent->dentry->references;
        dentry->next=parent->dentry->children;parent->dentry->children=dentry;
        if(vfs_notify_dentry_created)vfs_notify_dentry_created(mount,dentry);
    }
    /* The inode identity stays pinned, while size/type/permission metadata
     * may have changed since an older directory handle was acquired. */
    dentry->node=node;
    struct vfs_path value={mount,dentry};vfs_path_get(&value,out);return 0;
}

/** @brief Walk one parent step across visible edges or stop at a detached root.
 * @param root Borrowed task lookup boundary.
 * @param path Owned current path, replaced with an equally owned parent.
 * Unattached bind roots do not expose the backing dentry's outside parent.
 */
void vfs_path_parent(const struct vfs_path *root,struct vfs_path *path)
{
    if(vfs_path_equal(root,path))return;
    struct vfs_path next=*path;
    while(next.dentry==next.mount->root && next.mount->point.mount) {
        next=next.mount->point;
        if(vfs_path_equal(root,&next))break;
    }
    if(!vfs_path_equal(root,&next) && next.dentry!=next.mount->root && next.dentry->parent)
        next.dentry=next.dentry->parent;
    struct vfs_path owned={0};vfs_path_get(&next,&owned);vfs_path_put(path);*path=owned;
}

/** @copydoc vfs_path_within */
bool vfs_path_within(const struct vfs_path *root,const struct vfs_path *path)
{
    if (!vfs_path_valid(root) || !vfs_path_valid(path)) return false;
    struct vfs_path current = *path;
    while (!vfs_path_equal(root, &current)) {
        if (current.dentry == current.mount->root) {
            if (!current.mount->point.mount) return false;
            current = current.mount->point;
        } else {
            if (!current.dentry->parent) return false;
            current.dentry = current.dentry->parent;
        }
    }
    return true;
}
