/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/acpi.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/string.h>
#include <linux/spinlock.h>

static DEFINE_RAW_SPINLOCK(acpi_table_lock);

static acpi_status get_table(struct acpi_table_desc *desc, struct acpi_table_header **out)
{
    unsigned long flags;
    raw_spin_lock_irqsave(&acpi_table_lock, flags);
    if (!desc->pointer)
        desc->pointer = acpi_os_map_memory(desc->address, desc->length);
    struct acpi_table_header *table = desc->pointer;
    acpi_status status = AE_OK;
    if (!table) {
        status = AE_NO_MEMORY;
    } else if (desc->length < sizeof(*table) || table->length != desc->length ||
               memcmp(table->signature, desc->signature.ascii, 4)) {
        status = AE_BAD_HEADER;
        if (!desc->validation_count) {
            acpi_os_unmap_memory(table, desc->length);
            desc->pointer = NULL;
        }
    } else {
        if (desc->validation_count != UINT16_MAX) ++desc->validation_count;
        *out = table;
    }
    raw_spin_unlock_irqrestore(&acpi_table_lock, flags);
    return status;
}

acpi_status acpi_get_table(char *signature, u32 instance, struct acpi_table_header **out)
{
    if (!signature || !out) return AE_BAD_PARAMETER;
    *out = NULL;
    struct acpi_table_list *list = &acpi_gbl_root_table_list;
    for (u32 i = 0; i < list->current_table_count; i++) {
        struct acpi_table_desc *desc = &list->tables[i];
        if (memcmp(signature, desc->signature.ascii, 4)) continue;
        if (instance > 1) { --instance; continue; }
        return get_table(desc, out);
    }
    return AE_NOT_FOUND;
}
EXPORT_SYMBOL(acpi_get_table);

acpi_status acpi_get_table_by_index(u32 index, struct acpi_table_header **out)
{
    if (!out) return AE_BAD_PARAMETER;
    *out = NULL;
    if (index >= acpi_gbl_root_table_list.current_table_count) return AE_BAD_PARAMETER;
    return get_table(&acpi_gbl_root_table_list.tables[index], out);
}
EXPORT_SYMBOL(acpi_get_table_by_index);

void acpi_put_table(struct acpi_table_header *table)
{
    if (!table) return;
    struct acpi_table_list *list = &acpi_gbl_root_table_list;
    unsigned long flags;
    raw_spin_lock_irqsave(&acpi_table_lock, flags);
    for (u32 i = 0; i < list->current_table_count; i++) {
        struct acpi_table_desc *desc = &list->tables[i];
        if (desc->pointer != table) continue;
        if (desc->validation_count && desc->validation_count != UINT16_MAX &&
            !--desc->validation_count && (desc->flags & ACPI_TABLE_ORIGIN_MASK) ==
                                          ACPI_TABLE_ORIGIN_INTERNAL_PHYSICAL) {
            acpi_os_unmap_memory(desc->pointer, desc->length);
            desc->pointer = NULL;
        }
        break;
    }
    raw_spin_unlock_irqrestore(&acpi_table_lock, flags);
}
EXPORT_SYMBOL(acpi_put_table);

int acpi_table_parse(char *signature, acpi_tbl_table_handler handler)
{
    struct acpi_table_header *table;
    if (!signature || !handler) return -EINVAL;
    if (ACPI_FAILURE(acpi_get_table(signature, 0, &table))) return -ENODEV;
    int rc = handler(table);
    acpi_put_table(table);
    return rc;
}
