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

/** @brief Check a range against one exact device BAR without scanning other BARs.
 * @param device Exact device identity selected by the registered driver.
 * @param bar Zero-based BAR index in the function's header.
 * @param phys Physical start of the range, including page-rounded coverage.
 * @param bytes Nonzero length; the complete page-aligned range must fit the
 * probed BAR size.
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
/** @brief Map covering pages inside one exact, quiesced device memory BAR.
 * @param device Exclusive PCI function identity. @param bar Low-dword BAR index.
 * @param phys Page-aligned physical start, which may be inside the BAR.
 * @param bytes Nonzero page-aligned mapping length.
 * @return Owned UC/RW/NX lease or NULL; release with pci_unmap_mmio.
 * Task context under execution ownership. Validates identity and BAR geometry
 * before mapping; never probes another function or trusts a high-dword BIR.
 */
void *pci_map_device_bar(const struct pci_device *device, uint8_t bar,
                         uint64_t phys, uint64_t bytes);
/** @brief Map firmware's assigned BAR0 page without probing or changing decode.
 * @param device Exact present PCI identity retained by the caller.
 * @param phys Expected page-aligned memory BAR0 base, never a caller-chosen range.
 * @return Owned 4096-byte UC/NX lease or NULL. Before firmware handoff the
 * caller may only read its device's architected capability header within the
 * first 16 bytes. No BAR sizing, decode changes or DMA start occurs here.
 * After handoff, only architected registers required to STOP that device may
 * be used until pci_device_bar_contains validates its full used aperture.
 * Complete that validation before preparing or enabling DMA. Release
 * using pci_unmap_mmio(pointer,4096) after hardware/users drain.
 */
void *pci_map_firmware_bar0(const struct pci_device *device, uint64_t phys);

/** @brief Map a page containing an advertised xHCI extended capability.
 * @param device Exact PCI xHCI identity. @param phys Assigned aligned BAR0 base.
 * @param offset Dword-aligned xHCI field at or above 0x10.
 * @param limit Conservative minimum BAR size, rounded to a PCI BAR power of
 * two. Bootstrap uses the mandatory port set only for the HCCPARAMS1, DBOFF
 * and RTSOFF dwords; an extended-capability walk requires the validated full
 * operational, port, doorbell and all-interrupter geometry. This inference
 * assumes those mandatory fields truthfully describe a conforming controller.
 * @return Owned 4096-byte UC/NX page lease, or NULL. The caller must bound the
 * chain and only access the dword within limit; mapping a page is not a BAR-size
 * proof. A capability beyond limit is declined even if it might be legitimate.
 * Do not probe a live BAR. After firmware handoff, HALT and bus-master
 * disable, size and validate the full mandatory and used BAR before other
 * accesses or DMA. Unmap the returned page with pci_unmap_mmio(page,4096).
 */
void *pci_map_xhci_firmware_cap_page(const struct pci_device *device,
                                      uint64_t phys, uint32_t offset, uint32_t limit);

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
