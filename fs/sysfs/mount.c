/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/mm_types.h>
#include <linux/fcntl.h>
#include <linux/slab.h>
#include <linux/mount.h>
#include <linux/poll.h>
#include <reliefnt/heap.h>
#include <reliefnt/pseudo_fs.h>
#include <reliefnt/permissions.h>
#include <reliefnt/inventory.h>
#include <reliefnt/module.h>
#include <reliefnt/sched.h>
#include "internal.h"
#include <linux/errno.h>

/** @brief Pin the original kernfs node or module instance for this inode.
 * @param name Borrowed intrinsic generated sysfs pathname.
 * @param out Receives an owned non-code identity, NULL for static inventory.
 * @param magic Required output, always false; sysfs links are ordinary links.
 * @return Zero or ENOENT; caller owns execution and releases the token. For
 * holders links the importing instance is authoritative: its dependency
 * keeps the provider instance stable. No module code or locks are retained.
 */
static int sysfs_key_identity(const char *name,void **out,bool *magic)
{
    *out = NULL;
    *magic = false;
    struct kernfs_node *kn = sysfs_find_node(name);
    if (kn) { *out = kn; return 0; }
    if(__builtin_strncmp(name,"/sys/module/",12))return 0;
    const char *part=name+12;size_t length=0;
    while(part[length] && part[length]!='/')++length;
    if(!__builtin_strncmp(part+length,"/holders/",9))part+=length+9;
    length=0;while(part[length] && part[length]!='/')++length;
    if(!length || length>=MODULE_NAME_LEN)return -ENOENT;
    char module_name[MODULE_NAME_LEN];__builtin_memcpy(module_name,part,length);module_name[length]=0;
    if(module_parameter_builtin_exists(module_name))return 0;
#ifdef CONFIG_MODULES
    /* Module tokens and kernfs nodes are both aligned. Keep module tokens
     * distinct without losing the pointer identity used by the VFS cache. */
    void *token = module_identity_get(module_name);
    if (!token) return -ENOENT;
    *out = (void *)((uintptr_t)token | 1ul);
    return 0;
#else
    return -ENOENT;
#endif
}
/** @brief Reject generated keys belonging to an unloaded module instance.
 * @param identity Borrowed retained instance token, never module image memory.
 * @return True only while that original runtime exists. No callback/code pin.
 */
static bool sysfs_key_alive(void *identity)
{
#ifdef CONFIG_MODULES
    if ((uintptr_t)identity & 1ul)
        return module_identity_alive((void *)((uintptr_t)identity & ~1ul));
#endif
    struct kernfs_node *kn = identity;
    return !kn || !(READ_ONCE(kn->flags) & KERNFS_REMOVING);
}
/** @brief Release a generated sysfs inode's non-code lifetime token.
 * @param identity Owned module-instance token, nullable; consumed once.
 * Final token free is outside the registry lock, without device or FS I/O.
 */
static void sysfs_key_put(void *identity)
{
#ifdef CONFIG_MODULES
    if ((uintptr_t)identity & 1ul) {
        module_identity_put((void *)((uintptr_t)identity & ~1ul));
        return;
    }
#endif
    kernfs_put(identity);
}

static int sysfs_open(const char *name, uint32_t flags, void **state)
{
    *state = NULL;
    struct kernfs_node *kn = sysfs_find_node(name);
    if (!kn) return 0;
    if (kernfs_type(kn) != KERNFS_FILE) { kernfs_put(kn); return 0; }
    /* sysfs checks for the requested operation even for privileged opens.
     * O_PATH only pins the node and must not require a show/store method. */
    if (!(flags & O_PATH) && (kernfs_root(kn)->flags & KERNFS_ROOT_EXTRA_OPEN_PERM_CHECK)) {
        const struct kernfs_ops *ops = kn->attr.ops;
        unsigned int access = flags & O_ACCMODE;
        if ((access != O_WRONLY && (!(kn->mode & 0444) || !ops->read)) ||
            (access != O_RDONLY && (!(kn->mode & 0222) || !ops->write))) {
            kernfs_put(kn);
            return -EACCES;
        }
    }
    struct kernfs_open_file *of = kzalloc(sizeof(*of), GFP_KERNEL);
    if (!of) { kernfs_put(kn); return -ENOMEM; }
    of->kn = kn;
    *state = of;
    return 0;
}

int sysfs_node_read(struct kernfs_open_file *of, uint64_t offset, void *buffer,
                    uint32_t capacity, uint32_t *read)
{
    struct kernfs_node *kn = of->kn;
    *read = 0;
    if (kernfs_type(kn) != KERNFS_FILE) return kernfs_type(kn) == KERNFS_DIR ? -EISDIR : -EINVAL;
    if (!kernfs_get_active(kn)) return -ENODEV;
    ssize_t n = kn->attr.ops->read(of, buffer, capacity, offset);
    kernfs_put_active(kn);
    if (n < 0) return n;
    if ((size_t)n > capacity) return -EIO;
    *read = n;
    return 0;
}

int sysfs_node_write(struct kernfs_open_file *of, uint64_t offset, const void *buffer,
                     uint32_t length, uint32_t *written)
{
    *written = 0;
    struct kernfs_node *kn = of->kn;
    if (kernfs_type(kn) != KERNFS_FILE) return -EINVAL;
    if (!length) return 0;
    if (length > PAGE_SIZE) length = PAGE_SIZE;
    char *buf = kmalloc(length + 1, GFP_KERNEL);
    if (!buf) return -ENOMEM;
    __builtin_memcpy(buf, buffer, length);
    buf[length] = 0;
    ssize_t n = -ENODEV;
    if (kernfs_get_active(kn)) {
        n = kn->attr.ops->write(of, buf, length, offset);
        kernfs_put_active(kn);
    }
    kfree(buf);
    if (n < 0) return n;
    if ((size_t)n > length) return -EIO;
    *written = n;
    return 0;
}

static int sysfs_read_open(void *state, uint64_t offset, void *buffer,
                           uint32_t capacity, uint32_t *read)
{
    return sysfs_node_read(state, offset, buffer, capacity, read);
}

static int sysfs_write_open(void *state, uint64_t offset, const void *buffer,
                            uint32_t length, uint32_t *written)
{
    return sysfs_node_write(state, offset, buffer, length, written);
}

static bool sysfs_owns_write_open(void *state)
{
    return state != NULL;
}

static bool sysfs_poll_open(void *state, short events, bool consume,
                            uint64_t *generation, short *ready)
{
    (void)consume;
    struct kernfs_open_file *of = state;
    int event = atomic_read(&of->kn->attr.event);
    if (generation) *generation = (unsigned int)event;
    *ready = events & (POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM);
    if (of->event != event || (READ_ONCE(of->kn->flags) & KERNFS_REMOVING))
        *ready |= POLLERR | (events & POLLPRI);
    return true;
}

static void sysfs_close(void *state)
{
    struct kernfs_open_file *of = state;
    if (!of) return;
    if (of->kn->attr.ops->release) of->kn->attr.ops->release(of);
    kernfs_put(of->kn);
    kfree(of);
}

/** @brief Retain the network captured by this generated filesystem instance.
 * @param instance Copied sysfs view, acquired before any provider lookup.
 */
static void sysfs_instance_get(void *instance)
{
    struct sysfs_instance *view=instance;
    get_net(view->net_ns);
}

/** @brief Release the network after the final generated inode is destroyed.
 * @param instance Owned sysfs view whose reference is consumed once.
 */
static void sysfs_instance_put(void *instance)
{
    struct sysfs_instance *view=instance;
    put_net(view->net_ns);
}

/** @brief Reject retained network keys after their original interface disappears.
 * @param instance Borrowed mount view. @param name Intrinsic generated path.
 * @param identity Module identity handled by the separate identity callbacks.
 * @return Zero or negative lookup errno under execution ownership.
 * Interface indices are never reused within the captured network.
 */
static int sysfs_key_authorize(void *instance,const char *name,void *identity)
{
    (void)identity;
    if(!sysfs_network_key(name))return 0;
    struct storage_node node;
    return sysfs_lookup_instance(instance,name,&node);
}

/** @copydoc sysfs_create_vfs_mount_in_net */
int sysfs_create_vfs_mount_in_net(struct net *ns,struct mount **out)
{
    static const struct vfs_pseudo_provider provider={.root="/sys",.filesystem="sysfs",
        .lookup_instance=sysfs_lookup_instance,.read_instance=sysfs_read_instance,
        .write_instance=sysfs_write_instance,.truncate=sysfs_parameter_truncate,
        .readdir_instance=sysfs_readdir_instance,.readlink_instance=sysfs_readlink_instance,
        .permissions=sysfs_parameter_permissions,.immediate_write=sysfs_immediate_write,
        .get_instance=sysfs_instance_get,.put_instance=sysfs_instance_put,
        .authorize=sysfs_key_authorize,
        .get_identity=sysfs_key_identity,.identity_alive=sysfs_key_alive,.put_identity=sysfs_key_put,
        .open=sysfs_open,.read_open=sysfs_read_open,.write_open=sysfs_write_open,
        .owns_write_open=sysfs_owns_write_open,.poll_open=sysfs_poll_open,.close=sysfs_close
    };
    const struct sysfs_instance view={.net_ns=ns};
    return vfs_pseudo_mount_new_with_state(&provider,&view,sizeof(view),out);
}

/** @copydoc sysfs_create_vfs_mount */
int sysfs_create_vfs_mount(struct mount **out)
{
    const struct task_struct *task=sched_current_task();
    return sysfs_create_vfs_mount_in_net(task && task->nsproxy ? task->nsproxy->net_ns : NULL,out);
}
