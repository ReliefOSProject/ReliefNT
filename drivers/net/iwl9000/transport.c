/* SPDX-License-Identifier: ISC AND BSD-3-Clause */
/* Intel 9000 programming sequence adapted from OpenBSD iwm, using its BSD
 * license option. Copyright and license notices are in LICENSE.iwm and must
 * accompany source and binary redistributions of this implementation.
 */
#include "transport_internal.h"

/** @brief Poll an always-on CSR with a fixed deadline and bounded short spins.
 * @param t Exclusive transport. @param reg CSR byte offset.
 * @param mask Compared bits. @param value Expected masked value.
 * @param timeout Maximum microseconds. @param cancellable Honor shutdown/fatal state.
 * @return Zero or ENODEV/ETIMEDOUT/cancellation/platform wait errno.
 */
static int poll_csr(struct iwl9000_transport *t, uint32_t reg, uint32_t mask,
                     uint32_t value, uint32_t timeout, bool cancellable)
{
    uint64_t start = t->ops->now_us(t->context);
    for (unsigned spins = 0;; ++spins) {
        uint32_t current = iwl9000_read(t, reg);
        if (current == UINT32_MAX) return -ENODEV;
        if (cancellable) {
            int rc = iwl9000_transport_error(t);
            if (rc) return rc;
        }
        if ((current & mask) == value) return 0;
        if (t->ops->now_us(t->context) - start >= timeout) return -ETIMEDOUT;
        int rc = t->ops->wait_us(t->context, spins < 10 ? 10 : 1000);
        if (rc) return rc;
    }
}

/** @copydoc iwl9000_transport_error */
int iwl9000_transport_error(struct iwl9000_transport *t)
{
    int rc = __atomic_load_n(&t->fatal_error, __ATOMIC_ACQUIRE);
    if (rc) return rc;
    return __atomic_load_n(&t->cancelled, __ATOMIC_ACQUIRE) ? -ECANCELED : 0;
}

/** @copydoc iwl9000_transport_fail */
int iwl9000_transport_fail(struct iwl9000_transport *t, int error)
{
    int expected = 0;
    __atomic_compare_exchange_n(&t->fatal_error, &expected, error, false,
                                 __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    t->state = IWL9000_TRANSPORT_FAILED;
    return error;
}

/** @copydoc iwl9000_dma_allocate */
int iwl9000_dma_allocate(struct iwl9000_transport *t, struct iwl9000_dma *dma, uint32_t size)
{
    uint8_t *data = NULL;
    uint64_t address = 0;
    int rc = t->ops->dma_alloc(t->context, size, IWL9000_DMA_MASK, &data, &address);
    if (rc) return rc;
    if (!data) return -ENOMEM;
    if ((address & (IWL9000_PAGE_SIZE - 1)) ||
        ((uintptr_t)data & (IWL9000_PAGE_SIZE - 1)) ||
        address > IWL9000_DMA_MASK || size - 1 > IWL9000_DMA_MASK - address) {
        t->ops->dma_free(t->context, data, address, size);
        return -ERANGE;
    }
    __builtin_memset(data, 0, size);
    *dma = (struct iwl9000_dma){data, address, size};
    return 0;
}

/** @copydoc iwl9000_dma_release */
void iwl9000_dma_release(struct iwl9000_transport *t, struct iwl9000_dma *dma)
{
    if (dma->data) t->ops->dma_free(t->context, dma->data, dma->address, dma->size);
    *dma = (struct iwl9000_dma){0};
}

/** @copydoc iwl9000_transport_release */
int iwl9000_transport_release(struct iwl9000_transport *t)
{
    if (!t || !t->ops) return 0;
    if (t->dma_started) return -EBUSY;
    for (unsigned i = 0; i < IWL9000_RX_POOLS; ++i) iwl9000_dma_release(t, &t->rx_pool[i]);
    for (unsigned i = 0; i < IWL9000_TX_QUEUES; ++i) iwl9000_dma_release(t, &t->tx_descriptors[i]);
    for (unsigned i = 0; i < IWL9000_PAGING_BLOCKS; ++i) iwl9000_dma_release(t, &t->paging[i]);
    iwl9000_dma_release(t, &t->scheduler);
    iwl9000_dma_release(t, &t->command_data);
    for (unsigned i = 0; i < IWL9000_TX_DATA_QUEUES; ++i)
        iwl9000_dma_release(t, &t->tx_data[i]);
    iwl9000_dma_release(t, &t->keep_warm);
    iwl9000_dma_release(t, &t->rx_status);
    iwl9000_dma_release(t, &t->rx_used);
    iwl9000_dma_release(t, &t->rx_free);
    iwl9000_dma_release(t, &t->upload);
    __builtin_memset(t, 0, sizeof(*t));
    return 0;
}

/** @copydoc iwl9000_transport_allocate */
int iwl9000_transport_allocate(struct iwl9000_transport *t,
                               const struct iwl9000_bus_ops *ops, void *context)
{
    if (!t || !ops || !ops->read32 || !ops->write32 || !ops->write8 || !ops->now_us ||
        !ops->wait_us || !ops->busmaster || !ops->dma_alloc || !ops->dma_free)
        return -EINVAL;
    if (t->ops || t->state != IWL9000_TRANSPORT_EMPTY) return -EBUSY;
    t->ops = ops;
    t->context = context;
    t->state = IWL9000_TRANSPORT_ALLOCATED;
    kernel_spin_init(&t->irq_lock);
    kernel_spin_init(&t->tx_lock);
    int rc = iwl9000_dma_allocate(t, &t->upload, IWL9000_UPLOAD_SIZE);
    if (!rc) rc = iwl9000_dma_allocate(t, &t->rx_free, IWL9000_PAGE_SIZE);
    if (!rc) rc = iwl9000_dma_allocate(t, &t->rx_used, IWL9000_PAGE_SIZE);
    if (!rc) rc = iwl9000_dma_allocate(t, &t->rx_status, IWL9000_PAGE_SIZE);
    if (!rc) rc = iwl9000_dma_allocate(t, &t->keep_warm, IWL9000_PAGE_SIZE);
    if (!rc) rc = iwl9000_dma_allocate(t, &t->command_data, IWL9000_PAGE_SIZE);
    if (!rc) rc = iwl9000_dma_allocate(t, &t->scheduler,
                                IWL9000_TX_QUEUES * sizeof(struct iwm_agn_scd_bc_tbl));
    for (unsigned i = 0; !rc && i < IWL9000_TX_DATA_QUEUES; ++i)
        rc = iwl9000_dma_allocate(t, &t->tx_data[i], IWL9000_TX_COUNT * IWL9000_TX_SLOT_SIZE);
    for (unsigned i = 0; !rc && i < IWL9000_TX_QUEUES; ++i)
        rc = iwl9000_dma_allocate(t, &t->tx_descriptors[i], IWL9000_TX_COUNT * sizeof(struct iwm_tfd));
    for (unsigned pool = 0; !rc && pool < IWL9000_RX_POOLS; ++pool) {
        unsigned first = pool * IWL9000_RX_POOL_PAGES;
        unsigned pages = IWL9000_RX_POSTED - first;
        if (pages > IWL9000_RX_POOL_PAGES) pages = IWL9000_RX_POOL_PAGES;
        rc = iwl9000_dma_allocate(t, &t->rx_pool[pool], pages * IWL9000_PAGE_SIZE);
        if (rc) break;
        for (unsigned page = 0; page < pages; ++page) {
            uint32_t offset = page * IWL9000_PAGE_SIZE;
            t->rx_buffers[first + page] = (struct iwl9000_dma){
                t->rx_pool[pool].data + offset, t->rx_pool[pool].address + offset,
                IWL9000_PAGE_SIZE,
            };
        }
    }
    if (rc) (void)iwl9000_transport_release(t);
    return rc;
}

/** @copydoc iwl9000_nic_acquire */
int iwl9000_nic_acquire(struct iwl9000_transport *t)
{
    iwl9000_modify(t, IWM_CSR_GP_CNTRL, 0, IWM_CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ);
    int rc = t->ops->wait_us(t->context, 2);
    if (!rc) rc = poll_csr(t, IWM_CSR_GP_CNTRL,
                            IWM_CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY |
                            IWM_CSR_GP_CNTRL_REG_FLAG_GOING_TO_SLEEP,
                            IWM_CSR_GP_CNTRL_REG_VAL_MAC_ACCESS_EN, 150000, true);
    if (rc) iwl9000_nic_release(t);
    return rc;
}

/** @copydoc iwl9000_nic_release */
void iwl9000_nic_release(struct iwl9000_transport *t)
{
    iwl9000_modify(t, IWM_CSR_GP_CNTRL, IWM_CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ, 0);
}

/** @brief Request host hardware ownership and publish OS_ALIVE on success.
 * @param t Exclusive mapped transport. @return Zero or bounded poll errno.
 */
static int hardware_ready(struct iwl9000_transport *t)
{
    iwl9000_modify(t, IWM_CSR_HW_IF_CONFIG_REG, 0, IWM_CSR_HW_IF_CONFIG_REG_BIT_NIC_READY);
    int rc = poll_csr(t, IWM_CSR_HW_IF_CONFIG_REG, IWM_CSR_HW_IF_CONFIG_REG_BIT_NIC_READY,
                       IWM_CSR_HW_IF_CONFIG_REG_BIT_NIC_READY, 50, true);
    if (!rc) iwl9000_modify(t, IWM_CSR_MBOX_SET_REG, 0, IWM_CSR_MBOX_SET_REG_OS_ALIVE);
    return rc;
}

/** @brief Retry the documented ownership handshake with bounded PREPARE phases.
 * @param t Exclusive mapped transport. @return Zero or ownership/wait errno.
 */
static int hardware_claim(struct iwl9000_transport *t)
{
    int rc = hardware_ready(t);
    if (rc != -ETIMEDOUT) return rc;
    iwl9000_modify(t, IWM_CSR_DBG_LINK_PWR_MGMT_REG, 0, IWM_CSR_RESET_LINK_PWR_MGMT_DISABLED);
    rc = t->ops->wait_us(t->context, 1000);
    for (unsigned retry = 0; !rc && retry < 10; ++retry) {
        iwl9000_modify(t, IWM_CSR_HW_IF_CONFIG_REG, 0, IWM_CSR_HW_IF_CONFIG_REG_PREPARE);
        uint64_t start = t->ops->now_us(t->context);
        do {
            rc = hardware_ready(t);
            if (rc != -ETIMEDOUT) return rc;
            rc = t->ops->wait_us(t->context, 200);
        } while (!rc && t->ops->now_us(t->context) - start < 150000);
        if (!rc) rc = t->ops->wait_us(t->context, 25000);
    }
    return rc ? rc : -ETIMEDOUT;
}

/** @copydoc iwl9000_transport_prepare */
int iwl9000_transport_prepare(struct iwl9000_transport *t, bool aspm_l1)
{
    if (!t || !t->ops) return -EINVAL;
    if (t->state != IWL9000_TRANSPORT_ALLOCATED || t->dma_started) return -EBUSY;
    __atomic_store_n(&t->cancelled, false, __ATOMIC_RELEASE);
    __atomic_store_n(&t->fatal_error, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&t->pending_interrupts, 0, __ATOMIC_RELEASE);
    t->aspm_l1 = aspm_l1;
    t->alive_received = false;
    __builtin_memset(&t->boot_trace, 0, sizeof(t->boot_trace));
    t->last_rx.valid = false;
    t->station_trace.valid = false;
    t->commands_ready = false;
    t->enabled_queues = 0;
    __builtin_memset(t->tx_queue_station, 0, sizeof(t->tx_queue_station));
    t->tx_producer[0] = t->tx_producer[1] = t->tx_producer[2] = t->tx_producer[3] = 0;
    t->tx_consumer[0] = t->tx_consumer[1] = t->tx_consumer[2] = t->tx_consumer[3] = 0;
    t->tx_queued[0] = t->tx_queued[1] = t->tx_queued[2] = t->tx_queued[3] = 0;
    __builtin_memset(t->tx_busy, 0, sizeof(t->tx_busy));
    t->tx_failed = 0;
    t->tx_basic_rate = 0;
    t->paging_for_boot = t->paging_published = false;
    t->command_next = 0;
    __builtin_memset(&t->command, 0, sizeof(t->command));
    t->scheduler_base = t->error_table = t->umac_error_table = 0;
    int rc = hardware_claim(t);
    if (rc) return iwl9000_transport_fail(t, rc);
    uint32_t persistence = iwl9000_prph_read(t, IWM_HPM_DEBUG);
    if (persistence != 0xa5a5a5a0 && (persistence & IWM_HPM_PERSISTENCE_BIT)) {
        if (iwl9000_prph_read(t, IWM_PREG_PRPH_WPROT_9000) & IWM_PREG_WFPM_ACCESS)
            return iwl9000_transport_fail(t, -EACCES);
        iwl9000_prph_write(t, IWM_HPM_DEBUG, persistence & ~IWM_HPM_PERSISTENCE_BIT);
    }
    iwl9000_write(t, IWM_CSR_INT_MASK, 0);
    iwl9000_write(t, IWM_CSR_RESET, IWM_CSR_RESET_REG_FLAG_SW_RESET);
    rc = t->ops->wait_us(t->context, 5000);
    if (rc) return iwl9000_transport_fail(t, rc);
    iwl9000_modify(t, IWM_CSR_GIO_CHICKEN_BITS, 0, IWM_CSR_GIO_CHICKEN_BITS_REG_BIT_L1A_NO_L0S_RX);
    iwl9000_modify(t, IWM_CSR_DBG_HPET_MEM_REG, 0, IWM_CSR_DBG_HPET_MEM_REG_VAL);
    iwl9000_modify(t, IWM_CSR_HW_IF_CONFIG_REG, 0, IWM_CSR_HW_IF_CONFIG_REG_BIT_HAP_WAKE_L1A);
    iwl9000_modify(t, IWM_CSR_GIO_REG, IWM_CSR_GIO_REG_VAL_L0S_ENABLED,
                    aspm_l1 ? IWM_CSR_GIO_REG_VAL_L0S_ENABLED : 0);
    iwl9000_modify(t, IWM_CSR_GP_CNTRL, 0, IWM_CSR_GP_CNTRL_REG_FLAG_INIT_DONE);
    rc = poll_csr(t, IWM_CSR_GP_CNTRL, IWM_CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY,
                   IWM_CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY, 25000, true);
    if (!rc) rc = iwl9000_nic_acquire(t);
    if (rc) return iwl9000_transport_fail(t, rc);
    iwl9000_prph_write(t, IWM_UREG_CHICK, IWM_UREG_CHICK_MSI_ENABLE);
    uint32_t wfpm = iwl9000_prph_read(t, IWM_WFPM_CTRL_REG);
    iwl9000_prph_write(t, IWM_WFPM_CTRL_REG, wfpm | IWM_ENABLE_WFPM);
    uint32_t auxiliary = iwl9000_prph_read(t, IWM_AUX_MISC_REG);
    iwl9000_nic_release(t);
    uint32_t revision = iwl9000_read(t, IWM_CSR_HW_REV);
    t->hardware_revision = (revision & 0xfff0) | ((revision & 3u) << 2);
    if (((auxiliary >> IWM_HW_STEP_LOCATION_BITS) & 0xfu) == 3)
        t->hardware_revision = (t->hardware_revision & ~0xcu) | (IWL9000_SILICON_C_STEP << 2);
    t->state = IWL9000_TRANSPORT_PREPARED;
    return 0;
}

/** @brief Recognize missing PCI hardware before reading further registers.
 * @param cause CSR_INT snapshot. @return True for unplug or invalid bus reads.
 */
static bool device_gone(uint32_t cause)
{
    return cause == UINT32_MAX || (cause & 0xfffffff0u) == 0xa5a5a5a0u;
}

/** @copydoc iwl9000_transport_interrupt */
bool iwl9000_transport_interrupt(struct iwl9000_transport *t)
{
    if (!t || !t->ops) return false;
    uint64_t flags;
    kernel_spin_lock_irqsave(&t->irq_lock, &flags);
    iwl9000_write(t, IWM_CSR_INT_MASK, 0);
    uint32_t cause = iwl9000_read(t, IWM_CSR_INT);
    int error = 0;
    if (device_gone(cause)) {
        error = -ENODEV;
    } else if (cause) {
        /* CSR_INT summarizes FH groups. Echoing a later FH snapshot back to
         * W1C can discard the only completion for an in-flight DMA chunk. */
        uint32_t ack = 0;
        if (cause & IWM_CSR_INT_BIT_FH_TX) ack |= IWM_CSR_FH_INT_TX_MASK;
        if (cause & IWM_CSR_INT_BIT_FH_RX) ack |= IWM_CSR_FH_INT_RX_MASK;
        if (cause & IWM_CSR_INT_BIT_HW_ERR) ack |= IWM_CSR_FH_INT_BIT_ERR;
        iwl9000_write(t, IWM_CSR_INT, cause);
        if (ack) iwl9000_write(t, IWM_CSR_FH_INT_STATUS, ack);
        if (cause & (IWM_CSR_INT_BIT_HW_ERR | IWM_CSR_INT_BIT_SW_ERR)) error = -EIO;
    }
    if (error) {
        int expected = 0;
        __atomic_compare_exchange_n(&t->fatal_error, &expected, error, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
    if (cause && error != -ENODEV)
        __atomic_fetch_or(&t->pending_interrupts, cause, __ATOMIC_RELEASE);
    kernel_spin_unlock_irqrestore(&t->irq_lock, flags);
    return cause != 0;
}

/** @copydoc iwl9000_transport_interrupt_arm */
void iwl9000_transport_interrupt_arm(struct iwl9000_transport *t)
{
    if (!t || !t->ops) return;
    uint64_t flags;
    kernel_spin_lock_irqsave(&t->irq_lock, &flags);
    if (!iwl9000_transport_error(t) && t->dma_started)
        iwl9000_write(t, IWM_CSR_INT_MASK, t->interrupt_mask);
    (void)iwl9000_read(t, IWM_CSR_INT_MASK);
    kernel_spin_unlock_irqrestore(&t->irq_lock, flags);
}

/** @copydoc iwl9000_transport_cancel */
void iwl9000_transport_cancel(struct iwl9000_transport *t)
{
    if (t) __atomic_store_n(&t->cancelled, true, __ATOMIC_RELEASE);
}

/** @copydoc iwl9000_transport_stop */
int iwl9000_transport_stop(struct iwl9000_transport *t)
{
    if (!t || !t->ops) return 0;
    uint64_t flags;
    kernel_spin_lock_irqsave(&t->irq_lock, &flags);
    t->interrupt_mask = 0;
    iwl9000_write(t, IWM_CSR_INT_MASK, 0);
    iwl9000_write(t, IWM_CSR_INT, UINT32_MAX);
    iwl9000_write(t, IWM_CSR_FH_INT_STATUS, UINT32_MAX);
    (void)iwl9000_read(t, IWM_CSR_INT_MASK);
    kernel_spin_unlock_irqrestore(&t->irq_lock, flags);
    if (t->dma_started) {
        iwl9000_modify(t, IWM_CSR_RESET, 0, IWM_CSR_RESET_REG_FLAG_STOP_MASTER);
        int rc = poll_csr(t, IWM_CSR_RESET, IWM_CSR_RESET_REG_FLAG_MASTER_DISABLED,
                           IWM_CSR_RESET_REG_FLAG_MASTER_DISABLED, 100000, false);
        if (rc) return iwl9000_transport_fail(t, rc);
    }
    int rc = t->ops->busmaster(t->context, false);
    if (rc) return iwl9000_transport_fail(t, rc);
    iwl9000_write(t, IWM_CSR_RESET, IWM_CSR_RESET_REG_FLAG_SW_RESET);
    rc = t->ops->wait_us(t->context, 5000);
    if (rc) return iwl9000_transport_fail(t, rc);
    iwl9000_modify(t, IWM_CSR_GP_CNTRL,
                    IWM_CSR_GP_CNTRL_REG_FLAG_INIT_DONE | IWM_CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ, 0);
    t->dma_started = false;
    t->alive_received = false;
    t->commands_ready = false;
    t->tx_basic_rate = 0;
    t->enabled_queues = 0;
    __builtin_memset(t->tx_queue_station, 0, sizeof(t->tx_queue_station));
    t->tx_producer[0] = t->tx_producer[1] = t->tx_producer[2] = t->tx_producer[3] = 0;
    t->tx_consumer[0] = t->tx_consumer[1] = t->tx_consumer[2] = t->tx_consumer[3] = 0;
    t->tx_queued[0] = t->tx_queued[1] = t->tx_queued[2] = t->tx_queued[3] = 0;
    __builtin_memset(t->tx_busy, 0, sizeof(t->tx_busy));
    for (unsigned i = 0; i < IWL9000_TX_DATA_QUEUES; ++i)
        __builtin_memset(t->tx_data[i].data, 0, t->tx_data[i].size);
    t->paging_for_boot = t->paging_published = false;
    __builtin_memset(&t->command, 0, sizeof(t->command));
    __builtin_memset(t->command_data.data, 0, t->command_data.size);
    t->state = IWL9000_TRANSPORT_ALLOCATED;
    return 0;
}

/** @brief Save always-on registers at a boot timeout before STOP masks events.
 * @param t Exclusive loading transport with the MMIO lease still held.
 * Serializes with IRQ acknowledgement and skips cancelled or removed devices.
 */
static void capture_boot_timeout(struct iwl9000_transport *t)
{
    uint64_t flags;
    kernel_spin_lock_irqsave(&t->irq_lock, &flags);
    if (!iwl9000_transport_error(t)) {
        uint32_t cause = iwl9000_read(t, IWM_CSR_INT);
        if (!device_gone(cause)) {
            t->boot_trace.csr = cause;
            t->boot_trace.fh = iwl9000_read(t, IWM_CSR_FH_INT_STATUS);
            t->boot_trace.gp = iwl9000_read(t, IWM_CSR_GP_CNTRL);
            t->boot_trace.reset = iwl9000_read(t, IWM_CSR_RESET);
            t->boot_trace.timeout = true;
        }
    }
    kernel_spin_unlock_irqrestore(&t->irq_lock, flags);
}

/** @copydoc iwl9000_transport_boot */
int iwl9000_transport_boot(struct iwl9000_transport *t,
                           const struct iwl9000_firmware *firmware,
                           enum iwl9000_image_type image)
{
    if (!t || !t->ops || !firmware || (unsigned)image >= IWL9000_IMAGE_COUNT) return -EINVAL;
    if (t->state != IWL9000_TRANSPORT_PREPARED) return -EBUSY;
    if (!firmware->images[image].count ||
        iwl9000_firmware_command_version(firmware, 0, IWM_ALIVE, true, 0) != 3)
        return -EOPNOTSUPP;
    uint32_t phy = firmware->phy_config;
    uint32_t config_mask = IWM_CSR_HW_IF_CONFIG_REG_MSK_MAC_DASH |
        IWM_CSR_HW_IF_CONFIG_REG_MSK_MAC_STEP | IWM_CSR_HW_IF_CONFIG_REG_MSK_PHY_STEP |
        IWM_CSR_HW_IF_CONFIG_REG_MSK_PHY_DASH | IWM_CSR_HW_IF_CONFIG_REG_MSK_PHY_TYPE |
        IWM_CSR_HW_IF_CONFIG_REG_BIT_RADIO_SI | IWM_CSR_HW_IF_CONFIG_REG_BIT_MAC_SI;
    uint32_t config = IWM_CSR_HW_REV_STEP(t->hardware_revision) << IWM_CSR_HW_IF_CONFIG_REG_POS_MAC_STEP |
        IWM_CSR_HW_REV_DASH(t->hardware_revision) << IWM_CSR_HW_IF_CONFIG_REG_POS_MAC_DASH |
        ((phy & IWM_FW_PHY_CFG_RADIO_TYPE) >> IWM_FW_PHY_CFG_RADIO_TYPE_POS) << IWM_CSR_HW_IF_CONFIG_REG_POS_PHY_TYPE |
        ((phy & IWM_FW_PHY_CFG_RADIO_STEP) >> IWM_FW_PHY_CFG_RADIO_STEP_POS) << IWM_CSR_HW_IF_CONFIG_REG_POS_PHY_STEP |
        ((phy & IWM_FW_PHY_CFG_RADIO_DASH) >> IWM_FW_PHY_CFG_RADIO_DASH_POS) << IWM_CSR_HW_IF_CONFIG_REG_POS_PHY_DASH;
    iwl9000_modify(t, IWM_CSR_HW_IF_CONFIG_REG, config_mask, config);
    int rc = iwl9000_paging_prepare(t, firmware, image);
    if (!rc) rc = iwl9000_rings_program(t);
    if (rc) return iwl9000_transport_fail(t, rc);
    t->state = IWL9000_TRANSPORT_LOADING;
    t->image_type = image;
    t->dma_started = true;
    rc = t->ops->busmaster(t->context, true);
    if (rc) return iwl9000_transport_fail(t, rc);
    iwl9000_modify(t, IWM_CSR_MAC_SHADOW_REG_CTRL, 0, 0x800fffff);
    iwl9000_write(t, IWM_CSR_UCODE_DRV_GP1_CLR,
                    IWM_CSR_UCODE_SW_BIT_RFKILL | IWM_CSR_UCODE_DRV_GP1_BIT_CMD_BLOCKED);
    iwl9000_write(t, IWM_CSR_INT, UINT32_MAX);
    t->interrupt_mask = IWM_CSR_INT_BIT_FH_TX;
    iwl9000_transport_interrupt_arm(t);
    iwl9000_write(t, IWM_CSR_UCODE_DRV_GP1_CLR, IWM_CSR_UCODE_SW_BIT_RFKILL);
    iwl9000_write(t, IWM_CSR_UCODE_DRV_GP1_CLR, IWM_CSR_UCODE_SW_BIT_RFKILL);
    iwl9000_trace(t, "firmware-upload", -EINPROGRESS);
    rc = iwl9000_upload_image(t, &firmware->images[image]);
    if (rc == -ETIMEDOUT) capture_boot_timeout(t);
    iwl9000_trace(t, "firmware-upload", rc);
    if (rc) return iwl9000_transport_fail(t, rc);
    iwl9000_trace(t, "firmware-alive", -EINPROGRESS);
    uint64_t start = t->ops->now_us(t->context);
    while (!rc && !t->alive_received) {
        (void)iwl9000_transport_interrupt(t);
        rc = iwl9000_transport_error(t);
        if (!rc) {
            int received = iwl9000_transport_receive(t, 32);
            if (received < 0) rc = received;
        }
        if (rc || t->alive_received) break;
        if (t->ops->now_us(t->context) - start >= 1000000) rc = -ETIMEDOUT;
        if (!rc) {
            iwl9000_transport_interrupt_arm(t);
            rc = t->ops->wait_us(t->context, 1000);
        }
    }
    if (rc == -ETIMEDOUT) capture_boot_timeout(t);
    iwl9000_trace(t, "firmware-alive", rc);
    if (rc) return iwl9000_transport_fail(t, rc);
    t->state = IWL9000_TRANSPORT_ALIVE;
    return 0;
}
