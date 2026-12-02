/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/mount.h>
#include <linux/poll.h>
#include <reliefnt/heap.h>
#include <reliefnt/pty.h>
#include <reliefnt/pseudo_fs.h>
#include <reliefnt/permissions.h>
#include <reliefnt/inventory.h>
#include <reliefnt/module.h>
#include <reliefnt/sched.h>
#include "internal.h"
#include <linux/errno.h>

/** @brief Retain only the actual module instance represented by this key.
 * @param name Borrowed intrinsic generated sysfs pathname.
 * @param out Receives an owned non-code identity, NULL for static inventory.
 * @param magic Required output, always false; sysfs links are ordinary links.
 * @return Zero or ENOENT; caller owns execution and releases the token. For
 * holders links the importing instance is authoritative: its dependency
 * keeps the provider instance stable. No module code or locks are retained.
 */
static int sysfs_key_identity(const char *name,void **out,bool *magic)
{
    *out=NULL;*magic=false;
    if(__builtin_strncmp(name,"/sys/module/",12))return 0;
    const char *part=name+12;size_t length=0;
    while(part[length] && part[length]!='/')++length;
    if(!__builtin_strncmp(part+length,"/holders/",9))part+=length+9;
    length=0;while(part[length] && part[length]!='/')++length;
    if(!length || length>=MODULE_NAME_LEN)return -ENOENT;
    char module_name[MODULE_NAME_LEN];__builtin_memcpy(module_name,part,length);module_name[length]=0;
    if(module_parameter_builtin_exists(module_name))return 0;
#ifdef CONFIG_MODULES
    *out=module_identity_get(module_name);return *out ? 0 : -ENOENT;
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
    return module_identity_alive(identity);
#else
    return !identity;
#endif
}
/** @brief Release a generated sysfs inode's non-code lifetime token.
 * @param identity Owned module-instance token, nullable; consumed once.
 * Final token free is outside the registry lock, without device or FS I/O.
 */
static void sysfs_key_put(void *identity)
{
#ifdef CONFIG_MODULES
    module_identity_put(identity);
#else
    (void)identity;
#endif
}

struct sysfs_foreground_view {
    uint64_t generation;
    uint32_t length;
    char value[sizeof("tty4294967295\n") - 1];
};

/** @brief Allocate a per-description notification cursor for tty0/active.
 * @param name Intrinsic sysfs key. @param flags Already authorized open flags.
 * @param state Receives the owned cursor or NULL for ordinary sysfs files.
 * @return Zero or negative ENOMEM without publishing a partial cursor.
 */
static int sysfs_foreground_open(const char *name, uint32_t flags, void **state)
{
    (void)flags;
    *state = NULL;
    if (__builtin_strcmp(name, SYSFS_TTY0_ACTIVE)) return 0;
    struct sysfs_foreground_view *view = kernel_malloc(sizeof(*view));
    if (!view) return -ENOMEM;
    *view = (struct sysfs_foreground_view){0};
    *state = view;
    return 0;
}

/** @brief Render and acknowledge the current foreground VT on a fresh read.
 * @param state Borrowed cursor, serialized by the kernel execution transaction.
 * @param offset Byte position. @param buffer Destination for up to capacity bytes.
 * @param capacity Available bytes. @param read Receives the number copied.
 * @return Zero or a negative sysfs error; zero-length reads do not acknowledge.
 * Nonzero continuation offsets read the existing snapshot if it has been filled.
 */
static int sysfs_foreground_read(void *state, uint64_t offset, void *buffer,
                                 uint32_t capacity, uint32_t *read)
{
    struct sysfs_foreground_view *view = state;
    *read = 0;
    if (!capacity) return 0;
    if (!offset || !view->length) {
        int rc = sysfs_read(SYSFS_TTY0_ACTIVE, 0, view->value, sizeof(view->value), &view->length);
        if (rc) return rc;
        view->generation = pty_vt_foreground_generation();
    }
    if (offset < view->length) {
        uint32_t count = view->length - (uint32_t)offset;
        if (count > capacity) count = capacity;
        __builtin_memcpy(buffer, view->value + offset, count);
        *read = count;
    }
    return 0;
}

/** @brief Report normal file readiness and unacknowledged foreground changes.
 * @param state Borrowed per-description cursor. @param events Requested bits.
 * @param consume Delivery hint; only a fresh read acknowledges this attribute.
 * @param generation Optional output for the live change generation.
 * @param ready Receives readiness, including unconditional POLLERR on change.
 * @return True when the retained sysfs cursor handled the readiness query.
 */
static bool sysfs_foreground_poll(void *state, short events, bool consume,
                                 uint64_t *generation, short *ready)
{
    (void)consume;
    const struct sysfs_foreground_view *view = state;
    uint64_t current = pty_vt_foreground_generation();
    if (generation) *generation = current;
    *ready = events & (POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM);
    if (!view->length || view->generation != current)
        *ready |= POLLERR | (events & POLLPRI);
    return true;
}

/** @brief Release the final reference's foreground notification cursor.
 * @param state Owned capture, consumed once.
 */
static void sysfs_foreground_close(void *state)
{
    kernel_free(state);
}

/** @brief Retain the network captured by this generated filesystem instance.
 * @param instance Copied sysfs view, acquired before any provider lookup.
 */
static void sysfs_instance_get(void *instance)
{
    struct sysfs_instance *view=instance;
    net_namespace_get(view->net_ns);
}

/** @brief Release the network after the final generated inode is destroyed.
 * @param instance Owned sysfs view whose reference is consumed once.
 */
static void sysfs_instance_put(void *instance)
{
    struct sysfs_instance *view=instance;
    net_namespace_put(view->net_ns);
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
int sysfs_create_vfs_mount_in_net(struct net_namespace *ns,struct vfs_mount **out)
{
    static const struct vfs_pseudo_provider provider={.root="/sys",.filesystem="sysfs",
        .lookup_instance=sysfs_lookup_instance,.read_instance=sysfs_read_instance,
        .write_instance=sysfs_write_instance,.truncate=sysfs_parameter_truncate,
        .readdir_instance=sysfs_readdir_instance,.readlink_instance=sysfs_readlink_instance,
        .permissions=sysfs_parameter_permissions,.immediate_write=sysfs_uevent_key,
        .get_instance=sysfs_instance_get,.put_instance=sysfs_instance_put,
        .authorize=sysfs_key_authorize,
        .get_identity=sysfs_key_identity,.identity_alive=sysfs_key_alive,.put_identity=sysfs_key_put,
        .open=sysfs_foreground_open,.read_open=sysfs_foreground_read,
        .poll_open=sysfs_foreground_poll,.close=sysfs_foreground_close
    };
    const struct sysfs_instance view={.net_ns=ns};
    return vfs_pseudo_mount_new_with_state(&provider,&view,sizeof(view),out);
}

/** @copydoc sysfs_create_vfs_mount */
int sysfs_create_vfs_mount(struct vfs_mount **out)
{
    const struct task *task=sched_current_task();
    return sysfs_create_vfs_mount_in_net(task ? task->net_ns : NULL,out);
}
