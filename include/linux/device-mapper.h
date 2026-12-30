/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_DEVICE_MAPPER_H
#define _LINUX_DEVICE_MAPPER_H

#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/dm-ioctl.h>
#include <linux/list.h>
#include <linux/module.h>

#define DM_NAME "device-mapper"
#define DM_TARGET_SINGLETON 0x01
#define DM_TARGET_ALWAYS_WRITEABLE 0x02
#define DM_TARGET_IMMUTABLE 0x04
#define DM_TARGET_WILDCARD 0x08
#define DM_TARGET_PASSES_INTEGRITY 0x20
#define DM_TARGET_NOWAIT 0x80
#define DM_TARGET_PASSES_CRYPTO 0x100
#define DM_MAPIO_SUBMITTED 0
#define DM_MAPIO_REMAPPED 1
#define DM_MAPIO_REQUEUE 2
#define DM_MAPIO_DELAY_REQUEUE 3
#define DM_MAPIO_KILL 4
#define DM_ENDIO_DONE 0
#define DM_ENDIO_INCOMPLETE 1
#define DM_ENDIO_REQUEUE 2
#define DM_ENDIO_DELAY_REQUEUE 3
#define DM_STATUS_NOFLUSH_FLAG (1U << 0)

struct dm_table;
struct dm_target;
struct mapped_device;
struct dm_dev {
    struct block_device *bdev;
    struct file *bdev_file;
    struct dax_device *dax_dev;
    blk_mode_t mode;
    char name[16];
};
typedef enum { STATUSTYPE_INFO, STATUSTYPE_TABLE, STATUSTYPE_IMA } status_type_t;
typedef int (*dm_ctr_fn)(struct dm_target *, unsigned int, char **);
typedef void (*dm_dtr_fn)(struct dm_target *);
typedef int (*dm_map_fn)(struct dm_target *, struct bio *);
typedef int (*dm_endio_fn)(struct dm_target *, struct bio *, blk_status_t *);
typedef void (*dm_status_fn)(struct dm_target *, status_type_t, unsigned int, char *, unsigned int);
typedef int (*iterate_devices_callout_fn)(struct dm_target *, struct dm_dev *,
                                           sector_t, sector_t, void *);
typedef int (*dm_iterate_devices_fn)(struct dm_target *, iterate_devices_callout_fn, void *);

struct target_type {
    u64 features;
    const char *name;
    struct module *module;
    unsigned int version[3];
    dm_ctr_fn ctr;
    dm_dtr_fn dtr;
    dm_map_fn map;
    dm_endio_fn end_io;
    void (*presuspend)(struct dm_target *);
    void (*presuspend_undo)(struct dm_target *);
    void (*postsuspend)(struct dm_target *);
    int (*preresume)(struct dm_target *);
    void (*resume)(struct dm_target *);
    dm_status_fn status;
    int (*message)(struct dm_target *, unsigned int, char **, char *, unsigned int);
    int (*prepare_ioctl)(struct dm_target *, struct block_device **);
    int (*busy)(struct dm_target *);
    dm_iterate_devices_fn iterate_devices;
    void (*io_hints)(struct dm_target *, struct queue_limits *);
    struct list_head list;
};

struct dm_target {
    struct dm_table *table;
    struct target_type *type;
    sector_t begin, len;
    u32 max_io_len;
    unsigned int num_flush_bios, num_discard_bios, num_secure_erase_bios, num_write_zeroes_bios;
    unsigned int per_io_data_size;
    void *private;
    char *error;
    bool flush_supported:1;
    bool discards_supported:1;
    bool zone_reset_all_supported:1;
};

#define dm_target_offset(ti, sector) ((sector) - (ti)->begin)
int dm_register_target(struct target_type *type);
void dm_unregister_target(struct target_type *type);
int dm_get_device(struct dm_target *ti, const char *path, blk_mode_t mode, struct dm_dev **result);
void dm_put_device(struct dm_target *ti, struct dm_dev *dev);
blk_mode_t dm_table_get_mode(struct dm_table *table);
sector_t dm_table_get_size(struct dm_table *table);
struct mapped_device *dm_table_get_md(struct dm_table *table);
struct gendisk *dm_disk(struct mapped_device *md);
struct dm_target *dm_table_find_target(struct dm_table *table, sector_t sector);
int dm_table_create(struct dm_table **result, blk_mode_t mode, unsigned int nr,
                    struct mapped_device *md);
int dm_table_add_target(struct dm_table *table, const char *name, sector_t start,
                        sector_t len, char *params);
void dm_table_destroy(struct dm_table *table);

#endif
