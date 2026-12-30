/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _KOBJ_MAP_H_
#define _KOBJ_MAP_H_
#include <linux/kobject.h>
#include <linux/mutex.h>

struct kobj_map;
struct module;
typedef struct kobject *kobj_probe_t(dev_t dev, int *index, void *data);

struct kobj_map *kobj_map_init(kobj_probe_t *base, struct mutex *lock);
int kobj_map(struct kobj_map *domain, dev_t start, unsigned long range, struct module *owner,
             kobj_probe_t *probe, int (*lock)(dev_t, void *), void *data);
void kobj_unmap(struct kobj_map *domain, dev_t start, unsigned long range);
struct kobject *kobj_lookup(struct kobj_map *domain, dev_t dev, int *index);
#endif
