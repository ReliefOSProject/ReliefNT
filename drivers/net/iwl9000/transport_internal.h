/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_IWL9000_TRANSPORT_INTERNAL_H
#define RELIEFNT_IWL9000_TRANSPORT_INTERNAL_H
#include "transport.h"
#include "protocol.h"
#include <linux/errno.h>

/** @brief Emit bounded initialization metadata through the optional platform logger.
 * @param t Exclusive transport with retained platform operations.
 * @param stage Static stage name without firmware, frame or credential contents.
 * @param result -EINPROGRESS on entry, zero on completion or a negative errno.
 * This callback executes outside IRQ and spinlock context and performs no MMIO.
 */
static inline void iwl9000_trace(struct iwl9000_transport *t, const char *stage, int result)
{
    if (t->ops->trace) t->ops->trace(t->context, stage, result);
}

/** @brief Retain one ADD_STA request for failure diagnostics.
 * @param t Exclusive transport retaining the diagnostic record.
 * @param opcode ADD_STA opcode. @param group Command group.
 * @param version Wide command version. @param queue Firmware TX queue.
 * @param command Borrowed checked station payload.
 * The payload is copied field by field and contains no pointers or credentials.
 */
static inline void iwl9000_trace_station_request(struct iwl9000_transport *t,
                                                  uint8_t opcode, uint8_t group,
                                                  uint8_t version, uint8_t queue,
                                                  const struct iwm_add_sta_cmd *command)
{
    t->station_trace.opcode = opcode;
    t->station_trace.group = group;
    t->station_trace.version = version;
    t->station_trace.station_version = version;
    t->station_trace.queue = queue;
    t->station_trace.sta_id = command->sta_id;
    t->station_trace.station_type = command->station_type;
    t->station_trace.mac_id_n_color = command->mac_id_n_color;
    t->station_trace.tfd_queue_msk = command->tfd_queue_msk;
    t->station_trace.raw_status = UINT32_MAX;
    t->station_trace.status_mask = IWM_ADD_STA_STATUS_MASK;
    t->station_trace.expected_status = IWM_ADD_STA_SUCCESS;
    t->station_trace.valid = true;
}

/** @brief Retain the raw ADD_STA firmware status after a checked reply.
 * @param t Exclusive transport with a previously retained station request.
 * @param status Firmware's unmodified 32-bit ADD_STA status word.
 */
static inline void iwl9000_trace_station_status(struct iwl9000_transport *t,
                                                 uint32_t status)
{
    if (t->station_trace.valid) t->station_trace.raw_status = status;
}

/** @brief Read one ordered CSR or HBUS word.
 * @param t Retained mapped transport. @param reg Aligned MMIO byte offset.
 * @return Raw little-endian register value.
 */
static inline uint32_t iwl9000_read(struct iwl9000_transport *t, uint32_t reg)
{
    return t->ops->read32(t->context, reg);
}

/** @brief Write one ordered CSR or HBUS word.
 * @param t Retained mapped transport. @param reg Aligned MMIO byte offset.
 * @param value Register value.
 */
static inline void iwl9000_write(struct iwl9000_transport *t, uint32_t reg, uint32_t value)
{
    t->ops->write32(t->context, reg, value);
}

/** @brief Modify worker-owned bits of an awake or always-on register.
 * @param t Exclusive transport. @param reg Register offset.
 * @param clear Bits to clear. @param set Bits to set after clearing.
 */
static inline void iwl9000_modify(struct iwl9000_transport *t, uint32_t reg,
                                 uint32_t clear, uint32_t set)
{
    iwl9000_write(t, reg, (iwl9000_read(t, reg) & ~clear) | set);
}

/** @brief Read an indirect peripheral word while the worker holds NIC access.
 * @param t Exclusive mapped transport. @param address Peripheral byte address.
 * @return Peripheral word. The caller also uses this for documented unlocked
 * persistence-register accesses before the controller's APM clock is ready.
 */
static inline uint32_t iwl9000_prph_read(struct iwl9000_transport *t, uint32_t address)
{
    iwl9000_write(t, IWM_HBUS_TARG_PRPH_RADDR, (address & 0xfffffu) | (3u << 24));
    return iwl9000_read(t, IWM_HBUS_TARG_PRPH_RDAT);
}

/** @brief Write an indirect peripheral word under exclusive NIC access.
 * @param t Exclusive transport. @param address Peripheral byte address.
 * @param value New peripheral word. Persistence setup permits unlocked access.
 */
static inline void iwl9000_prph_write(struct iwl9000_transport *t, uint32_t address, uint32_t value)
{
    iwl9000_write(t, IWM_HBUS_TARG_PRPH_WADDR, (address & 0xfffffu) | (3u << 24));
    iwl9000_write(t, IWM_HBUS_TARG_PRPH_WDAT, value);
}

/** @brief Obtain worker-only MAC access with a cancellable bounded clock wait.
 * @param t Exclusive transport. @return Zero or hardware/wait/cancellation errno.
 */
int iwl9000_nic_acquire(struct iwl9000_transport *t);
/** @brief Release the worker's MAC access request after all indirect operations.
 * @param t Exclusive transport after a successful nic_acquire.
 */
void iwl9000_nic_release(struct iwl9000_transport *t);
/** @brief Return a retained fatal error or cancellation observed by this worker.
 * @param t Stable transport. @return Zero or negative errno.
 */
int iwl9000_transport_error(struct iwl9000_transport *t);
/** @brief Record the first fatal error and close the worker's state machine.
 * @param t Exclusive transport. @param error Negative cause.
 * @return The supplied negative errno. DMA ownership is retained.
 */
int iwl9000_transport_fail(struct iwl9000_transport *t, int error);
/** @brief Allocate one zeroed coherent lease and check the platform contract.
 * @param t Exclusive transport before DMA starts. @param dma Required empty lease.
 * @param size Exact requested bytes. @return Zero or allocation/range errno.
 */
int iwl9000_dma_allocate(struct iwl9000_transport *t, struct iwl9000_dma *dma, uint32_t size);
/** @brief Retire a coherent lease after the caller has proved DMA stopped.
 * @param t Exclusive stopped transport. @param dma Optional populated lease, cleared.
 */
void iwl9000_dma_release(struct iwl9000_transport *t, struct iwl9000_dma *dma);
/** @brief Allocate and fill checked CSS/data blocks before enabling any DMA.
 * @param t Exclusive prepared transport with mastering disabled.
 * @param firmware Parsed retained metadata. @param image Selected image type.
 * @return Zero or validation/allocation errno. Existing stopped leases may be
 * reused. Failure unwinds newly prepared paging leases, retaining base rings.
 */
int iwl9000_paging_prepare(struct iwl9000_transport *t, const struct iwl9000_firmware *firmware,
                           enum iwl9000_image_type image);
/** @brief Initialize MQ RX and legacy TFD addresses before enabling mastering.
 * @param t Prepared transport with all allocations. @return Zero or NIC-access errno.
 */
int iwl9000_rings_program(struct iwl9000_transport *t);
/** @brief Transfer parsed CPU sections with bounded service-channel waits,
 * restoring normal addressing after reset and enabling RX before CPU release
 * notifications. The caller arms the initial FH_TX-only interrupt mask.
 * @param t Loading exclusive transport. @param image Validated ordered image.
 * @return Zero or transfer/cancellation errno, retaining upload DMA on failure.
 */
int iwl9000_upload_image(struct iwl9000_transport *t, const struct iwl9000_fw_image *image);
/** @brief Match a command completion before forwarding unsolicited events.
 * @param t Exclusive transport. @param notification Checked borrowed packet.
 * @return One if consumed, zero for another queue/unsolicited packet, or a
 * negative protocol errno. Never waits, allocates or changes DMA ownership.
 */
int iwl9000_command_response(struct iwl9000_transport *t,
                             const struct iwl9000_notification *notification);

#endif
