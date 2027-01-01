/*
 * ReliefOS PCI interface: declares architecture-neutral PCI configuration APIs.
 * Used by device discovery and PCI-backed kernel drivers.
 */
#ifndef RELIEFNT_PCI_H
#define RELIEFNT_PCI_H

#include <reliefnt/types.h>
#include <reliefos/driver.h>

struct pci_device {
    uint8_t bus;
    uint8_t slot;
    uint8_t function;
    uint16_t vendor_id;
    uint16_t device_id;
    uint8_t class_code;
    uint8_t subclass;
    uint8_t prog_if;
    uint8_t revision;
};

/** @brief Serialize the CF8/CFC transaction across IRQs and CPUs.
 * @param bus PCI bus.
 * @param slot PCI slot.
 * @param function PCI function.
 * @param offset Config offset.
 * @return Register value. IRQ-safe config lock; no allocation/ownership.
 */
uint32_t pci_config_read32(uint8_t bus, uint8_t slot, uint8_t function,
                           uint8_t offset);
/** @brief Write an atomic CF8/CFC transaction.
 * @param bus PCI bus.
 * @param slot PCI slot.
 * @param function PCI function.
 * @param offset Config offset.
 * @param value New word.
 * @return None. IRQ-safe config lock, no ownership transfer.
 */
void pci_config_write32(uint8_t bus, uint8_t slot, uint8_t function,
                        uint8_t offset, uint32_t value);
/** @brief Read a halfword through serialized config access.
 * @param bus PCI bus.
 * @param slot PCI slot.
 * @param function PCI function.
 * @param offset Even offset.
 * @return Halfword. IRQ safe, no ownership.
 */
uint16_t pci_config_read16(uint8_t bus, uint8_t slot, uint8_t function,
                           uint8_t offset);
/** @brief Write exactly one halfword, preserving adjacent status W1C bits.
 * @param bus PCI bus.
 * @param slot PCI slot.
 * @param function PCI function.
 * @param offset Even offset.
 * @param value New halfword.
 * @return None. IRQ-safe config lock, no ownership transfer.
 */
void pci_config_write16(uint8_t bus, uint8_t slot, uint8_t function,
                        uint8_t offset, uint16_t value);
/* Write one config byte without touching neighboring status or control bits. */
void pci_config_write8(uint8_t bus, uint8_t slot, uint8_t function,
                       uint8_t offset, uint8_t value);
/**
 * @brief Probe one PCI function and optionally copy its scalar identification fields.
 * @param bus PCI bus number.
 * @param slot PCI device slot.
 * @param function PCI function number.
 * @param out Optional writable scalar identity; NULL only tests presence.
 * @return Zero for a present function or internal -1 when the vendor ID is absent.
 * @par Context
 * Each config transaction uses the IRQ-safe PCI config lock. No device binding, allocation, retained pointer or provider ownership is created.
 */
int pci_read_device(uint8_t bus, uint8_t slot, uint8_t function,
                    struct pci_device *out);
/**
 * @brief Scan PCI for the first device matching vendor_id/device_id; 0 if found.
 */
int pci_find_device(uint16_t vendor_id, uint16_t device_id,
                    struct pci_device *out);

/** @brief Read one exact, quiesced function's assigned memory BAR resource.
 * @param device Exact PCI identity selected by the driver.
 * @param bar Low-dword BAR index in the function's header.
 * @param address Receives the assigned physical base, including a subpage offset.
 * @param bytes Receives the actual implemented byte length.
 * @return True on success. Outputs are untouched on failure. Task context under
 * execution ownership after hardware has drained. The serialized sizing probe
 * saves and restores decode and BAR values while preserving bus mastering.
 */
bool pci_device_memory_bar(const struct pci_device *device, uint8_t bar,
                           uint64_t *address, uint64_t *bytes);

/** @brief Check a range against one exact device BAR without scanning other BARs.
 * @param device Exact device identity selected by the registered driver.
 * @param bar Zero-based BAR index in the function's header.
 * @param phys Exact physical start of the requested register range.
 * @param bytes Nonzero byte length. The complete requested range must fit the
 * probed BAR size. Subpage resources and offsets are supported.
 * @return True only for that function's implemented memory BAR. Task context
 * under execution ownership after the device has drained; the probe disables
 * PCI decode only while serialized config access is held.
 */
bool pci_device_bar_contains(const struct pci_device *device, uint8_t bar,
                             uint64_t phys, uint64_t bytes);

/** @brief Resolve an assigned 16-bit I/O BAR0 and validate the used extent.
 * Caller exclusively owns a quiesced function and supplies the byte count.
 * Temporarily disables decode under the PCI config lock to determine size.
 * On failure the output is untouched and the old config is restored.
 */
int pci_device_io_bar0(const struct pci_device *device, uint16_t bytes,
                       uint16_t *port);

/** @brief Enumerate every present PCI function by stable bus/slot/function index.
 * @param index Zero-based ordinal among present functions.
 * @param out Receives complete module-facing identity; borrowed output.
 * @return 0, -EINVAL or -ENODEV. Task context, bounded configuration scan.
 */
int pci_enumerate(uint32_t index, struct reliefos_driver_pci_device *out);

/** @brief Release exactly one matching PCI MMIO mapping reference.
 * @param ptr Owned pointer returned by map_mmio; invalid/stale pointers ignored.
 * @param bytes Original requested byte length, required to match the lease.
 * @return None. Task context under execution transaction; device stopped first.
 * Final low reference restores attributes; the final high reference retires its
 * virtual mapping and table pages after all CPU TLBs have been synchronized.
 */
void pci_unmap_mmio(void *ptr, uint64_t bytes);

/** @brief Map an exclusively controlled PCI BAR from its aligned base UC/RW/NX.
 * @param phys Page-aligned memory BAR base.
 * @param bytes Requested bytes; covering pages must lie entirely within BAR.
 * @return Owned mapping lease or NULL; task context under execution ownership.
 * High physical BARs use the reserved inherited device virtual window; repeated
 * exact claims share a pointer. Caller drains device/users before exact unmap.
 */
void *pci_map_mmio(uint64_t phys, uint64_t bytes);
/** @brief Map a byte range inside one exact, quiesced device memory BAR.
 * @param device Exclusive PCI function identity. @param bar Low-dword BAR index.
 * @param phys Physical start, which may be inside the BAR or a CPU page.
 * @param bytes Nonzero exact byte length within the resource.
 * @return Owned UC/RW/NX lease or NULL; release with pci_unmap_mmio.
 * Task context under execution ownership. Validates identity and BAR geometry
 * before mapping; never probes another function or trusts a high-dword BIR.
 * CPU mappings cover whole pages and the returned pointer retains the physical
 * page offset. The caller accesses only the requested device bytes and releases
 * the original pointer and byte count.
 */
void *pci_map_device_bar(const struct pci_device *device, uint8_t bar,
                         uint64_t phys, uint64_t bytes);
/** @brief Map firmware's assigned BAR0 page without probing or changing decode.
 * @param device Exact present PCI identity retained by the caller.
 * @param phys Expected assigned memory BAR0 base, never a caller-chosen range.
 * @return Owned UC/NX lease from BAR0 to the end of its containing CPU page,
 * or NULL. Its byte count is 4096 - (phys & 4095). Before firmware handoff the
 * caller may only read its device's architected capability header within the
 * first 16 bytes. No BAR sizing, decode changes or DMA start occurs here.
 * After handoff, only architected registers required to STOP that device may
 * be used until pci_device_bar_contains validates its full used aperture.
 * Complete that validation before preparing or enabling DMA. Release
 * using pci_unmap_mmio(pointer,4096 - (phys & 4095)) after hardware/users drain.
 */
void *pci_map_firmware_bar0(const struct pci_device *device, uint64_t phys);

/** @brief Size and map an assigned xHCI memory BAR0 before firmware handoff.
 * @param device Exact PCI xHCI function with no active OS driver.
 * @param bytes Receives the validated whole-page length, capped at 16 MiB.
 * Zero indicates an invalid BAR. A nonzero length is retained if mapping fails.
 * @return Owned UC/NX lease or NULL. Task context under driver admission.
 * The PCI transaction suppresses I/O and memory decode while measuring BAR0,
 * then restores the command and BAR before mapping. Bus mastering is unchanged.
 * The caller must bound all register accesses by the returned length and
 * release the lease with pci_unmap_mmio() after stopping hardware and users.
 */
void *pci_map_xhci_bar0(const struct pci_device *device, uint32_t *bytes);

struct pci_root_bar {
    void *mmio;
    uint64_t base, length;
    uint32_t original_low, original_high;
    uint16_t original_command;
    bool wide, assigned;
};

/** @brief Claim BAR0 for a PIO-only root-bus endpoint under execution ownership.
 * Use the assigned BAR, or allocate from an untranslated ACPI memory window
 * [first, end). A zero window permits use of assigned resources only.
 * On failure the original BAR and command are preserved. The caller owns the
 * function exclusively and can undo the claim after stopping the device.
 */
bool pci_claim_root_bar0(const struct pci_device *device, uint64_t first, uint64_t end,
                          struct pci_root_bar *claim);
void pci_release_root_bar0(const struct pci_device *device, struct pci_root_bar *claim);

/** @brief Map one documented section of the live HD 520 GTTMMADR BAR.
 * @param device Exact PCI 8086:1916 display function.
 * @param offset Zero for the MMIO registers, or 8 MiB for the GGTT.
 * @param bytes 2 MiB for registers, or the GGTT size from the GGC mirror.
 * @return Owned UC mapping lease or NULL. No BAR sizing or decode changes.
 * Callers serialize device ownership and release via pci_unmap_mmio().
 */
void *pci_map_hd520_gttmmadr(const struct pci_device *device,
                             uint32_t offset, uint32_t bytes);
#endif
