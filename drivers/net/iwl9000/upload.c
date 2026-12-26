/* SPDX-License-Identifier: ISC AND BSD-3-Clause */
/* Adapted from OpenBSD iwm's BSD-licensed upload sequence. See LICENSE.iwm
 * for the copyright, permission, redistribution and warranty notices.
 */
#include "transport_internal.h"

/** @brief Transfer one bounded chunk through the service DMA channel. Retire
 * stale completions and rearm the interrupt before starting DMA under irq_lock.
 * @param t Exclusive loading transport retaining its coherent upload buffer.
 * @param address Destination device address, already checked for overflow.
 * @param bytes Borrowed immutable section bytes. @param size Nonzero chunk size.
 * @return Zero or transfer/NIC/cancellation errno. A failed wait retains the
 * upload buffer until STOP proves that the device can no longer read it.
 */
static int upload_chunk(struct iwl9000_transport *t, uint32_t address,
                          const uint8_t *bytes, uint32_t size)
{
    __builtin_memcpy(t->upload.data, bytes, size);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    int rc = iwl9000_nic_acquire(t);
    if (rc) return rc;
    bool extended = address >= IWM_FW_MEM_EXTENDED_START && address <= IWM_FW_MEM_EXTENDED_END;
    if (extended) {
        uint32_t value = iwl9000_prph_read(t, IWM_LMPM_CHICK);
        iwl9000_prph_write(t, IWM_LMPM_CHICK, value | IWM_LMPM_CHICK_EXTENDED_ADDR_SPACE);
    }
    uint64_t flags;
    kernel_spin_lock_irqsave(&t->irq_lock, &flags);
    rc = iwl9000_transport_error(t);
    if (rc) {
        kernel_spin_unlock_irqrestore(&t->irq_lock, flags);
        iwl9000_nic_release(t);
        return rc;
    }
    __atomic_fetch_and(&t->pending_interrupts, ~IWM_CSR_INT_BIT_FH_TX, __ATOMIC_ACQ_REL);
    iwl9000_write(t, IWM_CSR_INT, IWM_CSR_INT_BIT_FH_TX);
    iwl9000_write(t, IWM_CSR_FH_INT_STATUS, IWM_CSR_FH_INT_TX_MASK);
    iwl9000_write(t, IWM_FH_TCSR_CHNL_TX_CONFIG_REG(IWM_FH_SRVC_CHNL),
                    IWM_FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_PAUSE);
    iwl9000_write(t, IWM_FH_SRVC_CHNL_SRAM_ADDR_REG(IWM_FH_SRVC_CHNL), address);
    iwl9000_write(t, IWM_FH_TFDIB_CTRL0_REG(IWM_FH_SRVC_CHNL), (uint32_t)t->upload.address);
    iwl9000_write(t, IWM_FH_TFDIB_CTRL1_REG(IWM_FH_SRVC_CHNL),
                    (uint32_t)(t->upload.address >> 32) << IWM_FH_MEM_TFDIB_REG1_ADDR_BITSHIFT | size);
    iwl9000_write(t, IWM_FH_TCSR_CHNL_TX_BUF_STS_REG(IWM_FH_SRVC_CHNL),
                    1u << IWM_FH_TCSR_CHNL_TX_BUF_STS_REG_POS_TB_NUM |
                    1u << IWM_FH_TCSR_CHNL_TX_BUF_STS_REG_POS_TB_IDX |
                    IWM_FH_TCSR_CHNL_TX_BUF_STS_REG_VAL_TFDB_VALID);
    iwl9000_write(t, IWM_CSR_INT_MASK, t->interrupt_mask);
    iwl9000_write(t, IWM_FH_TCSR_CHNL_TX_CONFIG_REG(IWM_FH_SRVC_CHNL),
                    IWM_FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_ENABLE |
                    IWM_FH_TCSR_TX_CONFIG_REG_VAL_DMA_CREDIT_DISABLE |
                    IWM_FH_TCSR_TX_CONFIG_REG_VAL_CIRQ_HOST_ENDTFD);
    (void)iwl9000_read(t, IWM_CSR_INT_MASK);
    kernel_spin_unlock_irqrestore(&t->irq_lock, flags);
    iwl9000_nic_release(t);

    uint64_t start = t->ops->now_us(t->context);
    for (;;) {
        (void)iwl9000_transport_interrupt(t);
        rc = iwl9000_transport_error(t);
        if (rc) break;
        uint32_t causes = __atomic_fetch_and(&t->pending_interrupts,
                                              ~IWM_CSR_INT_BIT_FH_TX, __ATOMIC_ACQ_REL);
        if (causes & IWM_CSR_INT_BIT_FH_TX) break;
        if (t->ops->now_us(t->context) - start >= 1000000) {
            rc = -ETIMEDOUT;
            break;
        }
        iwl9000_transport_interrupt_arm(t);
        rc = t->ops->wait_us(t->context, 1000);
        if (rc) break;
    }
    if (extended && !rc) {
        rc = iwl9000_nic_acquire(t);
        if (!rc) {
            uint32_t value = iwl9000_prph_read(t, IWM_LMPM_CHICK);
            iwl9000_prph_write(t, IWM_LMPM_CHICK, value & ~IWM_LMPM_CHICK_EXTENDED_ADDR_SPACE);
            iwl9000_nic_release(t);
        }
    }
    return rc;
}

/** @brief Split one section at DMA-size and extended-address-space boundaries,
 * retaining the attempted byte range and count of completed chunks.
 * @param t Exclusive loading transport. @param section Checked borrowed section.
 * @return Zero or transfer errno. Paging data and separator records never enter.
 */
static int upload_section(struct iwl9000_transport *t, const struct iwl9000_fw_section *section)
{
    if (!section->data || !section->size ||
        (uint64_t)section->address + section->size > UINT64_C(0x100000000))
        return -EBADMSG;
    for (uint32_t offset = 0; offset < section->size;) {
        uint32_t address = section->address + offset;
        uint32_t length = section->size - offset;
        if (length > IWL9000_UPLOAD_SIZE) length = IWL9000_UPLOAD_SIZE;
        if (address < IWM_FW_MEM_EXTENDED_START && length > IWM_FW_MEM_EXTENDED_START - address)
            length = IWM_FW_MEM_EXTENDED_START - address;
        if (address >= IWM_FW_MEM_EXTENDED_START && address <= IWM_FW_MEM_EXTENDED_END &&
            length > IWM_FW_MEM_EXTENDED_END + 1u - address)
            length = IWM_FW_MEM_EXTENDED_END + 1u - address;
        t->boot_trace.offset = offset;
        t->boot_trace.length = length;
        int rc = upload_chunk(t, address, section->data + offset, length);
        if (rc) return rc;
        ++t->boot_trace.completed;
        offset += length;
    }
    return 0;
}

/** @copydoc iwl9000_upload_image */
int iwl9000_upload_image(struct iwl9000_transport *t, const struct iwl9000_fw_image *image)
{
    int rc = iwl9000_nic_acquire(t);
    if (rc) return rc;
    /* A failed extended transfer retains its mapping until STOP proves idle.
     * Restore normal addressing before releasing the next image from reset. */
    uint32_t value = iwl9000_prph_read(t, IWM_LMPM_CHICK);
    if (value & IWM_LMPM_CHICK_EXTENDED_ADDR_SPACE)
        iwl9000_prph_write(t, IWM_LMPM_CHICK, value & ~IWM_LMPM_CHICK_EXTENDED_ADDR_SPACE);
    iwl9000_prph_write(t, IWM_RELEASE_CPU_RESET, IWM_RELEASE_CPU_RESET_BIT);
    iwl9000_nic_release(t);
    for (unsigned cpu = 0; cpu < 2; ++cpu) {
        uint32_t start = image->cpu_start[cpu], count = image->cpu_count[cpu];
        if (count > 16 || start > image->count || count > image->count - start) return -EBADMSG;
        uint32_t status = 0;
        for (uint32_t i = 0; i < count; ++i) {
            t->boot_trace.cpu = cpu + 1;
            t->boot_trace.section = start + i;
            t->boot_trace.offset = t->boot_trace.length = 0;
            rc = upload_section(t, &image->sections[start + i]);
            if (rc) return rc;
            status = (status << 1) | 1u;
            rc = iwl9000_nic_acquire(t);
            if (rc) return rc;
            iwl9000_modify(t, IWM_FH_UCODE_LOAD_STATUS, 0, status << (cpu * 16));
            iwl9000_nic_release(t);
        }
        rc = iwl9000_nic_acquire(t);
        if (rc) return rc;
        /* Each CPU may signal immediately when its completion word lands. */
        uint64_t flags;
        kernel_spin_lock_irqsave(&t->irq_lock, &flags);
        rc = iwl9000_transport_error(t);
        if (!rc) {
            t->interrupt_mask = IWM_CSR_INI_SET_MASK;
            iwl9000_write(t, IWM_CSR_INT_MASK, t->interrupt_mask);
            iwl9000_write(t, IWM_FH_UCODE_LOAD_STATUS, cpu ? UINT32_MAX : 0xffffu);
        }
        kernel_spin_unlock_irqrestore(&t->irq_lock, flags);
        iwl9000_nic_release(t);
        if (rc) return rc;
    }
    return 0;
}
