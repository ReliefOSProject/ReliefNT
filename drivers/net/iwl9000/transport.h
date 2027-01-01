/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_IWL9000_TRANSPORT_H
#define RELIEFNT_IWL9000_TRANSPORT_H

#include "firmware.h"
#include <reliefnt/lock.h>

#define IWL9000_RX_COUNT 512u
#define IWL9000_RX_POSTED (IWL9000_RX_COUNT - 8u)
#define IWL9000_RX_POOL_PAGES 64u
#define IWL9000_RX_POOLS ((IWL9000_RX_POSTED + IWL9000_RX_POOL_PAGES - 1) / IWL9000_RX_POOL_PAGES)
#define IWL9000_TX_COUNT 256u
#define IWL9000_TX_QUEUES 31u
#define IWL9000_TX_DATA_QUEUES 4u
#define IWL9000_TX_SLOT_SIZE 4096u
#define IWL9000_TX_FRAME_MAX 2342u
#define IWL9000_PAGE_SIZE 4096u
#define IWL9000_UPLOAD_SIZE 0x20000u
#define IWL9000_DMA_MASK ((UINT64_C(1) << 36) - 1)
#define IWL9000_COMMAND_MAX 4084u
#define IWL9000_PAGING_BLOCKS 33u
#define IWL9000_NVM_SECTIONS 13u

/** @brief Exclusive coherent DMA lease, freed only after a confirmed STOP. */
struct iwl9000_dma {
    uint8_t *data;
    uint64_t address;
    uint32_t size;
};

/** @brief PCI platform operations retained through transport destruction.
 * All MMIO accesses are ordered, uncached, naturally aligned bus accesses.
 * DMA is x86 cache-coherent, contiguous and page-aligned within the given
 * 36-bit mask. Allocation/free use the exact requested byte count.
 * wait_us is sleepable, releases execution ownership for long waits, and
 * returns a negative errno if interrupted. It never runs this transport's
 * worker recursively. Interrupt capture calls only read32/write32.
 * Optional trace runs only during serialized initialization/recovery. Stage
 * names are static literals, result is -EINPROGRESS on entry, zero on success
 * or a negative errno. It must not reenter the transport or inspect payloads.
 */
struct iwl9000_bus_ops {
    uint32_t (*read32)(void *context, uint32_t offset);
    void (*write32)(void *context, uint32_t offset, uint32_t value);
    void (*write8)(void *context, uint32_t offset, uint8_t value);
    uint64_t (*now_us)(void *context);
    int (*wait_us)(void *context, uint32_t microseconds);
    int (*busmaster)(void *context, bool enable);
    int (*dma_alloc)(void *context, uint32_t size, uint64_t mask,
                     uint8_t **out_data, uint64_t *out_address);
    void (*dma_free)(void *context, uint8_t *data, uint64_t address, uint32_t size);
    void (*trace)(void *context, const char *stage, int result);
};

/** @brief One checked, borrowed firmware notification, valid during its callback. */
struct iwl9000_notification {
    const uint8_t *data;
    uint32_t size;
    uint8_t opcode, group, queue, index;
};

typedef int (*iwl9000_notification_fn)(void *, const struct iwl9000_notification *);

enum iwl9000_transport_state {
    IWL9000_TRANSPORT_EMPTY,
    IWL9000_TRANSPORT_ALLOCATED,
    IWL9000_TRANSPORT_PREPARED,
    IWL9000_TRANSPORT_LOADING,
    IWL9000_TRANSPORT_ALIVE,
    IWL9000_TRANSPORT_FAILED,
};

/** @brief Worker-owned Intel 9000 PCIe transport and retained DMA leases.
 * Task entry points run under exclusive initialization admission before module
 * publication, then are serialized by one owner-pinned service worker. Initial
 * hardware startup must not depend on work admission for a COMING module.
 * IRQ capture and cancellation are the only concurrent entry points.
 * irq_lock protects CSR mask/cause acknowledgement, never sleeps and never
 * spans a callback. DMA buffer pointers stay private to this transport.
 */
struct iwl9000_transport {
    const struct iwl9000_bus_ops *ops;
    void *context;
    enum iwl9000_transport_state state;
    enum iwl9000_image_type image_type;
    struct kernel_spinlock irq_lock;
    uint32_t interrupt_mask, pending_interrupts;
    int fatal_error;
    bool cancelled, dma_started, alive_received, commands_ready, dword_bytecounts;
    bool aspm_l1;
    uint32_t hardware_revision, scheduler_base, error_table, umac_error_table;
    uint32_t enabled_queues;
    struct iwl9000_dma upload, rx_free, rx_used, rx_status, keep_warm, scheduler;
    struct iwl9000_dma command_data;
    struct iwl9000_dma tx_data[IWL9000_TX_DATA_QUEUES];
    struct iwl9000_dma paging[IWL9000_PAGING_BLOCKS];
    uint32_t paging_bytes;
    uint8_t paging_blocks, paging_last_pages;
    bool paging_for_boot, paging_published;
    struct iwl9000_dma tx_descriptors[IWL9000_TX_QUEUES];
    struct kernel_spinlock tx_lock;
    uint16_t tx_producer[IWL9000_TX_DATA_QUEUES], tx_consumer[IWL9000_TX_DATA_QUEUES];
    uint16_t tx_queued[IWL9000_TX_DATA_QUEUES];
    uint8_t tx_busy[IWL9000_TX_DATA_QUEUES][IWL9000_TX_COUNT];
    uint8_t tx_queue_station[IWL9000_TX_QUEUES];
    uint32_t tx_failed;
    /* Worker-published acknowledged rate_n_flags for management/group MPDUs.
     * Zero delegates rate selection to the existing firmware table. */
    uint32_t tx_basic_rate;
    struct iwl9000_dma rx_pool[IWL9000_RX_POOLS];
    /* Per-buffer aliases borrow the retained pool leases and are never freed. */
    struct iwl9000_dma rx_buffers[IWL9000_RX_POSTED];
    uint8_t rx_ownership[IWL9000_RX_POSTED];
    uint16_t rx_next, rx_write, rx_published;
    uint8_t command_queue, command_next;
    struct {
        uint8_t opcode, group, index;
        bool active, done;
        void *response;
        uint32_t capacity, length;
        int error;
    } command;
    iwl9000_notification_fn notification;
    void *notification_context;
    /* Exclusive worker scratch for calibration commands and NVM responses.
     * Notification consumers never use this storage or issue nested commands. */
    uint8_t control_scratch[IWL9000_COMMAND_MAX];
    /* Worker-owned upload position for this image. CPU IDs start at one,
     * section and byte offsets at zero. Only timeouts sample live CSRs. */
    struct {
        uint32_t cpu, section, offset, length, completed;
        uint32_t csr, fh, gp, reset;
        bool timeout;
    } boot_trace;
    /* Retain section geometry, PHY fields and receive-header metadata for
     * initialization failure diagnostics before device storage is retired. */
    struct {
        uint32_t section_sizes[IWL9000_NVM_SECTIONS], response_size;
        uint32_t version, radio, sku, phy_config, address_count;
        uint16_t section, offset;
        uint16_t response_offset, response_length, response_type, response_status;
        bool response_valid, parsing;
    } nvm_trace;
    struct {
        uint32_t size;
        uint8_t opcode, group, queue, index;
        bool valid;
    } last_rx;
    /* Last ADD_STA request and status, retained for production firmware
     * diagnostics after a station or scan setup failure. */
    struct {
        uint32_t mac_id_n_color, tfd_queue_msk, raw_status;
        uint32_t status_mask, expected_status;
        uint8_t opcode, group, version, station_version, queue;
        uint8_t sta_id, station_type;
        bool valid;
    } station_trace;
};

/** @brief Allocate an empty, unpublished transport with PCI mastering disabled.
 * @param transport Required zero-initialized worker-owned storage.
 * @param ops Required immutable platform table, retained until release.
 * @param context Stable platform context, retained until release.
 * @return Zero or EINVAL/EBUSY/ENOMEM/ERANGE/platform errno. Failure unwinds
 * every allocation before any DMA programming or bus-master enable.
 */
int iwl9000_transport_allocate(struct iwl9000_transport *transport,
                               const struct iwl9000_bus_ops *ops, void *context);

/** @brief Obtain device ownership, reset and stabilize a mapped CNVi controller.
 * @param transport Allocated, serialized transport in PCI D0 with MSI installed.
 * @param aspm_l1 PCIe link's saved ASPM L1 enable bit.
 * @return Zero or a bounded hardware/cancellation errno. Failure retains all
 * leases for STOP/retry. Does not enable DMA or publish a network interface.
 * Resets upload and receive-header diagnostics before hardware preparation.
 */
int iwl9000_transport_prepare(struct iwl9000_transport *transport, bool aspm_l1);

/** @brief Program DMA rings, upload one parsed image and await checked ALIVE.
 * @param transport Prepared exclusive transport.
 * @param firmware Immutable parsed file retained through boot and recovery.
 * @param image INIT or runtime image selector.
 * @return Zero only after a valid successful API-46 ALIVE, otherwise negative
 * errno. Failure requires STOP before buffers, PCI or MMIO may be released.
 * Upload and ALIVE waits report separate stages. A timeout retains the last
 * chunk geometry and available CSR state for diagnosis before STOP.
 * ALIVE alone does not complete NVM, calibration, paging or station setup.
 */
int iwl9000_transport_boot(struct iwl9000_transport *transport,
                           const struct iwl9000_firmware *firmware,
                           enum iwl9000_image_type image);

/** @brief Capture and W1C-acknowledge causes before interrupt EOI. Acknowledge
 * only flow-handler groups represented in the sampled CSR interrupt causes.
 * @param transport Live mapped transport retained by the IRQ lease.
 * @return True when a cause or device removal was observed. IRQ/task safe,
 * allocation-free and callback-free. Leaves device interrupts masked for the
 * serialized service worker, which later calls interrupt_arm.
 */
bool iwl9000_transport_interrupt(struct iwl9000_transport *transport);

/** @brief Re-enable retained causes after a worker drain, serialized with ISR.
 * @param transport Live transport. IRQ admission must already be installed.
 * Fatal error, cancellation and an allocated/stopped transport stay masked.
 */
void iwl9000_transport_interrupt_arm(struct iwl9000_transport *transport);

/** @brief Consume complete MQ RX buffers with validated IDs, lengths and bounds.
 * @param transport Live exclusive transport with DMA rings programmed.
 * @param budget Maximum completed receive buffers, not individual packets.
 * @return Buffers consumed or negative hardware/protocol/callback errno.
 * Callbacks borrow immutable payloads until return, must not wait or reenter
 * transport operations, and copy any data they retain. No lock spans them.
 */
int iwl9000_transport_receive(struct iwl9000_transport *transport, uint32_t budget);

/** @brief Enable the command scheduler after a checked ALIVE notification.
 * @param transport Exclusive ALIVE transport with mastering enabled.
 * @param firmware Parsed metadata selecting DQA and scheduler byte-count units.
 * @return Zero or a bounded NIC-access errno. Prepares commands, then the
 * caller performs NVM, PHY calibration and runtime paging setup.
 */
int iwl9000_transport_start_commands(struct iwl9000_transport *transport,
                                    const struct iwl9000_firmware *firmware);

/** @brief Enable one empty non-aggregated runtime TX queue for a station.
 * @param transport Exclusive command-ready runtime transport.
 * @param firmware Retained metadata selecting DQA or direct scheduler setup.
 * @param queue Allocated scheduler queue, distinct from the command queue.
 * @param fifo Firmware FIFO index below eight.
 * @param station Firmware station index below sixteen.
 * @param tid Traffic identifier, zero through eight for management traffic.
 * @return Zero, EALREADY for an enabled queue, a validation errno or a hardware
 * errno. A malformed DQA acknowledgement fails the transport because firmware
 * may already own the queue. STOP retains all DMA and clears queue admission.
 */
int iwl9000_transport_enable_queue(struct iwl9000_transport *transport,
                                    const struct iwl9000_firmware *firmware,
                                    uint8_t queue, uint8_t fifo, uint8_t station, uint8_t tid);

/** @brief Submit one bounded raw management or non-QoS 802.11 data frame.
 * @param transport Exclusive live runtime transport with its TX queue enabled.
 * @param queue Static client queue 0–3 for legacy firmware or 5–8 for DQA.
 * @param frame Borrowed complete 802.11 frame, copied before return. Management
 * and group-addressed frames use the acknowledged basic-rate override when
 * configured. Unicast data uses all sixteen entries of the retry table.
 * @param length Frame bytes excluding hardware FCS.
 * @return Zero after publishing one TFD, or validation, queue-full, state,
 * hardware or errno failure. Uses retained coherent TX slots and never waits.
 * EAGAIN leaves the frame unqueued and allows a later retry. Zero transfers a
 * copied frame to firmware. Protected frames require the CCMP entry point.
 */
int iwl9000_transport_transmit(struct iwl9000_transport *transport, uint8_t queue,
                               const void *frame, uint16_t length);

/** @brief Queue one CCMP MPDU with an existing IV for hardware CCM encryption.
 * @param transport Live runtime transport. @param queue Enabled AP queue.
 * @param frame Borrowed protected three-address MPDU, including its eight-byte IV.
 * @param length MPDU bytes excluding the firmware-generated MIC and FCS.
 * @param key Required sixteen-byte CCMP key, copied to retained DMA until TX completion.
 * @return Zero or validation/transport errno, or EAGAIN without DMA mutation.
 * Scheduler byte counts include the generated eight-byte MIC. The caller
 * allocates a fresh PN before each admitted frame and never reuses consumed PNs.
 */
int iwl9000_transport_transmit_ccmp(struct iwl9000_transport *transport, uint8_t queue,
                                    const void *frame, uint16_t length, const uint8_t key[16]);

/** @brief Validate API-46 response identity and retire its contiguous SCD SSN range.
 * @param transport Exclusive runtime transport. @param notification Borrowed MQ event.
 * @return One for a consumed TX response, zero for another notification, or a
 * negative protocol errno. Every retired coherent slot is cleared before reuse.
 */
int iwl9000_transport_tx_complete(struct iwl9000_transport *transport,
                                  const struct iwl9000_notification *notification);

/** @brief Publish the current image's retained CSS and paging DMA layout.
 * @param transport Command-ready ALIVE transport after boot prepared paging.
 * @return Zero for a checked paging command or an unpaged image, EALREADY
 * for duplicate publication, or a transport errno. Boot allocates and fills
 * pages before mastering starts. Every page remains leased through STOP,
 * including firmware rejection, timeout and cancellation.
 */
int iwl9000_transport_start_paging(struct iwl9000_transport *transport);

/** @brief Send one serialized firmware command and await its exact completion.
 * @param transport Command-ready transport owned by one service worker.
 * @param opcode Firmware opcode. @param group Command group, zero for legacy.
 * @param version Negotiated wide-command version, zero for legacy.
 * @param data Borrowed input, nullable only for zero length.
 * @param size Payload bytes, at most IWL9000_COMMAND_MAX.
 * @param response Optional copied reply payload, nullable at zero capacity.
 * @param capacity Writable reply bytes, zero discards reply data.
 * @param out_size Optional actual payload length, zeroed before submission.
 * @return Zero or validation, firmware, EMSGSIZE, cancellation, protocol or
 * one-second timeout errno. Timed-out DMA and the command buffer remain owned
 * until STOP, and further commands fail. A matching firmware rejection leaves
 * the command ring usable. Calls no consumer with a spinlock held.
 */
int iwl9000_transport_command(struct iwl9000_transport *transport,
                              uint8_t opcode, uint8_t group, uint8_t version,
                              const void *data, uint32_t size, void *response,
                              uint32_t capacity, uint32_t *out_size);

/** @brief Close worker waits and IRQ rearming without releasing any resource.
 * @param transport Stable retained transport. IRQ/task safe, allocation-free.
 * The caller stops IRQ producers and synchronizes its worker before release.
 */
void iwl9000_transport_cancel(struct iwl9000_transport *transport);

/** @brief Quiesce DMA, confirm master-disabled, reset and close PCI mastering.
 * @param transport Exclusive mapped transport after external producers stop.
 * @return Zero only when DMA is proven stopped, otherwise negative errno and
 * all leases stay owned for retry. Ignores cancellation during STOP waits.
 * STOP preserves allocations and immutable firmware for a later prepare.
 */
int iwl9000_transport_stop(struct iwl9000_transport *transport);

/** @brief Free transport allocations after STOP and external synchronization.
 * @param transport Exclusive retained storage, nullable.
 * @return Zero or EBUSY while DMA may still reference an allocation.
 * On success clears handles and permits repeated release.
 */
int iwl9000_transport_release(struct iwl9000_transport *transport);

#endif
