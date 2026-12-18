/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <linux/errno.h>
#include <linux/fcntl.h>
#include <reliefnt/sched.h>
#include <reliefnt/syscall_internal.h>

struct fuse_options {
    int fd;
    uint32_t uid, gid, rootmode, read_size, block_size;
    bool allow_other, default_permissions;
};

static struct fuse_connection *fuse_block_mounts;
static uint32_t fuse_next_minor=0x80000u;
static uint32_t fuse_next_cache_id=0x80000000u;

/** @copydoc fuse_mount_disconnected */
bool fuse_mount_disconnected(const struct vfs_path *path)
{
    const struct fuse_connection *connection=vfs_path_backend_context(path,&fuse_backend);
    return connection && connection->disconnected;
}

/** @copydoc fuse_unmount_hold */
struct fuse_connection *fuse_unmount_hold(const struct vfs_path *path)
{
    struct fuse_connection *connection=vfs_path_backend_context(path,&fuse_backend);
    if (connection) fuse_connection_get(connection);
    return connection;
}

/** @copydoc fuse_unmount_finish */
int fuse_unmount_finish(struct task *task,struct fuse_connection *connection,int status)
{
    if (connection) {
        if (status || !connection->retired) {
            fuse_connection_put(connection);
            return status;
        }
        task->fuse_unmount=connection;
    }
    connection=task->fuse_unmount;
    return connection && !connection->disconnected ? fuse_wait(task) : status;
}

/** @brief Check whether a raw operation can reach a claimed block extent.
 * @param connection Live block claim. @param disk Disk identity.
 * @param partition Partition index or -1 for the whole disk.
 * @return True if the selected extents can intersect. */
static bool fuse_claim_conflicts(const struct fuse_connection *connection,uint32_t disk,int32_t partition)
{
    return connection->disk==disk &&
        (partition<0 || connection->partition<0 || connection->partition==partition);
}

/** @copydoc fuse_mount_type */
int fuse_mount_type(const char *type)
{
    if (!__builtin_strncmp(type,"fuseblk",7) && (!type[7] || (type[7]=='.' && type[8]))) return 2;
    if (!__builtin_strncmp(type,"fuse",4) && (!type[4] || (type[4]=='.' && type[5]))) return 1;
    return 0;
}

/** @copydoc fuse_disk_busy */
bool fuse_disk_busy(uint32_t disk,int32_t partition)
{
    for (const struct fuse_connection *at=fuse_block_mounts; at; at=at->block_next)
        if (fuse_claim_conflicts(at,disk,partition)) return true;
    return false;
}

/** @copydoc fuse_disk_write_allowed */
bool fuse_disk_write_allowed(uint32_t disk,int32_t partition)
{
    for (const struct fuse_connection *at=fuse_block_mounts; at; at=at->block_next) {
        if (!fuse_claim_conflicts(at,disk,partition)) continue;
        if (at->partition!=partition || (at->flags&MS_RDONLY)) return false;
        struct task *task=sched_current_task();
        if (!task) return false;
        uint32_t count=sched_task_file_capacity(task);
        for (uint32_t i=0; i<count+SCHED_TASK_STDIO_MAX; ++i) {
            struct task_file *descriptor=i<SCHED_TASK_STDIO_MAX
                ? &sched_task_fds(task)->stdio_files[i]
                : sched_task_file_at(task,i-SCHED_TASK_STDIO_MAX);
            struct task_file *file=task_file_description(descriptor);
            if (file && file->fuse_connection==at) return true;
        }
        return false;
    }
    return true;
}

/** @brief Parse one bounded number from an exact mount-data token.
 * @param text First digit. @param end Exclusive token boundary.
 * @param base Radix (8 or 10). @param out Candidate output.
 * @return Zero or negative EINVAL. */
static int fuse_number(const char *text,const char *end,unsigned base,uint32_t *out)
{
    if (text==end) return -EINVAL;
    uint32_t value=0;
    for (; text!=end; ++text) {
        unsigned digit=(unsigned)(*text-'0');
        if (digit>=base || value>(UINT32_MAX-digit)/base) return -EINVAL;
        value=value*base+digit;
    }
    *out=value;
    return 0;
}

/** @brief Check an exact mount-option key up to '=' or ','.
 * @param text First character. @param end One past the last key character.
 * @param key NUL-terminated expected key. @return True for an exact match. */
static bool fuse_option(const char *text,const char *end,const char *key)
{
    size_t length=__builtin_strlen(key);
    return (size_t)(end-text)==length && !__builtin_memcmp(text,key,length);
}

/** @brief Parse Linux FUSE mount data before claiming the connection.
 * @param text Borrowed NUL-terminated mount options. @param block Block-backed mount.
 * @param parsed Writable candidate; published by the caller only after validation.
 * @return Zero or negative EINVAL for an unknown or invalid option. */
static int fuse_options_parse(const char *text,bool block,struct fuse_options *parsed)
{
    *parsed=(struct fuse_options){.fd=-1,.uid=UINT32_MAX,.gid=UINT32_MAX,
        .read_size=FUSE_IO_LIMIT,.block_size=512};
    while (text && *text) {
        const char *end=text;
        while (*end && *end!=',') ++end;
        const char *key_end=text;
        while (key_end!=end && *key_end!='=') ++key_end;
        if (key_end==end) {
            if (fuse_option(text,end,"allow_other")) parsed->allow_other=true;
            else if (fuse_option(text,end,"default_permissions")) parsed->default_permissions=true;
            else if (text!=end) return -EINVAL;
        } else {
            bool rootmode=fuse_option(text,key_end,"rootmode");
            uint32_t value;
            int rc=fuse_number(key_end+1,end,rootmode ? 8 : 10,&value);
            if (rc) return rc;
            if (rootmode) parsed->rootmode=value;
            else if (fuse_option(text,key_end,"fd") && value<=INT32_MAX) parsed->fd=(int)value;
            else if (fuse_option(text,key_end,"user_id")) parsed->uid=value;
            else if (fuse_option(text,key_end,"group_id")) parsed->gid=value;
            else if (fuse_option(text,key_end,"max_read")) {
                if (value<FUSE_MIN_IO_SIZE) value=FUSE_MIN_IO_SIZE;
                parsed->read_size=value<FUSE_IO_LIMIT ? value : FUSE_IO_LIMIT;
            } else if (block && fuse_option(text,key_end,"blksize") && value>=512 &&
                     value<=4096 && !(value&(value-1))) parsed->block_size=value;
            else return -EINVAL;
        }
        text=*end ? end+1 : end;
    }
    return parsed->fd<0 || (parsed->rootmode&LINUX_S_IFMT)!=LINUX_S_IFDIR ||
        parsed->uid==UINT32_MAX || parsed->gid==UINT32_MAX ? -EINVAL : 0;
}

/** @copydoc fuse_allowed */
bool fuse_allowed(const struct fuse_connection *connection,const struct task *task)
{
    return task && (connection->allow_other ||
        (task->uid==connection->uid && task->euid==connection->uid && task->suid==connection->uid &&
         task->gid==connection->gid && task->egid==connection->gid && task->sgid==connection->gid));
}

/** @copydoc fuse_check_media */
bool fuse_check_media(struct fuse_connection *connection)
{
    if (!connection->block.device || block_device_lookup_generation(&connection->block)) return false;
    fuse_disconnect(connection,-ENODEV);
    return true;
}

/** @copydoc fuse_check_block_mounts */
void fuse_check_block_mounts(void)
{
    for (struct fuse_connection *at=fuse_block_mounts,*next; at; at=next) {
        next=at->block_next;
        fuse_check_media(at);
    }
}

/** @brief Release the raw disk/VFS exclusion and block provider reference.
 * @param connection Borrowed connection; unpublished or retiring. */
void fuse_unclaim_block(struct fuse_connection *connection)
{
    if (!connection->block.device) return;
    struct fuse_connection **link=&fuse_block_mounts;
    while (*link && *link!=connection) link=&(*link)->block_next;
    if (*link) *link=connection->block_next;
    connection->block_next=NULL;
    block_device_put(&connection->block);
}

/** @brief Select and hold the actual block source for a fuseblk mount.
 * @param connection Borrowed unmounted connection. @param source Borrowed block inode.
 * @return Zero or negative type, media, readonly, or exclusion error. */
static int fuse_claim_block(struct fuse_connection *connection,const struct storage_node *source)
{
    if (!(source->flags&STORAGE_NODE_FLAG_DEV_BLOCK)) return -ENOTBLK;
    uint32_t disk=STORAGE_BLOCK_DISK_ID(source->volume_id);
    int32_t partition=STORAGE_BLOCK_PARTITION(source->volume_id);
    int rc=storage_disk_block_busy(disk,partition);
    if (rc) return rc<0 ? rc : -EBUSY;
    struct block_device_ref reference={0};
    rc=storage_disk_block_get(disk,&reference);
    if (rc) return rc;
    struct block_device_info info;
    rc=block_device_info(&reference,&info);
    if (!rc && (info.flags&BLOCK_DEVICE_READ_ONLY) && !(connection->flags&MS_RDONLY)) rc=-EROFS;
    if (!rc && (connection->block_size<info.block_size || !storage_block_rdev(source->volume_id))) rc=-EINVAL;
    if (rc) {
        block_device_put(&reference);
        return rc;
    }
    connection->block=reference;
    connection->disk=disk;
    connection->partition=partition;
    connection->device=storage_block_rdev(source->volume_id);
    connection->block_next=fuse_block_mounts;
    fuse_block_mounts=connection;
    return 0;
}

/** @copydoc fuse_mount */
int fuse_mount(struct task *task,const char *source,const char *type,const char *options,
               uint64_t flags,const struct storage_node *block,struct vfs_mount **out)
{
    *out=NULL;
    struct fuse_options parsed;
    int rc=fuse_options_parse(options,block!=NULL,&parsed);
    if (rc) return rc;
    struct task_file *file=task_file_for_fd(task,parsed.fd);
    if (!file || !file->fuse_connection || (file->flags&LINUX_O_ACCMODE)!=LINUX_O_RDWR) return -EINVAL;
    struct fuse_connection *connection=file->fuse_connection;
    if (connection->mounted || connection->disconnected) return -EINVAL;
    if (flags&(MS_LAZYTIME|MS_DIRSYNC)) return -EOPNOTSUPP;
    if ((!block && fuse_next_minor==0xfffffu) || fuse_next_cache_id==UINT32_MAX) return -ENOSPC;
    connection->cache_id=++fuse_next_cache_id;
    connection->uid=parsed.uid;
    connection->gid=parsed.gid;
    connection->allow_other=parsed.allow_other;
    connection->default_permissions=parsed.default_permissions;
    connection->block_size=parsed.block_size;
    connection->read_size=parsed.read_size;
    connection->flags=flags&VFS_SUPER_POLICY_MASK;
    connection->mounted_readonly=(connection->flags&MS_RDONLY)!=0;
    if (block) {
        rc=fuse_claim_block(connection,block);
        if (rc) return rc;
    } else {
        uint64_t minor=++fuse_next_minor;
        connection->device=(minor&255u)|((minor&~255u)<<12);
    }
    struct storage_node root;
    rc=fuse_root(connection,&root);
    if (!rc) {
        fuse_connection_get(connection);
        rc=vfs_mount_new(&fuse_backend,connection,NULL,&root,out);
        if (rc) fuse_connection_put(connection);
    }
    if (rc) {
        fuse_free_root(connection);
        fuse_unclaim_block(connection);
        return rc;
    }
    rc=vfs_mount_describe(*out,source && *source ? source : type,type,connection->device);
    if (!rc) rc=fuse_start(connection);
    if (rc) {
        vfs_mount_put(*out);
        *out=NULL;
        return rc;
    }
    connection->mounted=true;
    return 0;
}
