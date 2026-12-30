/* SPDX-License-Identifier: Apache-2.0 */
#include "mount_internal.h"
#include <reliefnt/cgroup.h>
#include <linux/mount.h>


int vfs_mount_root_name(const struct mnt_namespace *ns, const struct path *root,
                        char *buffer, size_t capacity)
{
    const struct storage_node *node = vfs_path_node(root);
    if ((node->flags & STORAGE_NODE_FLAG_CGROUP) && cgroup2_mount_path)
        return cgroup2_mount_path(node->first_cluster, buffer, capacity);
    int err = vfs_path_backend_name(root, buffer, capacity);
    if (err != -ENOENT || !real_mount(root->mnt)->bind_source.mnt) return err;
    struct path native = *root;
    while (real_mount(native.mnt)->bind_source.mnt)
        native.mnt = real_mount(native.mnt)->bind_source.mnt;
    struct path origin = { native.mnt, native.mnt->mnt_root };
    return vfs_path_format_link(ns, &origin, &native, buffer, capacity);
}

struct mount_text {uint64_t position,offset;uint32_t count,capacity;char *bytes;};

/** @brief Describe a live backend attachment without replaying a target label.
 * @param ns Borrowed namespace under the caller's execution transaction.
 * @param context Borrowed non-NULL backend context, compared without callbacks.
 * @param buffer Required diagnostic destination, empty on failure.
 * @param capacity Available bytes including NUL; no truncation is returned.
 * @return Zero or negative input/absent/format errno. Chooses the oldest stable
 * ID for a multiply attached context. Detached but still referenced backends
 * are absent. Pure graph traversal, no allocation/I/O or ownership transfer;
 * the output must never select an inode or authorize a filesystem operation.
 */
int vfs_namespace_context_mountpoint(const struct mnt_namespace *ns,const void *context,char *buffer,size_t capacity)
{
    if(!buffer || !capacity)return -EINVAL;buffer[0]=0;
    if(!ns || !ns->root || !context)return -EINVAL;
    const struct mount *selected=NULL;
    for(const struct mount *mount=ns->mount_list;mount;mount=mount->next)
        if(mount->context==context && (!selected || mount->mnt_id<selected->mnt_id))selected=mount;
    if(!selected)return -ENOENT;
    struct path root={&ns->root->mnt,ns->root->mnt.mnt_root},path={&((struct mount *)selected)->mnt,selected->mnt.mnt_root};
    return vfs_path_format(ns,&root,&path,buffer,capacity);
}

static void mount_emit(struct mount_text *text,const char *value)
{
    for(;*value;++value) {
        if(text->position>=text->offset && text->count<text->capacity)
            text->bytes[text->count++]=*value;
        ++text->position;
    }
}
static void mount_field(struct mount_text *text,const char *value)
{
    for(;*value;++value) {
        const char *escaped=*value==' ' ? "\\040" : *value=='\t' ? "\\011" :
            *value=='\n' ? "\\012" : *value=='\\' ? "\\134" : NULL;
        char character[]={*value,0};mount_emit(text,escaped ? escaped : character);
    }
}
static void mount_number(struct mount_text *text,uint64_t number)
{
    char value[21];unsigned used=sizeof(value);value[--used]=0;
    do {value[--used]=(char)('0'+number%10);number/=10;}while(number);
    mount_emit(text,value+used);
}
static void mount_options(struct mount_text *text,uint64_t flags,bool mountinfo,bool superblock)
{
    mount_emit(text,flags&MS_RDONLY ? "ro" : "rw");
    static const struct {uint64_t flag;const char *text;bool superblock;} options[]={
        {MS_NOSUID,",nosuid",false},{MS_NODEV,",nodev",false},{MS_NOEXEC,",noexec",false},
        {MS_NOSYMFOLLOW,",nosymfollow",false},
        {MS_NOATIME,",noatime",false},{MS_NODIRATIME,",nodiratime",false},{MS_RELATIME,",relatime",false},
        {MS_SYNCHRONOUS,",sync",true},{MS_DIRSYNC,",dirsync",true},{MS_LAZYTIME,",lazytime",true}
    };
    for(size_t i=0;i<sizeof(options)/sizeof(options[0]);++i)
        if((flags&options[i].flag) && (!mountinfo || options[i].superblock==superblock))mount_emit(text,options[i].text);
}
/** @brief Format one visible attachment with separate mount/SB option fields.
 * @param ns Borrowed namespace. @param root Retained viewer root.
 * @param mount Borrowed graph attachment, pinned by execution ownership.
 * @param info True for mountinfo, false for combined mounts options.
 * @param text Borrowed bounded stream state. @param workspace Two VFS_PATH_MAX buffers.
 * @return Zero, hidden-root success or negative path-format errno. No
 * allocation/I/O/ownership change; access flags and optional propagation
 * tags are read from their actual owners and scoped to the viewing root.
 */
static int mount_line(const struct mnt_namespace *ns,const struct path *root,
                         const struct mount *mount,bool info,struct mount_text *text,char *workspace)
{
    char *point=workspace,*backing=workspace+VFS_PATH_MAX;int rc;
    struct path mounted_root={&((struct mount *)mount)->mnt,mount->mnt.mnt_root};
    rc=vfs_path_format(ns,root,&mounted_root,point,VFS_PATH_MAX);
    if(rc==-ENOENT)return 0;
    if(rc)return rc;
    const struct storage_node *node = vfs_path_node(&mounted_root);
    rc = vfs_mount_root_name(ns, &mounted_root, backing, VFS_PATH_MAX);
    if(rc)return rc;
    struct path path={&((struct mount *)mount)->mnt,mount->mnt.mnt_root};
    uint64_t flags=vfs_path_mount_flags(&path);
    const char *source=mount->source ? mount->source : "none";
    const char *filesystem=mount->filesystem ? mount->filesystem : "none";
    bool delegate = (node->flags & STORAGE_NODE_FLAG_CGROUP) &&
        cgroup2_namespace_delegation_enabled && cgroup2_namespace_delegation_enabled();
    if(info) {
        mount_number(text,mount->mnt_id);mount_emit(text," ");
        mount_number(text,real_mount(mount->point.mnt) ? real_mount(mount->point.mnt)->mnt_id : mount->mnt_id);mount_emit(text," ");
        mount_number(text,(mount->device>>8)&0xfff);mount_emit(text,":");
        mount_number(text,(mount->device&255)|((mount->device>>12)&~255ULL));mount_emit(text," ");
        mount_field(text,backing);mount_emit(text," ");mount_field(text,point);mount_emit(text," ");
        mount_options(text,mount_flags_to_ms(mount),true,false);
        if(mount->mnt_group_id) {
            mount_emit(text," shared:");mount_number(text,mount->mnt_group_id);
        } else if(IS_MNT_UNBINDABLE(mount))mount_emit(text," unbindable");
        if(mount->mnt_master) {
            uint64_t master=mount->mnt_master->mnt_group_id,dominant=vfs_mount_dominating_group(mount,root);
            mount_emit(text," master:");mount_number(text,master);
            if(dominant && dominant!=master) {
                mount_emit(text," propagate_from:");mount_number(text,dominant);
            }
        }
        mount_emit(text," - ");mount_emit(text,filesystem);mount_emit(text," ");
        mount_field(text,source);mount_emit(text," ");mount_options(text,vfs_super_flags(mount),true,true);
        if (delegate) mount_emit(text, ",nsdelegate");
        mount_emit(text,"\n");
    } else {
        mount_field(text,source);mount_emit(text," ");mount_field(text,point);mount_emit(text," ");
        mount_emit(text,filesystem);mount_emit(text," ");mount_options(text,flags,false,false);
        if (delegate) mount_emit(text, ",nsdelegate");
        mount_emit(text," 0 0\n");
    }
    return 0;
}

/** @brief Select the next attachment in a parent-before-child graph walk.
 * @param ns Borrowed namespace pinned by the caller's execution transaction.
 * @param boundary Viewing root mount; traversal never ascends beyond it.
 * @param mount Current attachment within the acyclic boundary subtree.
 * @return Borrowed next attachment or NULL at the end. Siblings use stable
 * mount IDs, but ancestry comes from retained parent pointers: MS_MOVE may
 * give an older mount a newer parent. No allocation, recursion, callbacks,
 * reference changes or graph lock; scratch space is independent of depth.
 */
static const struct mount *mount_successor(const struct mnt_namespace *ns,
                         const struct mount *boundary,const struct mount *mount)
{
    const struct mount *next=NULL;
    for(const struct mount *candidate=ns->mount_list;candidate;candidate=candidate->next)
        if(real_mount(candidate->point.mnt)==mount && (!next || candidate->mnt_id<next->mnt_id))next=candidate;
    if(next)return next;
    for(const struct mount *node=mount;node!=boundary;node=real_mount(node->point.mnt)) {
        const struct mount *parent=real_mount(node->point.mnt);
        if(!parent)return NULL;
        for(const struct mount *candidate=ns->mount_list;candidate;candidate=candidate->next)
            if(real_mount(candidate->point.mnt)==parent && candidate->mnt_id>node->mnt_id &&
               (!next || candidate->mnt_id<next->mnt_id))next=candidate;
        if(next)return next;
    }
    return NULL;
}

/** @brief Stream visible mounts with every visible parent before its children.
 * @param ns Required execution-owned namespace; graph mutation is serialized.
 * @param root Retained viewing root; a lazily detached root renders no rows.
 * @param mountinfo True for mountinfo, false for escaped mntent records.
 * @param offset Byte offset into this live graph view.
 * @param buffer Output storage, nullable only when capacity is zero.
 * @param capacity Maximum output bytes; no terminating NUL is appended.
 * @param read Optional byte count, cleared on input/allocation/format failure.
 * @return Zero or negative input/namespace/allocation/path-format errno. Uses
 * two PATH_MAX scratch buffers and a nonrecursive graph walk; providers stay
 * pinned, no graph lock or new inode I/O spans the read. Mount IDs and parent
 * relationships remain unchanged, including after MS_MOVE or under chroot.
 */
int vfs_read_mount_table(const struct mnt_namespace *ns,const struct path *root,bool mountinfo,
                            uint64_t offset,void *buffer,uint32_t capacity,uint32_t *read)
{
    if(read)*read=0;
    if(!ns || !ns->root || !vfs_path_valid(root) || (!buffer && capacity))return -EINVAL;
    /* A held viewing root can be lazily detached. None of this graph's
     * mounts are reachable below that root, so the listing is empty. */
    if(real_mount(root->mnt)->mnt_ns!=ns)return real_mount(root->mnt)->lazy_detached ? 0 : -EXDEV;
    if(!capacity)return 0;
    char *workspace=kernel_malloc(2*VFS_PATH_MAX);if(!workspace)return -ENOMEM;
    struct mount_text text={.offset=offset,.bytes=buffer,.capacity=capacity};
    int rc=0;
    for(const struct mount *mount=real_mount(root->mnt);!rc && mount;
        mount=mount_successor(ns,real_mount(root->mnt),mount))
        rc=mount_line(ns,root,mount,mountinfo,&text,workspace);
    kernel_free(workspace);if(!rc && read)*read=text.count;return rc;
}

/** @brief Return the retained attachment identity, not its display name.
 * @param path Borrowed path or NULL. @return ID or zero; execution-owned metadata only. */
uint64_t vfs_path_mount_id(const struct path *path)
{
    return path && real_mount(path->mnt) ? real_mount(path->mnt)->mnt_id : 0;
}
