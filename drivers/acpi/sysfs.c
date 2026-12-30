/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>

struct kobject *acpi_kobj;
EXPORT_SYMBOL_GPL(acpi_kobj);

struct acpi_table_attr {
    struct bin_attribute attr;
    char filename[8];
    u32 index;
};

static ssize_t acpi_table_show(struct file *file, struct kobject *kobj, struct bin_attribute *bin,
                               char *buf, loff_t pos, size_t size)
{
    struct acpi_table_attr *entry = container_of(bin, struct acpi_table_attr, attr);
    struct acpi_table_header *table;
    (void)file;
    (void)kobj;
    if (pos < 0) return -EINVAL;
    if (ACPI_FAILURE(acpi_get_table_by_index(entry->index, &table))) return -ENODEV;
    if ((u64)pos >= table->length) size = 0;
    else {
        if (size > table->length - (size_t)pos) size = table->length - (size_t)pos;
        memcpy(buf, (const char *)table + pos, size);
    }
    acpi_put_table(table);
    return size;
}

static int acpi_table_attr_init(struct kobject *dir, u32 index)
{
    struct acpi_table_list *list = &acpi_gbl_root_table_list;
    struct acpi_table_desc *desc = &list->tables[index];
    unsigned int instance = 0, count = 0;
    for (u32 i = 0; i < list->current_table_count; i++) {
        if (list->tables[i].signature.integer != desc->signature.integer) continue;
        ++count;
        if (i <= index) ++instance;
    }
    if (instance > 999) return -ERANGE;
    struct acpi_table_attr *entry = kzalloc(sizeof(*entry), GFP_KERNEL);
    if (!entry) return -ENOMEM;
    entry->index = index;
    memcpy(entry->filename, desc->signature.ascii, 4);
    if (count > 1)
        snprintf(entry->filename + 4, sizeof(entry->filename) - 4, "%u", instance);
    entry->attr.attr.name = entry->filename;
    entry->attr.attr.mode = 0400;
    entry->attr.read = acpi_table_show;
    entry->attr.size = desc->length;
    int rc = sysfs_create_bin_file(dir, &entry->attr);
    if (rc) kfree(entry);
    return rc;
}

static int __init acpi_sysfs_init(void)
{
    if (!firmware_kobj || !acpi_os_get_root_pointer()) return 0;
    acpi_kobj = kobject_create_and_add("acpi", firmware_kobj);
    if (!acpi_kobj) return -ENOMEM;
    struct kobject *dir = kobject_create_and_add("tables", acpi_kobj);
    if (!dir) {
        kobject_put(acpi_kobj);
        acpi_kobj = NULL;
        return -ENOMEM;
    }
    for (u32 i = 0; i < acpi_gbl_root_table_list.current_table_count; ++i) {
        int rc = acpi_table_attr_init(dir, i);
        if (rc) pr_warn("ACPI: cannot expose table %u (%d)\n", i, rc);
    }
    return 0;
}
subsys_initcall(acpi_sysfs_init);
