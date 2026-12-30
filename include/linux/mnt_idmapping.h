/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_MNT_IDMAPPING_H
#define _LINUX_MNT_IDMAPPING_H
#include <linux/uidgid.h>

struct mnt_idmap;
extern struct mnt_idmap nop_mnt_idmap, invalid_mnt_idmap;
extern struct user_namespace init_user_ns;

typedef struct { uid_t val; } vfsuid_t;
typedef struct { gid_t val; } vfsgid_t;
#define VFSUIDT_INIT(id) ((vfsuid_t){ __kuid_val(id) })
#define VFSGIDT_INIT(id) ((vfsgid_t){ __kgid_val(id) })
#define INVALID_VFSUID VFSUIDT_INIT(INVALID_UID)
#define INVALID_VFSGID VFSGIDT_INIT(INVALID_GID)
#define AS_KUIDT(id) KUIDT_INIT(__vfsuid_val(id))
#define AS_KGIDT(id) KGIDT_INIT(__vfsgid_val(id))

static inline uid_t __vfsuid_val(vfsuid_t id) { return id.val; }
static inline gid_t __vfsgid_val(vfsgid_t id) { return id.val; }
static inline bool vfsuid_valid(vfsuid_t id) { return uid_valid(AS_KUIDT(id)); }
static inline bool vfsgid_valid(vfsgid_t id) { return gid_valid(AS_KGIDT(id)); }
static inline bool vfsuid_eq_kuid(vfsuid_t a, kuid_t b) { return vfsuid_valid(a) && uid_eq(AS_KUIDT(a), b); }
static inline bool vfsgid_eq_kgid(vfsgid_t a, kgid_t b) { return vfsgid_valid(a) && gid_eq(AS_KGIDT(a), b); }
static inline bool vfsuid_eq(vfsuid_t a, vfsuid_t b) { return vfsuid_eq_kuid(a, AS_KUIDT(b)); }
static inline bool vfsgid_eq(vfsgid_t a, vfsgid_t b) { return vfsgid_eq_kgid(a, AS_KGIDT(b)); }
static inline kuid_t vfsuid_into_kuid(vfsuid_t id) { return AS_KUIDT(id); }
static inline kgid_t vfsgid_into_kgid(vfsgid_t id) { return AS_KGIDT(id); }
static inline bool vfsuid_has_mapping(struct user_namespace *ns, vfsuid_t id)
{
    return kuid_has_mapping(ns, AS_KUIDT(id));
}
static inline bool vfsgid_has_mapping(struct user_namespace *ns, vfsgid_t id)
{
    return kgid_has_mapping(ns, AS_KGIDT(id));
}

/** @brief Snapshot the immutable UID and GID extents of a mount's user namespace. */
struct mnt_idmap *alloc_mnt_idmap(struct user_namespace *mnt_userns);
struct mnt_idmap *mnt_idmap_get(struct mnt_idmap *idmap);
void mnt_idmap_put(struct mnt_idmap *idmap);
/** @brief Translate an inode owner into the mount view. */
vfsuid_t make_vfsuid(struct mnt_idmap *idmap, struct user_namespace *fs_userns, kuid_t uid);
vfsgid_t make_vfsgid(struct mnt_idmap *idmap, struct user_namespace *fs_userns, kgid_t gid);
/** @brief Translate an owner from the mount view back into the filesystem. */
kuid_t from_vfsuid(struct mnt_idmap *idmap, struct user_namespace *fs_userns, vfsuid_t uid);
kgid_t from_vfsgid(struct mnt_idmap *idmap, struct user_namespace *fs_userns, vfsgid_t gid);
static inline bool vfsuid_has_fsmapping(struct mnt_idmap *map, struct user_namespace *ns, vfsuid_t id)
{
    return uid_valid(from_vfsuid(map, ns, id));
}
static inline bool vfsgid_has_fsmapping(struct mnt_idmap *map, struct user_namespace *ns, vfsgid_t id)
{
    return gid_valid(from_vfsgid(map, ns, id));
}
#endif
