/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DM_INTERNAL_H
#define DM_INTERNAL_H
#include <linux/device-mapper.h>
#include <linux/file.h>
#include <linux/idr.h>
#include <linux/init.h>
#include <linux/mutex.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/wait.h>

struct dm_dev_internal {
    struct list_head list;
    unsigned int count;
    struct dm_dev dm_dev;
};

struct dm_table {
    struct mapped_device *md;
    blk_mode_t mode;
    struct list_head devices;
    unsigned int num_targets, num_allocated;
    struct dm_target targets[];
};

struct mapped_device {
    struct list_head list;
    struct gendisk *disk;
    struct dm_table *map, *inactive;
    struct mutex suspend_lock;
    char name[DM_NAME_LEN], uuid[DM_UUID_LEN];
    unsigned int event_nr;
    atomic_t open_count;
    bool suspended, deferred_remove, deleting;
    wait_queue_head_t eventq;
};

#define DM_ANY_MINOR (-1)
extern struct list_head dm_devices;
extern struct mutex dm_mutex;
extern struct target_type linear_target, zero_target;
struct target_type *dm_get_target_type(const char *name);
void dm_put_target_type(struct target_type *type);
int dm_target_iterate(void (*fn)(struct target_type *, void *), void *data);
bool dm_table_depends_on(struct dm_table *table, struct mapped_device *md);
extern const struct attribute_group *dm_groups[];
int dm_create(int minor, struct mapped_device **result);
void dm_destroy(struct mapped_device *md);
void dm_event(struct mapped_device *md);
int dm_suspend(struct mapped_device *md, unsigned int flags);
int dm_resume(struct mapped_device *md);
int dm_table_create(struct dm_table **out, blk_mode_t mode, unsigned int nr, struct mapped_device *md);
int dm_split_args(int *argc, char ***argv, char *str);
int dm_parse_number(const char **text, u64 max, u64 *value);
int dm_target_init(void);
int dm_ioctl_init(void);
#endif
