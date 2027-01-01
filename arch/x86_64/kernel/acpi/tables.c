/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/acpi.h>
#include <linux/acpi_pmtmr.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <reliefnt/multiboot2.h>
#include <reliefnt/paging.h>
#include <reliefnt/memory_topology.h>
#include "../../platform/firmware_internal.h"

static const struct acpi_table_rsdp *acpi_root_rsdp;
static bool legacy_8042_present = true;
/** @brief Borrowed boot map while the loader's physical identity map is active. */
static const struct boot_info *acpi_early_boot;
#define ACPI_RESOURCE_MAX 4096u
struct acpi_boot_resource {
    uint64_t start, bytes;
};
static struct acpi_table_desc initial_tables[ACPI_RESOURCE_MAX];
struct acpi_table_list acpi_gbl_root_table_list = {
    .tables = initial_tables,
    .max_table_count = ACPI_RESOURCE_MAX,
};
static struct acpi_boot_resource acpi_resources[ACPI_RESOURCE_MAX];
static uint32_t acpi_resource_count;

/**
 * Acpi read32.
 * @param base Value supplied by the caller.
 * @param offset Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
static uint32_t acpi_read32(const uint8_t *base, uint32_t offset)
{
    uint32_t value = 0;
    if (!base) {
        return 0;
    }
    for (uint32_t i = 0; i < 4; ++i) {
        value |= (uint32_t)base[offset + i] << (i * 8U);
    }
    return value;
}

/**
 * Acpi read64.
 * @param base Value supplied by the caller.
 * @param offset Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
static uint64_t acpi_read64(const uint8_t *base, uint32_t offset)
{
    uint64_t value = 0;
    if (!base) {
        return 0;
    }
    for (uint32_t i = 0; i < 8; ++i) {
        value |= (uint64_t)base[offset + i] << (i * 8U);
    }
    return value;
}

static void acpi_pm_timer_init(const uint8_t *fadt, uint32_t length)
{
#ifdef CONFIG_X86_PM_TIMER
    pmtmr_ioport = 0;
    if (!fadt || length < 116u || fadt[91] != 4u) return;
    uint32_t flags = acpi_read32(fadt, 112);
    if (flags & (1u << 20)) return; /* HW_REDUCED_ACPI has no fixed registers. */
    uint64_t address = acpi_read32(fadt, 76);
    if (length >= 220u && acpi_read64(fadt, 212)) {
        /* A nonzero X_PM_TMR_BLK supersedes PM_TMR_BLK. Do not silently use
         * the legacy address when the preferred GAS is unsupported/invalid. */
        /* PM_TMR is read as one 32-bit register even on 24-bit counters. */
        if (fadt[208] != 1u || fadt[209] != 32u ||
            fadt[210] || (fadt[211] && fadt[211] != 3u)) return;
        address = acpi_read64(fadt, 212);
    }
    if (!address || address > 0xfffcu) return;
    pmtmr_ioport = address;
#else
    (void)fadt;
    (void)length;
#endif
}

/**
 * Acpi guid equal.
 * @param a Value supplied by the caller.
 * @param b Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
static int acpi_guid_equal(const uint8_t *a, const uint8_t *b)
{
    if (!a || !b) {
        return 0;
    }
    for (uint32_t i = 0; i < 16U; ++i) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

/**
 * Acpi bytes equal.
 * @param a Value supplied by the caller.
 * @param b Value supplied by the caller.
 * @param length Maximum number of elements available in the related buffer.
 * @return The value or status produced by the operation.
 */
static int acpi_bytes_equal(const char *a, const char *b, uint32_t length)
{
    if (!a || !b) {
        return 0;
    }
    for (uint32_t i = 0; i < length; ++i) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

/**
 * Acpi checksum valid.
 * @param table Value supplied by the caller.
 * @param length Maximum number of elements available in the related buffer.
 * @return The value or status produced by the operation.
 */
static int acpi_checksum_valid(const uint8_t *table, uint32_t length)
{
    uint8_t checksum = 0;
    if (!table || !length || length > 1024U * 1024U) {
        return 0;
    }
    for (uint32_t i = 0; i < length; ++i) {
        checksum = (uint8_t)(checksum + table[i]);
    }
    return checksum == 0;
}

/**
 * Acpi rsdp valid.
 * @param rsdp Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
static int acpi_rsdp_valid(const struct acpi_table_rsdp *rsdp)
{
    uint8_t checksum = 0;
    if (!rsdp || !acpi_bytes_equal(rsdp->signature, "RSD PTR ", 8)) {
        return 0;
    }
    for (uint32_t i = 0; i < 20U; ++i) {
        checksum = (uint8_t)(checksum + ((const uint8_t *)rsdp)[i]);
    }
    if (checksum != 0) {
        return 0;
    }
    if (rsdp->revision >= 2 &&
        (rsdp->length < sizeof(*rsdp) || rsdp->length > 4096U ||
         !acpi_checksum_valid((const uint8_t *)rsdp, rsdp->length))) {
        return 0;
    }
    return 1;
}

/**
 * Acpi scan rsdp range.
 * @param start Value supplied by the caller.
 * @param end Value supplied by the caller.
 * @return The value or status produced by the operation.
 */
static const struct acpi_table_rsdp *acpi_scan_rsdp_range(uint32_t start,
                                                     uint32_t end)
{
    for (uint32_t address = (start + 15U) & ~15U;
         address + sizeof(struct acpi_table_rsdp) <= end;
         address += 16U) {
        const struct acpi_table_rsdp *rsdp =
            (const struct acpi_table_rsdp *)(uintptr_t)address;
        if (acpi_rsdp_valid(rsdp)) {
            return rsdp;
        }
    }
    return 0;
}

/**
 * Acpi scan rsdp.
 * @return The value or status produced by the operation.
 */
static const struct acpi_table_rsdp *acpi_scan_rsdp(void)
{
    const struct acpi_table_rsdp *rsdp;
    uint16_t ebda_segment = *(const volatile uint16_t *)(uintptr_t)0x40e;
    uint32_t ebda = (uint32_t)ebda_segment << 4;
    if (ebda >= 0x400U && ebda < 0xa0000U) {
        uint32_t ebda_end = ebda + 1024U;
        if (ebda_end > 0xa0000U) {
            ebda_end = 0xa0000U;
        }
        rsdp = acpi_scan_rsdp_range(ebda, ebda_end);
        if (rsdp) {
            return rsdp;
        }
    }
    return acpi_scan_rsdp_range(0xe0000U, 0x100000U);
}

/** @brief Resolve a complete ACPI physical span with the active mapping.
 * @param address Physical first byte. @param bytes Nonzero extent length.
 * @return Borrowed readable alias or NULL when its mapping cannot be proved.
 */
static const void *acpi_physical_span(uint64_t address, uint64_t bytes);

/** @brief Validate an RSDP without accessing bytes outside a proven span.
 * @param physical Physical RSDP address. @return Borrowed valid alias or NULL.
 */
static const struct acpi_table_rsdp *acpi_resolve_rsdp(uint64_t physical)
{
    const struct acpi_table_rsdp *rsdp = acpi_physical_span(physical, 20);
    if (!rsdp) return NULL;
    if (rsdp->revision >= 2) {
        rsdp = acpi_physical_span(physical, sizeof(*rsdp));
        if (!rsdp || rsdp->length < sizeof(*rsdp) || rsdp->length > 4096) return NULL;
        rsdp = acpi_physical_span(physical, rsdp->length);
        if (!rsdp) return NULL;
    }
    return acpi_rsdp_valid(rsdp) ? rsdp : NULL;
}

/** @brief Find an EFI configuration-table RSDP through proven identity spans.
 * @param system_table Live EFI system table physical address.
 * @return Borrowed valid RSDP alias or NULL. Called before ExitBootServices.
 */
static const struct acpi_table_rsdp *acpi_rsdp_from_efi(uint64_t system_table)
{
    static const uint8_t acpi_guids[][16] = {
        /* EFI_ACPI_20_TABLE_GUID and EFI_ACPI_TABLE_GUID. */
        {0x71, 0xe8, 0x68, 0x88, 0xf1, 0xe4, 0xd3, 0x11,
         0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81},
        {0x30, 0x2d, 0x9d, 0xeb, 0x88, 0x2d, 0xd3, 0x11,
         0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d},
    };
    uint64_t entry_count;
    uint64_t config_table;
    const uint8_t *st = acpi_physical_span(system_table, 120);
    if (!st) return NULL;
    /* EFI_SYSTEM_TABLE.ConfigurationTable fields are at offsets 104/112. */
    entry_count = acpi_read64(st, 104);
    config_table = acpi_read64(st, 112);
    if (!entry_count || entry_count > 1024U || !config_table) return NULL;
    const uint8_t *entries = acpi_physical_span(config_table, entry_count * 24U);
    if (!entries) return NULL;
    for (uint64_t i = 0; i < entry_count; ++i) {
        const uint8_t *entry = entries + i * 24U;
        uint64_t table_address = acpi_read64(entry, 16);
        for (uint32_t guid = 0; guid < sizeof(acpi_guids) / sizeof(acpi_guids[0]); ++guid) {
            if (acpi_guid_equal(entry, acpi_guids[guid])) {
                const struct acpi_table_rsdp *rsdp = acpi_resolve_rsdp(table_address);
                if (rsdp) return rsdp;
            }
        }
    }
    return 0;
}

/** @brief Check a span inside the Multiboot block already parsed by the loader.
 * @param start Physical first byte. @param bytes Nonzero bounded extent.
 * @return True only for bytes inside the validated borrowed handoff block.
 */
static bool acpi_multiboot_identity_range(uint64_t start, uint64_t bytes)
{
    const struct boot_info *boot = acpi_early_boot;
    if (!boot || !boot->multiboot_info) return false;
    const struct multiboot2_info *info = (const void *)(uintptr_t)boot->multiboot_info;
    uint64_t base = boot->multiboot_info, size = info->total_size;
    return start >= base && start - base < size && bytes <= size - (start - base);
}

/** @brief Resolve a bounded ACPI physical span in the current boot phase.
 * @param address Physical start. @param bytes Complete required byte length.
 * @return Borrowed proven identity or direct-map alias, or NULL.
 * The i386 entry proves its first 4 GiB; active EFI amd64 entry and descriptor
 * coverage prove firmware spans until sparse kernel mapping is published.
 */
static const void *acpi_physical_span(uint64_t address, uint64_t bytes)
{
    if (!address || !bytes || address >= RELIEFNT_KERNEL_DIRECT_MAP_SIZE ||
        bytes > RELIEFNT_KERNEL_DIRECT_MAP_SIZE - address ||
        !paging_phys_addressable(address, bytes)) return NULL;
    if (!mm_bootstrap_topology()) {
        if (acpi_multiboot_identity_range(address, bytes)) return (const void *)(uintptr_t)address;
        if (acpi_early_boot && acpi_early_boot->efi_system_table)
            return firmware_identity_range(acpi_early_boot, address, bytes) ?
                (const void *)(uintptr_t)address : NULL;
        return acpi_early_boot && acpi_early_boot->bios_identity_4g &&
            address < 0x100000000ULL && bytes <= 0x100000000ULL - address ?
            (const void *)(uintptr_t)address : NULL;
    }
    if (!paging_kernel_direct_map_range(address, bytes)) return NULL;
    return paging_kernel_direct_map(address);
}

/** @brief Capture an EFI RSDP while boot services and identity mappings live.
 * @param boot Writable handoff with a fresh EFI map and active services.
 * Preserves a valid Multiboot RSDP, otherwise records the configuration-table
 * RSDP. This performs no firmware calls and never follows unproved pointers.
 */
void efi_acpi_get_rsdp_addr(struct boot_info *boot)
{
    if (!boot || !boot->efi_boot_services_active || !boot->efi_system_table) return;
    acpi_early_boot = boot;
    if (acpi_resolve_rsdp(boot->rsdp_addr)) return;
    const struct acpi_table_rsdp *rsdp = acpi_rsdp_from_efi(boot->efi_system_table);
    boot->efi_rsdp_addr = (uintptr_t)rsdp;
}

/**
 * @brief Find a validated root-listed ACPI table through the active mapping.
 * @param rsdp Borrowed readable RSDP in the current address space.
 * @param signature Four-byte table signature.
 * @return Borrowed validated table or NULL for absent, malformed or unmapped data.
 */
static const struct acpi_table_header *acpi_find_table(const struct acpi_table_rsdp *rsdp,
                                                      const char signature[4])
{
    if (!rsdp || !signature) {
        return 0;
    }
    for (uint32_t root_index = 0; root_index < 2U; ++root_index) {
        const uint8_t *root;
        uint64_t root_address;
        uint32_t root_length;
        uint32_t entry_size;
        uint32_t entry_count;
        if (root_index == 0U) {
            if (rsdp->revision < 2 || !rsdp->xsdt_physical_address) {
                continue;
            }
            root_address = rsdp->xsdt_physical_address;
            entry_size = 8;
        } else {
            if (!rsdp->rsdt_physical_address) {
                continue;
            }
            root_address = rsdp->rsdt_physical_address;
            entry_size = 4;
        }
        root = acpi_physical_span(root_address, sizeof(struct acpi_table_header));
        if (!root) continue;
        root_length = ((const struct acpi_table_header *)root)->length;
        if (root_length < sizeof(struct acpi_table_header) || root_length > 16U * 1024U * 1024U ||
            !(root = acpi_physical_span(root_address, root_length)) ||
            !acpi_checksum_valid(root, root_length)) {
            continue;
        }
        entry_count = (root_length - sizeof(struct acpi_table_header)) / entry_size;
        for (uint32_t i = 0; i < entry_count; ++i) {
            uint64_t address = entry_size == 8
                                   ? acpi_read64(root, sizeof(struct acpi_table_header) + i * 8U)
                                   : acpi_read32(root, sizeof(struct acpi_table_header) + i * 4U);
            const struct acpi_table_header *table;
            if (!address) {
                continue;
            }
            table = acpi_physical_span(address, sizeof(*table));
            if (!table) continue;
            if (acpi_bytes_equal(table->signature, signature, 4) &&
                table->length >= sizeof(struct acpi_table_header) && table->length <= 16U * 1024U * 1024U &&
                (table = acpi_physical_span(address, table->length)) &&
                acpi_checksum_valid((const uint8_t *)table, table->length)) {
                return table;
            }
        }
    }
    return 0;
}

/** @brief Record one verified nonempty ACPI physical span without allocation.
 * @param start Physical start. @param bytes Complete byte length.
 * @return Resource index or a negative errno. Duplicate spans share the index.
 */
static int acpi_resource_add(uint64_t start, uint64_t bytes)
{
    if (!start || !bytes || start >= RELIEFNT_KERNEL_DIRECT_MAP_SIZE ||
        bytes > RELIEFNT_KERNEL_DIRECT_MAP_SIZE - start || !paging_phys_addressable(start, bytes))
        return -EINVAL;
    for (uint32_t i = 0; i < acpi_resource_count; ++i)
        if (acpi_resources[i].start == start && acpi_resources[i].bytes == bytes) return i;
    if (acpi_resource_count == ACPI_RESOURCE_MAX) return -ENOSPC;
    uint32_t index = acpi_resource_count++;
    acpi_resources[index] = (struct acpi_boot_resource){.start = start, .bytes = bytes};
    return index;
}


/* Descriptors for SDTs have contiguous indices. Root structures and FACS
 * reservations also protect memory, but are not ordinary checksummed SDTs. */
static void acpi_install_table(acpi_physical_address address,
                               const struct acpi_table_header *header)
{
    struct acpi_table_list *list = &acpi_gbl_root_table_list;
    if (acpi_bytes_equal(header->signature, ACPI_SIG_RSDT, 4) ||
        acpi_bytes_equal(header->signature, ACPI_SIG_XSDT, 4)) return;
    for (u32 i = 0; i < list->current_table_count; i++)
        if (list->tables[i].address == address) return;
    for (unsigned int i = 0; i < 4; ++i) {
        char c = header->signature[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '!')) return;
    }
    if (!acpi_checksum_valid((const uint8_t *)header, header->length)) return;
    struct acpi_table_desc *desc = &list->tables[list->current_table_count++];
    *desc = (struct acpi_table_desc) {
        .address = address, .length = header->length,
        .flags = ACPI_TABLE_ORIGIN_INTERNAL_PHYSICAL | ACPI_TABLE_IS_VERIFIED,
    };
    __builtin_memcpy(desc->signature.ascii, header->signature, 4);
}

/** @brief Record a bounded ACPI table if its complete physical extent is readable.
 * @param address Candidate physical SDT address.
 * @param table Optional output receiving the borrowed identity table pointer.
 * @return 1 for a recorded table, 0 for malformed input, or negative errno.
 */
static int acpi_resource_table(uint64_t address, const struct acpi_table_header **table)
{
    const struct acpi_table_header *header = acpi_physical_span(address, sizeof(*header));
    if (!header || header->length < sizeof(*header) || header->length > 16U * 1024U * 1024U ||
        !acpi_physical_span(address, header->length)) return 0;
    int index = acpi_resource_add(address, header->length);
    if (index < 0) return index;
    acpi_install_table(address, header);
    if (table) *table = header;
    return 1;
}

/** @brief Capture RSDP, root, referenced SDTs and DSDT/FACS as boot resources.
 * @return 0 or negative errno. BSP before bootstrap publication while proven
 * firmware identity spans remain readable; malformed tables are skipped.
 */
int acpi_table_init(void)
{
    if (mm_bootstrap_topology()) return -EBUSY;
    acpi_resource_count = 0;
    acpi_gbl_root_table_list.current_table_count = 0;
    const struct acpi_table_rsdp *rsdp = acpi_root_rsdp;
    if (!rsdp) return 0;
    uint64_t rsdp_bytes = rsdp->revision >= 2 ? rsdp->length : 20;
    int rc = acpi_resource_add((uintptr_t)rsdp, rsdp_bytes);
    if (rc < 0) return rc;
    for (unsigned which = 0; which < 2; ++which) {
        uint64_t physical = which ? rsdp->rsdt_physical_address :
            (rsdp->revision >= 2 ? rsdp->xsdt_physical_address : 0);
        uint32_t entry_size = which ? 4 : 8;
        if (!physical) continue;
        const struct acpi_table_header *root;
        rc = acpi_resource_table(physical, &root);
        if (rc < 0) return rc;
        if (!rc || !acpi_checksum_valid((const uint8_t *)root, root->length)) continue;
        uint32_t count = (root->length - sizeof(*root)) / entry_size;
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t *raw = (const uint8_t *)root;
            uint32_t offset = sizeof(*root) + i * entry_size;
            uint64_t address = entry_size == 8 ? acpi_read64(raw, offset) : acpi_read32(raw, offset);
            const struct acpi_table_header *table;
            rc = acpi_resource_table(address, &table);
            if (rc < 0) return rc;
            if (!rc || !acpi_bytes_equal(table->signature, "FACP", 4) || table->length < 44) continue;
            const uint8_t *fadt = (const uint8_t *)table;
            uint64_t dsdt = acpi_read32(fadt, 40);
            if (table->length >= 148 && acpi_read64(fadt, 140)) dsdt = acpi_read64(fadt, 140);
            rc = acpi_resource_table(dsdt, NULL);
            if (rc < 0) return rc;
#ifdef CONFIG_ACPI
            if (!(table->length >= 116 && (acpi_read32(fadt, 112) & (1u << 20)))) {
                uint64_t facs = acpi_read32(fadt, 36);
                if (table->length >= 140 && acpi_read64(fadt, 132))
                    facs = acpi_read64(fadt, 132);
                const uint8_t *header = acpi_physical_span(facs, 8);
                if (header && acpi_bytes_equal((const char *)header, "FACS", 4)) {
                    uint32_t length = acpi_read32(header, 4);
                    if (length >= 64 && length <= 16U * 1024U * 1024U &&
                        acpi_physical_span(facs, length)) {
                        rc = acpi_resource_add(facs, length);
                        if (rc < 0) return rc;
                    }
                }
            }
#endif
        }
    }
    return 0;
}

uint64_t acpi_os_get_root_pointer(void)
{
    return (uintptr_t)acpi_root_rsdp;
}

/** @brief Copy the proven RSDP prefix and zero-pad older firmware descriptors.
 * @param buffer Caller-owned writable buffer.
 * @param capacity Available bytes, at least the size of a revision 2 descriptor.
 * @return Whether a valid boot descriptor was copied.
 */
bool x86_acpi_copy_rsdp(void *buffer, size_t capacity)
{
    const struct acpi_table_rsdp *rsdp = acpi_resolve_rsdp(acpi_os_get_root_pointer());
    if (!rsdp || capacity < sizeof(*rsdp))
        return false;
    __builtin_memset(buffer, 0, capacity);
    __builtin_memcpy(buffer, rsdp, rsdp->revision >= 2 ? sizeof(*rsdp) : 20);
    return true;
}

/** @brief Count ACPI spans captured before bootstrap allocation.
 * @return Stable count; no physical page ownership is transferred.
 */
uint32_t x86_acpi_reservation_count(void) { return acpi_resource_count; }

/** @brief Read one captured ACPI physical span.
 * @param index Zero-based inventory index. @param start Required base output.
 * @param bytes Required byte-length output.
 * @return True for a valid entry; false for invalid arguments or index.
 */
bool x86_acpi_reservation(uint32_t index, uint64_t *start, uint64_t *bytes)
{
    if (index >= acpi_resource_count || !start || !bytes) return false;
    *start = acpi_resources[index].start;
    *bytes = acpi_resources[index].bytes;
    return true;
}


void *acpi_os_map_memory(acpi_physical_address where, acpi_size length)
{
    return (void *)acpi_physical_span(where, length);
}

void acpi_os_unmap_memory(void *where, acpi_size length)
{
    /* Early identity mappings and the kernel direct map have no PTE owner here. */
    (void)where;
    (void)length;
}

/** @brief Select a validated root while the boot loader mappings are live. */
void acpi_boot_table_init(const struct boot_info *boot)
{
    acpi_early_boot = boot;
    acpi_root_rsdp = boot ? acpi_resolve_rsdp(boot->rsdp_addr) : NULL;
    if (!acpi_root_rsdp && boot) acpi_root_rsdp = acpi_resolve_rsdp(boot->efi_rsdp_addr);
    if (!acpi_root_rsdp && boot && boot->bios_identity_4g && !boot->efi_system_table)
        acpi_root_rsdp = acpi_scan_rsdp();
    const struct acpi_table_header *fadt = acpi_root_rsdp ?
        acpi_find_table(acpi_root_rsdp, ACPI_SIG_FADT) : NULL;
    const u8 *bytes = (const u8 *)fadt;
    /* IA-PC Boot Architecture Flags starts at FADT byte 109 (ACPI 2.0). */
    legacy_8042_present = !fadt || fadt->revision < 2 || fadt->length < 111 ||
                          (bytes[109] & (1u << 1));
    acpi_pm_timer_init((const u8 *)fadt, fadt ? fadt->length : 0);
}

/** @copydoc acpi_legacy_8042_present */
bool acpi_legacy_8042_present(void)
{
    return legacy_8042_present;
}
