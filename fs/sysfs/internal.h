/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_SYSFS_INTERNAL_H
#define RELIEFNT_SYSFS_INTERNAL_H
#include <reliefnt/moduleparam.h>
#include <reliefnt/permissions.h>
#include <reliefnt/storage.h>
#include <reliefnt/net_namespace.h>
#include <reliefnt/text_stream.h>
#include <reliefnt/power.h>

enum attribute {
    A_DIR,
    A_LINK,
    A_ACPI_TABLE,
    A_DMI,
    A_CPUSET,
    A_CPU_ONLINE,
    A_TTY_ACTIVE,
    A_PACKAGE,
    A_CORE,
    A_SIBLINGS,
    A_PACKAGE_LIST,
    A_PCI_VENDOR,
    A_PCI_DEVICE,
    A_PCI_CLASS,
    A_PCI_REV,
    A_PCI_SUBVENDOR,
    A_PCI_SUBDEVICE,
    A_PCI_ALIAS,
    A_PCI_CONFIG,
    A_FB_NAME,
    A_FB_SIZE,
    A_FB_BPP,
    A_FB_STRIDE,
    A_FB_MODES,
    A_FB_DEV,
    A_FB_UEVENT,
    A_DRM_MODES,
    A_DRM_EDID,
    A_CONNECTED,
    A_ENABLED,
    A_PCI_UEVENT,
    A_BLOCK_NUMBER,
    A_BLOCK_TEXT,
    A_DRM_DEV,
    A_DRM_UEVENT,
    A_DRM_RENDER_DEV,
    A_DRM_RENDER_UEVENT,
    A_INPUT,
    A_MODULE_TEXT,
    A_MODULE_NUMBER,
    A_MODULE_PARAMETER,
    A_POWER_SUPPLY,
    A_POWER_CONTROL,
    A_ERROR
};
struct sys_node {
    const char *path;
    enum attribute attr;
    uint32_t index;
    const char *target;
    const char *parameter;
    uint64_t value;
};
typedef int (*sys_visit)(const struct sys_node *, void *);

#ifdef CONFIG_ACPI_LAPTOP_POWER
struct text_stream;
int sysfs_power_supplies(sys_visit visit, void *context);
void sysfs_power_supply_value(const struct sys_node *node, struct text_stream *stream);
#endif
int sysfs_power_walk(sys_visit visit, void *context);

struct sysfs_instance {
    struct net_namespace *net_ns;
};

#define SYSFS_TTY0_ACTIVE "/sys/devices/virtual/tty/tty0/active"
#define SYSFS_ACPI_TABLES "/sys/firmware/acpi/tables"

/** @brief Decode an intrinsic sysfs module parameter key.
 * @param path Borrowed provider-internal path, never a global routing input.
 * @param module Required MODULE_NAME_LEN-byte module output.
 * @param name Receives a borrowed local name within path.
 * @return True for one syntactically valid parameter key, false otherwise.
 * No locks, allocation or ownership transfer; caller retains the input.
 */
bool sysfs_parameter_key(const char *path,char module[MODULE_NAME_LEN],const char **name);
/** @brief Store a parameter through its retained generated inode.
 * @param path Borrowed intrinsic key whose identity was checked by provider.
 * @param offset Byte position, sysfs stores treat each write as a whole value.
 * @param buffer Validated payload.
 * @param length Payload bytes.
 * @param written Required output, zero on failure.
 * @return Zero or negative errno. Execution ownership required; registry
 * pins are balanced and no locks span string allocation.
 */
int sysfs_parameter_write(const char *path,uint64_t offset,const void *buffer,uint32_t length,uint32_t *written);
/** @brief Accept O_TRUNC's zero length only for an existing writable attribute.
 * @param path Borrowed retained intrinsic key.
 * @param length Requested size.
 * @return Zero or negative errno. Execution-owned, no allocation or mutation;
 * actual parameter changes happen only after a successful write.
 */
int sysfs_parameter_truncate(const char *path,uint64_t length);
/** @brief Read descriptor modes while retaining normal inventory permissions.
 * @param path Intrinsic generated key.
 * @param node Retained generated inode.
 * @param value Required metadata output.
 * @param write Whether metadata itself is being changed.
 * @return Zero or negative errno; metadata changes remain unsupported.
 * Execution ownership required; no references escape the function.
 */
int sysfs_parameter_permissions(const char *path,const struct storage_node *node,struct reliefos_permissions *value,bool write);

/** @brief Resolve a key using a mount's retained network view.
 * @param instance Borrowed sysfs_instance. @param path Intrinsic key.
 * @param node Required metadata output. @return Zero or negative errno.
 * Execution ownership serializes inventory access without transferring pins.
 */
int sysfs_lookup_instance(void *instance,const char *path,struct storage_node *node);
/** @brief Read inventory in the retained network view.
 * @param instance Borrowed sysfs_instance. @param path Intrinsic key.
 * @param offset Byte offset. @param buffer Output buffer.
 * @param capacity Buffer size. @param read Required byte count.
 * @return Zero or negative errno. No allocation or ownership transfer.
 */
int sysfs_read_instance(void *instance,const char *path,uint64_t offset,
                         void *buffer,uint32_t capacity,uint32_t *read);
/** @brief Enumerate children in the retained network view.
 * @param instance Borrowed sysfs_instance. @param path Intrinsic directory.
 * @param cursor Mutable enumeration offset. @param entry Required output.
 * @return One entry, zero EOF or negative errno under execution ownership.
 */
int sysfs_readdir_instance(void *instance,const char *path,uint64_t *cursor,
                            struct reliefos_dir_entry *entry);
/** @brief Read a relative device link in the retained network view.
 * @param instance Borrowed sysfs_instance. @param path Intrinsic link.
 * @param buffer Output bytes. @param capacity Available bytes.
 * @return Link length or negative errno. No ownership transfer.
 */
int sysfs_readlink_instance(void *instance,const char *path,char *buffer,uint32_t capacity);
/** @brief Visit live network devices and their attributes without allocation.
 * @param ns Borrowed retained scope. @param visit Synchronous node consumer.
 * @param context Consumer data. @return Visitor result under execution ownership.
 */
int sysfs_network_walk(struct net_namespace *ns,sys_visit visit,void *context);
/** @brief Identify the input inventory's intrinsic mount-relative keys.
 * @param path Provider key beginning with /sys.
 * @return True for input class, virtual input and evdev device-number paths.
 */
bool sysfs_input_key(const char *path);
/** @brief Visit the normalized input devices and their event interfaces.
 * @param visit Synchronous node consumer; path and target are borrowed.
 * @param context Visitor data.
 * @return First nonzero visitor result, or zero after enumeration.
 */
int sysfs_input_walk(sys_visit visit, void *context);
/** @brief Stream a Linux input attribute derived from the evdev endpoint.
 * @param node Resolved input file with a stable endpoint kind and attribute.
 * @param stream Caller-owned byte range.
 */
void sysfs_input_value(const struct sys_node *node, struct text_stream *stream);
/** @brief Identify intrinsic paths belonging to network class/device inventory.
 * @param path Borrowed intrinsic path. @return True for a network key.
 */
bool sysfs_network_key(const char *path);
/** @brief Identify a canonical network device's uevent control.
 * @param path Borrowed intrinsic path. @return True for a network uevent key.
 */
bool sysfs_network_uevent_key(const char *path);
/** @brief Identify a canonical device uevent control for store and mode policy.
 * @param path Borrowed intrinsic path whose live inode is checked by the provider.
 * @return True for a device uevent key. No lookup or allocation.
 */
bool sysfs_uevent_key(const char *path);
/** @brief Emit a parsed action for a live interface in the mount's network.
 * @param instance Borrowed retained sysfs view. @param path Intrinsic control key.
 * @param action Validated action. @param uuid Validated synthetic UUID or 0.
 * @return Zero or ENOENT. Execution ownership stabilizes the interface identity.
 */
int sysfs_network_uevent(void *instance,const char *path,const char *action,const char *uuid);
/** @brief Store a device uevent action or an ordinary module parameter.
 * @param instance Borrowed retained sysfs view. @param path Live intrinsic key.
 * @param offset Ignored whole-value offset. @param buffer Validated bytes.
 * @param length Byte count. @param written Required count, cleared on failure.
 * @return Zero or negative errno. Execution-owned, network events retain the
 * mount's scope and global device events retain initial-user delivery policy.
 * All property bytes are copied before return.
 */
int sysfs_write_instance(void *instance,const char *path,uint64_t offset,
                          const void *buffer,uint32_t length,uint32_t *written);
#endif
