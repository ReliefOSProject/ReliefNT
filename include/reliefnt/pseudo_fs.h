/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_PSEUDO_FS_H
#define RELIEFNT_PSEUDO_FS_H
#include <reliefnt/mount.h>

/* Immutable generated-file adapters use intrinsic backend keys, independently
 * of their visible namespace attachment. They never route global pathnames.
 * The descriptor and callbacks remain valid through the provider module pin. */
struct vfs_pseudo_provider {
    const char *root;
    const char *filesystem; /* Optional immutable proc mount type/source label. */
    struct module *owner;
    uint64_t mount_flags;
    int (*lookup)(const char *name,struct storage_node *node);
    int (*read)(const char *name,uint64_t offset,void *buffer,uint32_t capacity,uint32_t *read);
    /* Optional whole-value controls; default generated files remain readonly.
     * The adapter validates the retained instance before each operation. */
    int (*write)(const char *name,uint64_t offset,const void *buffer,uint32_t length,uint32_t *written);
    int (*truncate)(const char *name,uint64_t length);
    /* Whether a successful write is fully committed without a later flush. */
    bool (*immediate_write)(const char *name);
    bool (*immediate_write_instance)(void *instance,const char *name);
    int (*readdir)(const char *name,uint64_t *cursor,struct reliefos_dir_entry *entry);
    int (*readlink)(const char *name,char *buffer,uint32_t capacity);
    /* Optional identity trio: get transfers an owned pin on success, NULL for
     * an identity-free inode. Equal pins identify the same object; alive must
     * detect retirement without retargeting a reused identifier. */
    int (*get_identity)(const char *name,void **pin,bool *magic);
    int (*get_identity_instance)(void *instance,const char *name,void **pin,bool *magic);
    bool (*identity_alive)(void *pin);
    bool (*same_identity)(void *left, void *right);
    struct inode *(*get_inode)(void *identity);
    void (*put_identity)(void *pin);
    /* Authorize and transfer an exact target for a marked magic link. */
    int (*follow)(const char *name,struct path *out);
    int (*follow_instance)(void *instance,const char *name,struct path *out);
    /* Authorized pathless target metadata; EOPNOTSUPP requests path following. */
    int (*stat_link)(const char *name,struct kstat *out);
    int (*stat_link_instance)(void *instance,const char *name,struct kstat *out);
    int (*permissions)(const char *intrinsic,const struct storage_node *node,
                        struct reliefos_permissions *value,bool write);
    int (*permissions_instance)(void *instance,const char *intrinsic,
                        const struct storage_node *node,struct reliefos_permissions *value,
                        bool write);
    /* Optional intrinsic-key DAC; EOPNOTSUPP selects ordinary inode mode DAC. */
    int (*access)(const char *intrinsic,const struct task_struct *task,uint32_t access);
    int (*access_instance)(void *instance,const char *intrinsic,const struct task_struct *task,
                           uint32_t access);
    /* Optional nonblocking per-open capture. An owned state is consumed by
     * close even on failed open; NULL means ordinary stateless reads. Reads
     * through captured state remain valid after the inode identity retires.
     * write_open is optional; EOPNOTSUPP selects the live stateless write
     * unless owns_write_open identifies this capture as the write target. */
    int (*open)(const char *intrinsic,uint32_t flags,void **state);
    int (*open_instance)(void *instance,const char *intrinsic,uint32_t flags,void **state);
    int (*read_open)(void *state,uint64_t offset,void *buffer,uint32_t capacity,uint32_t *read);
    int (*write_open)(void *state,uint64_t offset,const void *buffer,uint32_t length,uint32_t *written);
    /** @brief Identify captures whose write results are terminal, including EOPNOTSUPP.
     * @param state Borrowed non-NULL capture. @return True to prevent stateless fallback.
     * Optional, execution-owned, without allocation or ownership transfer.
     */
    bool (*owns_write_open)(void *state);
    void (*close)(void *state);
    /* Optional per-open poll state, valid after the inode identity retires. */
    bool (*poll_open)(void *state,short events,bool consume,uint64_t *generation,short *ready);
    /* Optional provider-specific attributes after generic metadata is filled.
     * The intrinsic key and its identity remain valid during the call. */
    void (*getattr)(const char *name,struct kstat *out);
    void (*getattr_instance)(void *instance,const char *name,struct kstat *out);
    int (*truncate_instance)(void *instance,const char *name,uint64_t length);
    /* Optional instance policy. authorize returns zero or an access error;
     * identity is NULL before a new key has acquired its provider pin.
     * entry_visible returns false to skip an enumerated entry. */
    int (*authorize)(void *instance,const char *name,void *identity);
    bool (*entry_visible)(void *instance,const char *directory,const char *name);
    int (*reconfigure)(void *instance,uint64_t flags,const char *options);
    /* Optional instance-aware operations override their stateless counterparts.
     * The copied state is acquired before root lookup and released after the
     * final inode, including construction failure. Both lifecycle hooks are
     * required together and execute without mount graph locks. */
    void (*get_instance)(void *instance);
    void (*put_instance)(void *instance);
    int (*lookup_instance)(void *instance,const char *name,struct storage_node *node);
    int (*read_instance)(void *instance,const char *name,uint64_t offset,
                         void *buffer,uint32_t capacity,uint32_t *read);
    int (*write_instance)(void *instance,const char *name,uint64_t offset,
                          const void *buffer,uint32_t length,uint32_t *written);
    int (*readdir_instance)(void *instance,const char *name,uint64_t *cursor,
                            struct reliefos_dir_entry *entry);
    int (*readlink_instance)(void *instance,const char *name,char *buffer,uint32_t capacity);
};

/** @brief Create a referenced generated-file filesystem with owned inode keys.
 * @param provider Persistent descriptor; root and a lookup callback required.
 * @param out Empty output receiving a detached mount, empty on failure.
 * @return Zero or negative errno with balanced context/identity/provider pins.
 * Task context under execution ownership. Pins the provider before its first
 * callback. Live keys have no fixed capacity; one unretained lookup result is
 * cached until retain, replacement or final cleanup. Attachment names and
 * MS_MOVE do not alter intrinsic keys. No graph lock spans callbacks.
 */
int vfs_pseudo_mount_new(const struct vfs_pseudo_provider *provider,struct mount **out);

/** @brief Create a generated filesystem with an independently copied policy.
 * @param provider Persistent builtin/module descriptor with optional instance callbacks.
 * @param initial Borrowed initial policy bytes, required when size is nonzero.
 * @param size Policy size in bytes; the copy remains valid until final teardown.
 * @param out Empty output receiving a detached mount, empty on failure.
 * @return Zero or negative errno with provider, instance and context ownership balanced.
 * Cloned attachments share this instance. Execution ownership serializes its
 * callbacks and reconfiguration without holding the mount graph lock. Optional
 * get_instance/put_instance retain references embedded in the copied bytes.
 */
int vfs_pseudo_mount_new_with_state(const struct vfs_pseudo_provider *provider,
                                    const void *initial,size_t size,struct mount **out);
#endif
