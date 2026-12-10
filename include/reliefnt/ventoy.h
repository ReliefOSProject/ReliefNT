/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_VENTOY_H
#define RELIEFNT_VENTOY_H

struct boot_info;

/** @brief Preserve the selected ISO's extent map from Ventoy's EFI variable.
 * @param boot Live EFI handoff with the snapshot used to validate firmware memory.
 */
void ventoy_boot_media_capture_efi(const struct boot_info *boot);
/** @brief Preserve the selected ISO's inline ACPI map, if the loader supplied it. */
void ventoy_boot_media_capture_acpi(void);
/** @brief Publish the selected Ventoy ISO after its backing disk is discovered. */
void ventoy_boot_media_start(void);

#endif
