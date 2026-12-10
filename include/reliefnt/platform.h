/*
 * ReliefOS platform interface: declares firmware and machine identification.
 * Provides platform setup and system-information hooks to kernel services.
 */
#ifndef RELIEFNT_PLATFORM_H
#define RELIEFNT_PLATFORM_H

#include <reliefnt/multiboot2.h>

/**
 * @brief Capture SMBIOS inventory for DMI sysfs using proven EFI handoff mappings.
 * @param boot Borrowed parsed handoff and EFI memory map, or NULL.
 * BSP before the kernel root switch; unavailable spans remain absent.
 */
void platform_identity_init(const struct boot_info *boot);
/** @brief Resolve an EFI runtime-data span before leaving the loader mappings.
 * @param boot Borrowed active EFI handoff with a fresh memory map.
 * @param address Physical start supplied by firmware.
 * @param bytes Complete byte length to verify.
 * @return Borrowed identity alias or NULL if the span cannot be proven.
 */
const void *platform_efi_runtime_data(const struct boot_info *boot, uint64_t address,
                                     uint64_t bytes);
#define PLATFORM_DMI_FIELDS 15u
struct platform_dmi_info {
    /* bios vendor/version/date; system vendor/name/version/serial/uuid/sku/family;
     * board vendor/name/version/serial; chassis vendor. Empty means unavailable. */
    char values[PLATFORM_DMI_FIELDS][128];
};
/** @brief Return cached, validated SMBIOS strings; unavailable fields are empty. */
const struct platform_dmi_info *platform_dmi(void);

#endif
