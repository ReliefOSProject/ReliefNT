/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_KOBJECT_H
#define RELIEFNT_LINUX_KOBJECT_H
#include <linux/kref.h>

struct kobject;
struct kobj_type { void (*release)(struct kobject *kobj); };
struct kobject {
    const char *name;
    struct kobject *parent;
    const struct kobj_type *ktype;
    struct kref kref;
};
static inline const char *kobject_name(const struct kobject *kobj) { return kobj->name; }
static inline void kobject_init(struct kobject *kobj, const struct kobj_type *type)
{
    kref_init(&kobj->kref);
    kobj->ktype = type;
}
static inline struct kobject *kobject_get(struct kobject *kobj)
{
    if (kobj)
        kref_get(&kobj->kref);
    return kobj;
}
static inline struct kobject *kobject_get_unless_zero(struct kobject *kobj)
{
    return kobj && kref_get_unless_zero(&kobj->kref) ? kobj : NULL;
}
static inline void kobject_release_ref(struct kref *ref)
{
    struct kobject *kobj = container_of(ref, struct kobject, kref);
    if (kobj->ktype && kobj->ktype->release)
        kobj->ktype->release(kobj);
}
static inline void kobject_put(struct kobject *kobj)
{
    if (kobj)
        kref_put(&kobj->kref, kobject_release_ref);
}
#endif
