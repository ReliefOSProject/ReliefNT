/* SPDX-License-Identifier: Apache-2.0 */
#include "mount_internal.h"
#include <linux/err.h>
#include <linux/string.h>
#include <reliefnt/syscall_internal.h>

/* Copy a bounded userspace-style pathname already owned by the kernel. */
static size_t vfs_path_length(const char *name)
{
    size_t length=0;if(!name)return VFS_PATH_MAX;
    while(length<VFS_PATH_MAX && name[length])++length;
    return length;
}

enum vfs_walk_phase {VFS_WALK_SCAN,VFS_WALK_SEARCH,VFS_WALK_LOOKUP,VFS_WALK_LINK};
struct vfs_walk {
    struct mnt_namespace *ns;
    struct path root,current,child;
    char *pending,*replacement;
    size_t cursor,after,used;
    unsigned flags,links;
    enum vfs_walk_phase phase;
    bool last;
    char component[VFS_NAME_MAX+1];
};

void vfs_walk_cancel(struct vfs_walk **state)
{
    if(!state || !*state)return;
    struct vfs_walk *walk=*state;*state=NULL;
    kernel_free(walk->pending);kernel_free(walk->replacement);
    vfs_path_put(&walk->child);vfs_path_put(&walk->current);vfs_path_put(&walk->root);
    put_mnt_ns(walk->ns);kernel_free(walk);
}

/** @brief Own cursor text and paths before the first backend search/lookup.
 * @param ns Borrowed execution-owned namespace; retained by the walk.
 * @param root Retained absolute lookup boundary, including detached roots.
 * @param start Retained cwd or dirfd; relative access survives lazy detach
 * and the caller switching namespaces when using an explicit directory FD.
 * @param name Borrowed pathname. @param flags Validated lookup mode.
 * @param state Receives the new owned cursor on success.
 * @return Zero or negative errno. No callback context survives a wait and an
 * already retained current object does not redirect through a new cover.
 */
static int vfs_walk_new(struct mnt_namespace *ns,const struct path *root,
                           const struct path *start,const char *name,unsigned flags,
                           struct vfs_walk **state)
{
    if(!ns || !vfs_path_valid(root) || !vfs_path_valid(start) || !name)return -EINVAL;
    if(!vfs_path_walkable(ns,root) ||
       (!vfs_path_walkable(ns,start) && !(flags&VFS_LOOKUP_DIRFD && real_mount(start->mnt)->mnt_ns)))
        return -EXDEV;
    size_t length=vfs_path_length(name);if(length>=VFS_PATH_MAX)return -ENAMETOOLONG;
    if(!length)return -ENOENT;
    if ((flags & VFS_LOOKUP_BENEATH) && name[0] == '/') return -EXDEV;
    struct vfs_walk *walk=kernel_malloc(sizeof(*walk));
    if(!walk){return -ENOMEM;}
    *walk=(struct vfs_walk){.flags=flags};
    walk->pending=kernel_malloc(VFS_PATH_MAX);
    if(!walk->pending){kernel_free(walk);return -ENOMEM;}
    get_mnt_ns(ns);
    walk->ns = ns;
    __builtin_memcpy(walk->pending,name,length+1);
    if (flags & VFS_LOOKUP_SCOPED) root = start;
    vfs_path_get(root,&walk->root);vfs_path_get(name[0]=='/' ? root : start,&walk->current);
    *state=walk;return 0;
}

int vfs_path_resolve_resume(struct mnt_namespace *ns,const struct path *root,
                              const struct path *start,const char *name,
                              const struct vfs_lookup_policy *policy,struct vfs_walk **state,
                              struct vfs_lookup_result *result)
{
    if(!state || !result)return -EINVAL;
    *result=(struct vfs_lookup_result){0};
    unsigned flags=policy ? policy->flags : VFS_LOOKUP_FOLLOW;
    int rc = (flags & ~VFS_LOOKUP_VALID) || (flags & VFS_LOOKUP_SCOPED) == VFS_LOOKUP_SCOPED
        ? -EINVAL : 0;
    if(!rc && *state && (*state)->flags!=flags)rc=-EINVAL;
    if(!rc && !*state)rc=vfs_walk_new(ns,root,start,name,flags,state);
    if(rc){vfs_walk_cancel(state);return rc;}
    struct vfs_walk *walk=*state;bool done=false;
    if ((flags & VFS_LOOKUP_SCOPED) && !vfs_path_within(&walk->root, &walk->current))
        rc = KERNEL_SYSCALL_PATH_RETRY;
    while(!rc && !done) {
        switch(walk->phase) {
        case VFS_WALK_SCAN: {
            size_t begin=walk->cursor;
            while(walk->pending[walk->cursor]=='/')++walk->cursor;
            if(!walk->pending[walk->cursor]) {
                if(walk->cursor!=begin && walk->current.dentry->node.type!=RELIEFOS_FS_TYPE_DIR)rc=-ENOTDIR;
                else done=true;
                break;
            }
            if(walk->current.dentry->node.type!=RELIEFOS_FS_TYPE_DIR){rc=-ENOTDIR;break;}
            walk->phase=VFS_WALK_SEARCH;break;
        }
        case VFS_WALK_SEARCH: {
            if ((flags & VFS_LOOKUP_CACHED) &&
                !(walk->current.dentry->node.flags & STORAGE_NODE_FLAG_TMPFS)) {
                rc = KERNEL_SYSCALL_PATH_RETRY;
                break;
            }
            if(policy && policy->search)rc=policy->search(policy->context,&walk->current);
            if(rc)break;
            size_t used=0;
            const char *cursor=walk->pending+walk->cursor;
            while(cursor[used] && cursor[used]!='/') {
                if(used==VFS_NAME_MAX){rc=-ENAMETOOLONG;break;}
                walk->component[used]=cursor[used];++used;
            }
            if(rc)break;
            walk->component[used]=0;walk->used=used;walk->after=walk->cursor+used;
            const char *rest=walk->pending+walk->after;while(*rest=='/')++rest;
            walk->last=!*rest;
            if((flags&VFS_LOOKUP_PARENT) && walk->last) {
                __builtin_memcpy(result->last,walk->component,used+1);
                result->trailing=walk->pending[walk->after]!=0;done=true;break;
            }
            if(used==1 && walk->component[0]=='.') {
                walk->cursor=walk->after;walk->phase=VFS_WALK_SCAN;break;
            }
            if(used==2 && walk->component[0]=='.' && walk->component[1]=='.') {
                if ((flags & VFS_LOOKUP_BENEATH) && vfs_path_equal(&walk->root, &walk->current)) {
                    rc = -EXDEV;
                    break;
                }
                struct mount *mount = real_mount(walk->current.mnt);
                vfs_path_parent(&walk->root,&walk->current);
                if ((flags & VFS_LOOKUP_NO_XDEV) && real_mount(walk->current.mnt) != mount) {
                    rc = -EXDEV;
                    break;
                }
                walk->cursor=walk->after;walk->phase=VFS_WALK_SCAN;break;
            }
            walk->phase=VFS_WALK_LOOKUP;break;
        }
        case VFS_WALK_LOOKUP: {
            rc=vfs_path_lookup_child_for_walk(&walk->current,walk->component,
                                               (flags&VFS_LOOKUP_CACHED)!=0,&walk->child);
            if(rc==VFS_NATIVE_LOOKUP_RECLAIM) {
                /* No current-component lookup I/O ran. Retain earlier
                 * traversal and recheck search permission before resuming. */
                walk->phase=VFS_WALK_SEARCH;return rc;
            }
            if(rc==-ENOENT && (flags&VFS_LOOKUP_MISSING) && walk->last) {
                __builtin_memcpy(result->last,walk->component,walk->used+1);
                result->trailing=walk->pending[walk->after]!=0;result->missing=true;rc=0;done=true;break;
            }
            if(rc)break;
            /* A directory FD selects an exact attachment, not a pathname in
             * the caller's graph. Its live covers belong to that attachment;
             * if detached during a wait it no longer has live covers. */
            const struct mnt_namespace *cover_ns=(flags&VFS_LOOKUP_DIRFD) ?
                real_mount(walk->child.mnt)->mnt_ns : walk->ns;
            if(cover_ns)vfs_follow_mounts(cover_ns,&walk->child);
            if ((flags & VFS_LOOKUP_NO_XDEV) && walk->child.mnt != walk->current.mnt) {
                rc = -EXDEV;
                break;
            }
            if(walk->child.dentry->node.type==RELIEFOS_FS_TYPE_SYMLINK &&
               (walk->pending[walk->after] || flags&VFS_LOOKUP_FOLLOW)) {
                if ((flags & VFS_LOOKUP_NO_SYMLINKS) || (walk->child.mnt->mnt_flags & MNT_NOSYMFOLLOW)) {rc=-ELOOP;break;}
                if(++walk->links>VFS_SYMLINK_MAX){rc=-ELOOP;break;}
                walk->phase=VFS_WALK_LINK;break;
            }
            vfs_path_put(&walk->current);walk->current=walk->child;walk->child=(struct path){0};
            walk->cursor=walk->after;walk->phase=VFS_WALK_SCAN;break;
        }
        case VFS_WALK_LINK: {
            if(walk->child.dentry->node.flags&STORAGE_NODE_FLAG_MAGIC_LINK) {
                if (flags & VFS_LOOKUP_NO_MAGICLINKS) {rc=-ELOOP;break;}
                if (flags & VFS_LOOKUP_SCOPED) {rc=-EXDEV;break;}
                if (flags & VFS_LOOKUP_CACHED) {rc=KERNEL_SYSCALL_PATH_RETRY;break;}
                if((flags&VFS_LOOKUP_STAT) && real_mount(walk->child.mnt)->ops->stat_link) {
                    struct kstat attributes;
                    rc=real_mount(walk->child.mnt)->ops->stat_link(real_mount(walk->child.mnt)->context,
                        &walk->child.dentry->node,&attributes);
                    if(!rc && !walk->pending[walk->after]) {
                        result->stat=attributes;result->has_stat=true;
                        vfs_path_put(&walk->current);walk->current=walk->child;
                        walk->child=(struct path){0};done=true;break;
                    }
                    if(!rc && (attributes.mode&S_IFMT)!=S_IFDIR)rc=-ENOTDIR;
                    if(rc && rc!=-EOPNOTSUPP)break;
                    rc=0;
                }
                struct path target={0};
                rc=real_mount(walk->child.mnt)->ops->follow_link ? real_mount(walk->child.mnt)->ops->follow_link(
                    real_mount(walk->child.mnt)->context,&walk->child.dentry->node,&target) : -EOPNOTSUPP;
                if(!rc && !vfs_path_valid(&target))rc=-EINVAL;
                if (!rc && (flags & VFS_LOOKUP_NO_XDEV) && target.mnt != walk->current.mnt)
                    rc = -EXDEV;
                if(rc){vfs_path_put(&target);break;}
                /* Like nd_jump_link, an authorized magic target is exact:
                 * never redirect an already retained FD through a cover. */
                vfs_path_put(&walk->child);vfs_path_put(&walk->current);walk->current=target;
                walk->cursor=walk->after;walk->phase=VFS_WALK_SCAN;break;
            }
            if ((flags & VFS_LOOKUP_CACHED) &&
                !(walk->child.dentry->node.flags & STORAGE_NODE_FLAG_TMPFS)) {
                rc = KERNEL_SYSCALL_PATH_RETRY;
                break;
            }
            if(!real_mount(walk->child.mnt)->ops->readlink){rc=-EINVAL;break;}
            if(!walk->replacement)walk->replacement=kernel_malloc(VFS_PATH_MAX);
            if(!walk->replacement){rc=-ENOMEM;break;}
            size_t length=0;
            rc=real_mount(walk->child.mnt)->ops->readlink(real_mount(walk->child.mnt)->context,&walk->child.dentry->node,
                walk->replacement,VFS_PATH_MAX,&length);
            if(rc)break;
            size_t suffix=__builtin_strlen(walk->pending+walk->after);
            if(!length || length>=VFS_PATH_MAX || suffix>=VFS_PATH_MAX-length) {
                rc=length ? -ENAMETOOLONG : -ENOENT;break;
            }
            __builtin_memcpy(walk->replacement+length,walk->pending+walk->after,suffix+1);
            if(walk->replacement[0]=='/') {
                if ((flags & VFS_LOOKUP_BENEATH) ||
                    ((flags & VFS_LOOKUP_NO_XDEV) && walk->current.mnt != walk->root.mnt)) {
                    rc = -EXDEV;
                    break;
                }
                vfs_path_put(&walk->current);vfs_path_get(&walk->root,&walk->current);
            }
            vfs_path_put(&walk->child);kernel_free(walk->pending);
            walk->pending=walk->replacement;walk->replacement=NULL;
            walk->cursor=0;walk->phase=VFS_WALK_SCAN;break;
        }
        }
    }
    if (rc == -EAGAIN && (flags & VFS_LOOKUP_CACHED)) rc = KERNEL_SYSCALL_PATH_RETRY;
    if(rc==-EAGAIN)return rc;
    if (!rc && (flags & VFS_LOOKUP_SCOPED) && !vfs_path_within(&walk->root, &walk->current))
        rc = KERNEL_SYSCALL_PATH_RETRY;
    if(!rc){result->path=walk->current;walk->current=(struct path){0};}
    vfs_walk_cancel(state);return rc;
}

int vfs_path_resolve(struct mnt_namespace *ns,const struct path *root,
                       const struct path *start,const char *name,
                       const struct vfs_lookup_policy *policy,struct vfs_lookup_result *result)
{
    struct vfs_walk *state=NULL;
    int rc=vfs_path_resolve_resume(ns,root,start,name,policy,&state,result);
    /* Trusted unscoped callers retain the historical all-or-nothing API. */
    vfs_walk_cancel(&state);return rc==VFS_NATIVE_LOOKUP_RECLAIM ? -ENOMEM : rc;
}

int vfs_path_lookup(struct mnt_namespace *ns,const struct path *root,
                     const struct path *start,const char *name,unsigned flags,
                     struct path *out)
{
    if(!out)return -EINVAL;*out=(struct path){0};
    if(flags&~VFS_LOOKUP_FOLLOW)return -EINVAL;
    struct vfs_lookup_policy policy={.flags=flags};struct vfs_lookup_result result={0};
    int rc=vfs_path_resolve(ns,root,start,name,&policy,&result);
    if(!rc)*out=result.path;return rc;
}

static int vfs_path_format_walk(const struct path *root,const struct path *path,
                                  char *buffer,size_t capacity,bool diagnostic)
{
    if(!buffer || !capacity)return -EINVAL;buffer[0]=0;
    struct path cursor=*path;size_t at=capacity-1;buffer[at]=0;
    while(!vfs_path_equal(root,&cursor)) {
        if(cursor.dentry->disconnected && !diagnostic && cursor.dentry!=cursor.mnt->mnt_root){buffer[0]=0;return -ENOENT;}
        if(cursor.dentry==cursor.mnt->mnt_root) {
            if(!real_mount(real_mount(cursor.mnt)->point.mnt)){buffer[0]=0;return -ENOENT;}
            cursor=real_mount(cursor.mnt)->point;continue;
        }
        if(!cursor.dentry->name){buffer[0]=0;return -ENOENT;}
        size_t length=__builtin_strlen(cursor.dentry->name);
        if(length+1>at){buffer[0]=0;return -ENAMETOOLONG;}
        at-=length;__builtin_memcpy(buffer+at,cursor.dentry->name,length);
        buffer[--at]='/';cursor.dentry=cursor.dentry->parent;
    }
    if(at==capacity-1) {
        if(!at){buffer[0]=0;return -ENAMETOOLONG;}
        buffer[--at]='/';
    }
    __builtin_memmove(buffer,buffer+at,capacity-at);return 0;
}

/** @brief Format a held path when connected to the specified lookup root.
 * @param ns Borrowed execution-owned namespace.
 * @param root Retained formatting boundary, possibly lazily detached.
 * @param path Borrowed retained path. @param buffer Required output storage.
 * @param capacity Bytes including NUL.
 * @return Zero or negative errno; ENOENT when attachment edges do not connect.
 */
int vfs_path_format(const struct mnt_namespace *ns,const struct path *root,
                     const struct path *path,char *buffer,size_t capacity)
{
    if(!buffer || !capacity)return -EINVAL;buffer[0]=0;
    if(!ns || !vfs_path_valid(root) || !vfs_path_valid(path))return -EINVAL;
    if(!vfs_path_walkable(ns,root) || !vfs_path_walkable(ns,path))return -EXDEV;
    return vfs_path_format_walk(root,path,buffer,capacity,false);
}

/** @brief Format a proc/descriptor link without granting pathname access.
 * @param ns Borrowed namespace, unnecessary for detached or anonymous paths.
 * @param root Optional caller root for those paths, required for live names.
 * @param path Actual retained object. @param buffer Required output storage.
 * @param capacity Bytes including NUL and any deleted suffix.
 * @return Zero or negative errno. A detached path is printed relative to its
 * surviving mount root when not reachable from the caller root.
 */
int vfs_path_format_link(const struct mnt_namespace *ns,const struct path *root,
                            const struct path *path,char *buffer,size_t capacity)
{
    if(!buffer || !capacity)return -EINVAL;buffer[0]=0;
    if(!vfs_path_valid(path))return -EINVAL;
    if (path->dentry->d_op && path->dentry->d_op->d_dname &&
        path->dentry != path->mnt->mnt_root) {
        char *name = path->dentry->d_op->d_dname(path->dentry, buffer, capacity);
        if (IS_ERR(name)) return PTR_ERR(name);
        if (name != buffer) memmove(buffer, name, strlen(name) + 1);
        return 0;
    }
    if(path->dentry!=path->mnt->mnt_root && !path->dentry->name)
        return real_mount(path->mnt)->ops->display_name ? real_mount(path->mnt)->ops->display_name(real_mount(path->mnt)->context,
            &path->dentry->node,buffer,capacity) : -EOPNOTSUPP;
    bool detached=real_mount(path->mnt)->lazy_detached ||
        (!real_mount(path->mnt)->mnt_ns && real_mount(path->mnt)->exposed_detached);
    if(!detached) {
        if(!ns || !ns->root || !vfs_path_valid(root))return -EINVAL;
        if(!vfs_path_walkable(ns,root) || real_mount(path->mnt)->mnt_ns!=ns)return -EXDEV;
    }
    int rc=vfs_path_valid(root) ? vfs_path_format_walk(root,path,buffer,capacity,true) : -ENOENT;
    if(rc==-ENOENT) {
        struct mount *base=detached ? real_mount(path->mnt) : ns->root;
        struct path anchor={&base->mnt,base->mnt.mnt_root};
        rc=vfs_path_format_walk(&anchor,path,buffer,capacity,true);
    }
    if(!rc && path->dentry->disconnected) {
        static const char marker[]=" (deleted)";size_t length=__builtin_strlen(buffer);
        if(sizeof(marker)>capacity-length){buffer[0]=0;return -ENAMETOOLONG;}
        __builtin_memcpy(buffer+length,marker,sizeof(marker));
    }
    return rc;
}

int vfs_path_backend_name(const struct path *path,char *buffer,size_t capacity)
{
    if(!buffer || !capacity)return -EINVAL;buffer[0]=0;
    if(!vfs_path_valid(path))return -EINVAL;
    struct path native=*path;
    while (real_mount(native.mnt)->bind_source.mnt) native.mnt = real_mount(native.mnt)->bind_source.mnt;
    struct path root={native.mnt,native.mnt->mnt_root};
    return vfs_path_format_walk(&root,&native,buffer,capacity,false);
}

/** @brief Format the held cwd, including the unreachable detached case.
 * @param ns Borrowed execution-owned namespace. @param root Owned task root.
 * @param cwd Held current directory. @param buffer Required output storage.
 * @param capacity Bytes including NUL and any unreachable prefix.
 * @return Zero or negative errno. A detached cwd outside root uses its mount
 * root rather than inventing a path back to the former attachment point.
 */
int vfs_path_getcwd(const struct mnt_namespace *ns,const struct path *root,
                       const struct path *cwd,char *buffer,size_t capacity)
{
    int rc=vfs_path_format(ns,root,cwd,buffer,capacity);
    if(!rc && cwd->dentry->disconnected){buffer[0]=0;return -ENOENT;}
    if(rc!=-ENOENT)return rc;
    static const char marker[]="(unreachable)";
    size_t prefix=sizeof(marker)-1;
    if(capacity<=prefix)return -ENAMETOOLONG;
    struct mount *base=(real_mount(cwd->mnt)->lazy_detached ||
        (!real_mount(cwd->mnt)->mnt_ns && real_mount(cwd->mnt)->exposed_detached)) ? real_mount(cwd->mnt) : ns->root;
    struct path anchor={&base->mnt,base->mnt.mnt_root};
    rc=vfs_path_format(ns,&anchor,cwd,buffer+prefix,capacity-prefix);
    if(!rc)__builtin_memcpy(buffer,marker,prefix);
    else buffer[0]=0;
    return rc;
}
