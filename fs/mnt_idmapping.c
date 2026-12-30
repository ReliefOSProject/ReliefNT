/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/err.h>
#include <linux/export.h>
#include <linux/mnt_idmapping.h>
#include <linux/refcount.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/user_namespace.h>

struct mnt_idmap {
    struct uid_gid_map uid_map, gid_map;
    refcount_t count;
};

struct mnt_idmap nop_mnt_idmap = { .count = REFCOUNT_INIT(1) };
struct mnt_idmap invalid_mnt_idmap = { .count = REFCOUNT_INIT(1) };
EXPORT_SYMBOL_GPL(nop_mnt_idmap);
EXPORT_SYMBOL_GPL(invalid_mnt_idmap);

static bool permanent_map(const struct mnt_idmap *map)
{
    return map == &nop_mnt_idmap || map == &invalid_mnt_idmap;
}

static void release_extents(struct uid_gid_map *map)
{
    if (map->nr_extents > UID_GID_MAP_MAX_BASE_EXTENTS) {
        kfree(map->forward);
        kfree(map->reverse);
    }
}

static int snapshot_extents(struct uid_gid_map *dst, const struct uid_gid_map *src)
{
    u32 count = __atomic_load_n(&src->nr_extents, __ATOMIC_ACQUIRE);
    size_t bytes = count * sizeof(struct uid_gid_extent);
    if (count <= UID_GID_MAP_MAX_BASE_EXTENTS) {
        memcpy(dst->extent, src->extent, bytes);
    } else {
        dst->forward = kmemdup(src->forward, bytes, GFP_KERNEL_ACCOUNT);
        dst->reverse = kmemdup(src->reverse, bytes, GFP_KERNEL_ACCOUNT);
        if (!dst->forward || !dst->reverse) {
            kfree(dst->forward);
            kfree(dst->reverse);
            return -ENOMEM;
        }
    }
    dst->nr_extents = count;
    return 0;
}

struct mnt_idmap *alloc_mnt_idmap(struct user_namespace *ns)
{
    if (!ns) ns = &init_user_ns;
    struct mnt_idmap *map = kzalloc(sizeof(*map), GFP_KERNEL_ACCOUNT);
    if (!map) return ERR_PTR(-ENOMEM);
    refcount_set(&map->count, 1);
    int err = snapshot_extents(&map->uid_map, &ns->uid_map);
    if (!err) err = snapshot_extents(&map->gid_map, &ns->gid_map);
    if (err) {
        mnt_idmap_put(map);
        return ERR_PTR(err);
    }
    return map;
}

struct mnt_idmap *mnt_idmap_get(struct mnt_idmap *map)
{
    if (!permanent_map(map)) refcount_inc(&map->count);
    return map;
}
EXPORT_SYMBOL_GPL(mnt_idmap_get);

void mnt_idmap_put(struct mnt_idmap *map)
{
    if (permanent_map(map) || !refcount_dec_and_test(&map->count)) return;
    release_extents(&map->uid_map);
    release_extents(&map->gid_map);
    kfree(map);
}
EXPORT_SYMBOL_GPL(mnt_idmap_put);

vfsuid_t make_vfsuid(struct mnt_idmap *map, struct user_namespace *fs, kuid_t uid)
{
    if (map == &nop_mnt_idmap) return VFSUIDT_INIT(uid);
    if (map == &invalid_mnt_idmap) return INVALID_VFSUID;
    return (vfsuid_t){ map_id_down(&map->uid_map, from_kuid(fs, uid)) };
}
EXPORT_SYMBOL_GPL(make_vfsuid);

vfsgid_t make_vfsgid(struct mnt_idmap *map, struct user_namespace *fs, kgid_t gid)
{
    if (map == &nop_mnt_idmap) return VFSGIDT_INIT(gid);
    if (map == &invalid_mnt_idmap) return INVALID_VFSGID;
    return (vfsgid_t){ map_id_down(&map->gid_map, from_kgid(fs, gid)) };
}
EXPORT_SYMBOL_GPL(make_vfsgid);

kuid_t from_vfsuid(struct mnt_idmap *map, struct user_namespace *fs, vfsuid_t uid)
{
    if (map == &nop_mnt_idmap) return AS_KUIDT(uid);
    if (map == &invalid_mnt_idmap) return INVALID_UID;
    return make_kuid(fs, map_id_up(&map->uid_map, __vfsuid_val(uid)));
}
EXPORT_SYMBOL_GPL(from_vfsuid);

kgid_t from_vfsgid(struct mnt_idmap *map, struct user_namespace *fs, vfsgid_t gid)
{
    if (map == &nop_mnt_idmap) return AS_KGIDT(gid);
    if (map == &invalid_mnt_idmap) return INVALID_GID;
    return make_kgid(fs, map_id_up(&map->gid_map, __vfsgid_val(gid)));
}
EXPORT_SYMBOL_GPL(from_vfsgid);
