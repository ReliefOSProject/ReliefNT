/*
 * ReliefOS EFI firmware interface: filesystem helpers plus the boot-services
 * memory-map capture used during early boot.
 */
#ifndef RELIEFNT_EFI_FS_H
#define RELIEFNT_EFI_FS_H

#include <reliefos/fs_abi.h>
#include <reliefnt/types.h>

/**
 * @brief Bring up the EFI firmware filesystem using the system table at system_table_addr.
 * @param system_table_addr Firmware-owned system table address, readable while
 *        the firmware page tables and boot services remain active.
 * @return None. BSP boot context before the kernel replaces firmware mappings.
 */
void efi_fs_init(uint64_t system_table_addr);
/**
 * @brief Close the EFI root volume and seal filesystem entry points.
 * @return None. Must be called before replacing the firmware page tables.
 *         The caller may still capture the final EFI memory map through
 *         efi_boot_memory_map() using its explicit system-table address.
 */
void efi_fs_shutdown(void);
/**
 * @brief Return true once the EFI filesystem is usable.
 */
bool efi_fs_ready(void);
/**
 * @brief Capture the live EFI memory map into buffer while boot services are active.
 * Reports descriptor geometry through out_entry_size/out_entry_count.
 * @param system_table_addr Firmware-owned system table address, valid before
 *        replacement of the firmware page tables.
 * @param buffer Writable memory-map destination.
 * @param buffer_bytes Destination capacity.
 * @param out_entry_size Output descriptor stride.
 * @param out_entry_count Output descriptor count.
 * @return 0 on success or a negative errno-style value. May be called after
 *         efi_fs_shutdown() to include memory released when the root volume closed.
 */
int efi_boot_memory_map(uint64_t system_table_addr, void *buffer,
                        uint64_t buffer_bytes, uint64_t *out_entry_size,
                        uint32_t *out_entry_count);
/** @brief Read a firmware variable while the loader's EFI mappings are active.
 * @param system_table_addr Reachable live EFI system table.
 * @param name NUL-terminated UTF-16 variable name.
 * @param guid Sixteen bytes of the EFI vendor GUID in wire order.
 * @param data Caller-owned writable buffer.
 * @param size In/out buffer capacity and returned data size.
 * @param attributes Optional output for the EFI variable attributes.
 * @return Zero on success or a negative errno. Does not use EFI filesystem state.
 */
int efi_boot_get_variable(uint64_t system_table_addr, const uint16_t *name,
                          const uint8_t guid[16], void *data, uint64_t *size,
                          uint32_t *attributes);
/**
 * @brief Capture the final map and end live EFI boot services with its map key.
 * @param system_table_addr Reachable live EFI system table.
 * @param image_handle Nonzero firmware image handle supplied by the loader.
 * @param buffer Caller-owned writable map storage retained after successful exit.
 * @param buffer_bytes Capacity of buffer in bytes.
 * @param out_entry_size Required output descriptor stride, zero on failure.
 * @param out_entry_count Required output descriptor count, zero on failure.
 * @return 0 after successful exit or negative errno-style failure. BSP only,
 * before replacing firmware mappings; a failure requires boot to stop.
 */
int efi_boot_exit_services(uint64_t system_table_addr, uint64_t image_handle,
                           void *buffer, uint64_t buffer_bytes,
                           uint64_t *out_entry_size, uint32_t *out_entry_count);
/**
 * @brief Read a bounded file into caller-owned storage without allocating pages.
 * @param path Absolute EFI path, including a leading slash.
 * @param buffer Writable destination of capacity bytes, valid across firmware calls.
 * @param capacity Destination capacity; files larger than it fail without reading.
 * @param out_len Required output set to bytes read only on success.
 * @return 0 on a complete read, or a negative errno-style value. Requires a
 *         live EFI filesystem and firmware services; use only before replacing
 *         the firmware page tables.
 */
int efi_fs_read_file_into(const char *path, void *buffer, size_t capacity,
                          size_t *out_len);
/**
 * @brief List up to capacity directory entries from path into entries, setting out_count.
 */
int efi_fs_list_dir(const char *path, struct reliefos_dir_entry *entries,
                    uint32_t capacity, uint32_t *out_count);

#endif
