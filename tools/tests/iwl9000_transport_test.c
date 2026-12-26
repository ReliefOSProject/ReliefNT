/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../drivers/net/iwl9000/transport_internal.h"
#include "../../drivers/net/iwl9000/nvm.h"
#include "../../drivers/net/iwl9000/calibration.h"
#include "../../drivers/net/iwl9000/radio.h"
#include "../../drivers/net/iwl9000/data.h"
#include "../../drivers/net/iwl9000/context.h"
#include "../../drivers/net/iwl9000/mlme.h"
#include "../../drivers/net/iwl9000/station.h"
#include "../../drivers/net/iwl9000/security.h"
#include "../../drivers/net/iwl9000/cmac.h"
#include "../../drivers/net/iwl9000/auth.h"
#include <reliefnt/random.h>

/** @brief Deterministic entropy readiness for SA Query lifecycle checks. */
static bool pmf_entropy_ready = true;

/** @copydoc kernel_random_ready */
bool kernel_random_ready(void)
{
    return pmf_entropy_ready;
}

/** @copydoc kernel_random_fill */
int kernel_random_fill(void *buffer, size_t length)
{
    static uint8_t next = 1;
    memset(buffer, next++, length);
    return 0;
}

/** @brief Verify RFC 4493 CMAC vectors, including every two-segment partition. */
static void test_cmac(void)
{
    const uint8_t key[16] = {
        0x2b,0x7e,0x15,0x16,0x28,0xae,0xd2,0xa6,0xab,0xf7,0x15,0x88,0x09,0xcf,0x4f,0x3c,
    };
    const uint8_t message[64] = {
        0x6b,0xc1,0xbe,0xe2,0x2e,0x40,0x9f,0x96,0xe9,0x3d,0x7e,0x11,0x73,0x93,0x17,0x2a,
        0xae,0x2d,0x8a,0x57,0x1e,0x03,0xac,0x9c,0x9e,0xb7,0x6f,0xac,0x45,0xaf,0x8e,0x51,
        0x30,0xc8,0x1c,0x46,0xa3,0x5c,0xe4,0x11,0xe5,0xfb,0xc1,0x19,0x1a,0x0a,0x52,0xef,
        0xf6,0x9f,0x24,0x45,0xdf,0x4f,0x9b,0x17,0xad,0x2b,0x41,0x7b,0xe6,0x6c,0x37,0x10,
    };
    const unsigned lengths[] = {0,16,40,64};
    const uint8_t expected[4][16] = {
        {0xbb,0x1d,0x69,0x29,0xe9,0x59,0x37,0x28,0x7f,0xa3,0x7d,0x12,0x9b,0x75,0x67,0x46},
        {0x07,0x0a,0x16,0xb4,0x6b,0x4d,0x41,0x44,0xf7,0x9b,0xdd,0x9d,0xd0,0x4a,0x28,0x7c},
        {0xdf,0xa6,0x67,0x47,0xde,0x9a,0xe6,0x30,0x30,0xca,0x32,0x61,0x14,0x97,0xc8,0x27},
        {0x51,0xf0,0xbe,0xbf,0x7e,0x3b,0x9d,0x92,0xfc,0x49,0x74,0x17,0x79,0x36,0x3c,0xfe},
    };
    for (unsigned vector = 0; vector < 4; ++vector) {
        for (unsigned split = 0; split <= lengths[vector]; ++split) {
            const struct iwl9000_cmac_segment segments[] = {
                {message, split}, {NULL, 0}, {message + split, lengths[vector] - split},
            };
            uint8_t output[16];
            assert(!iwl9000_aes_cmac(key, segments, 3, output));
            assert(!memcmp(output, expected[vector], sizeof(output)));
        }
    }
    uint8_t output[16];
    assert(!iwl9000_aes_cmac(key, NULL, 0, output));
    assert(!memcmp(output, expected[0], sizeof(output)));
    assert(iwl9000_aes_cmac(NULL, NULL, 0, output) == -EINVAL);
    const struct iwl9000_cmac_segment invalid = {NULL, 1};
    assert(iwl9000_aes_cmac(key, &invalid, 1, output) == -EINVAL);
}

struct allocation { uint8_t *data; uint64_t address; uint32_t size; };
struct peripheral { uint32_t address, value; };

/** @brief Deterministic cache-coherent PCI fixture, never attached to hardware. */
struct fixture {
    struct iwl9000_transport transport;
    struct allocation allocations[600];
    struct peripheral peripheral[128];
    uint32_t registers[0x2000 / 4], peripheral_count, read_address, write_address;
    unsigned allocated, freed, fail_allocation, allocation_calls, lock_depth;
    unsigned chunks, notifications, fail_chunk, no_chunk, late_chunk, alive_variant;
    unsigned commands, reply_variant, reply_buffer;
    uint32_t request_size, reply_size;
    uint8_t request[IWL9000_PAGE_SIZE], reply[IWL9000_PAGE_SIZE - 8];
    void (*make_reply)(struct fixture *);
    void (*idle_events)(struct fixture *);
    uint64_t clock, next_dma, cancel_at;
    bool master, ownership_blocked, clock_blocked, protected_persistence, stop_stuck;
    bool dma_pending, alive_pending, deliver_alive, removed, asynchronous_irq;
    bool command_pending, suppress_reply;
    uint32_t dma_address, dma_length;
    const struct iwl9000_fw_image *expected_image;
    struct { const char *stage; int result; } traces[512];
    unsigned trace_count;
};

static struct fixture fixture;
static uint8_t section_bytes[0x40020];
static unsigned held_locks;

/** @copydoc kernel_spin_init */
void kernel_spin_init(struct kernel_spinlock *lock)
{
    lock->state = 0;
}

/** @copydoc kernel_spin_lock_irqsave */
void kernel_spin_lock_irqsave(struct kernel_spinlock *lock, uint64_t *flags)
{
    assert(!lock->state);
    lock->state = 1;
    *flags = 0;
    ++held_locks;
}

/** @copydoc kernel_spin_unlock_irqrestore */
void kernel_spin_unlock_irqrestore(struct kernel_spinlock *lock, uint64_t flags)
{
    (void)flags;
    assert(lock->state && held_locks);
    lock->state = 0;
    --held_locks;
}

/** @brief Resolve a sparse indirect peripheral register in the PCI fixture.
 * @param f Test device. @param address Device peripheral address.
 * @return Stable writable fake register, allocating a bounded slot if absent.
 */
static uint32_t *peripheral(struct fixture *f, uint32_t address)
{
    address &= 0xfffffu;
    for (unsigned i = 0; i < f->peripheral_count; ++i)
        if (f->peripheral[i].address == address) return &f->peripheral[i].value;
    assert(f->peripheral_count < 128);
    struct peripheral *item = &f->peripheral[f->peripheral_count++];
    item->address = address;
    return &item->value;
}

/** @brief Combine independent CSR causes with the live flow-handler summary.
 * @param f Test device. @return Pending causes prior to application of the mask.
 */
static uint32_t interrupt_causes(const struct fixture *f)
{
    uint32_t cause = f->registers[IWM_CSR_INT / 4];
    uint32_t flow = f->registers[IWM_CSR_FH_INT_STATUS / 4];
    if (flow & IWM_CSR_FH_INT_TX_MASK) cause |= IWM_CSR_INT_BIT_FH_TX;
    if (flow & IWM_CSR_FH_INT_RX_MASK) cause |= IWM_CSR_INT_BIT_FH_RX;
    if (flow & IWM_CSR_FH_INT_BIT_ERR) cause |= IWM_CSR_INT_BIT_HW_ERR;
    return cause;
}

/** @brief Read one simulated ordered PCI word, optionally completing DMA just
 * after the host has sampled CSR_INT and before it can acknowledge any cause.
 * @param context Fixture. @param offset MMIO address. @return Simulated word.
 */
static uint32_t read32(void *context, uint32_t offset)
{
    struct fixture *f = context;
    assert(!(offset & 3u) && offset < sizeof(f->registers));
    if (f->removed) return UINT32_MAX;
    if (offset == IWM_HBUS_TARG_PRPH_RDAT) return *peripheral(f, f->read_address);
    if (offset == IWM_CSR_INT) {
        uint32_t cause = interrupt_causes(f);
        if (f->dma_pending && f->chunks == f->late_chunk) {
            f->dma_pending = false;
            f->registers[IWM_CSR_FH_INT_STATUS / 4] |= IWM_CSR_FH_INT_BIT_TX_CHNL0;
        }
        return cause;
    }
    uint32_t value = f->registers[offset / 4];
    if (offset == IWM_CSR_GP_CNTRL && !f->clock_blocked)
        value |= IWM_CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY;
    if (offset == IWM_CSR_GP_CNTRL && f->clock_blocked)
        value &= ~IWM_CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY;
    if (offset == IWM_CSR_HW_IF_CONFIG_REG && f->ownership_blocked)
        value &= ~IWM_CSR_HW_IF_CONFIG_REG_BIT_NIC_READY;
    return value;
}

/** @brief Apply simulated W1C, reset and service-DMA effects. Check interrupt
 * admission at CPU release, DMA enable and each CPU's completion marker.
 * @param context Fixture. @param offset Ordered MMIO offset. @param value Word.
 */
static void write32(void *context, uint32_t offset, uint32_t value)
{
    struct fixture *f = context;
    assert(!(offset & 3u) && offset < sizeof(f->registers));
    if (offset == IWM_CSR_INT || offset == IWM_CSR_FH_INT_STATUS) {
        f->registers[offset / 4] &= ~value;
        return;
    }
    if (offset == IWM_CSR_RESET && (value & IWM_CSR_RESET_REG_FLAG_STOP_MASTER) && !f->stop_stuck)
        value |= IWM_CSR_RESET_REG_FLAG_MASTER_DISABLED;
    if (offset == IWM_CSR_RESET && value == IWM_CSR_RESET_REG_FLAG_SW_RESET) {
        f->registers[IWM_FH_UCODE_LOAD_STATUS / 4] = 0;
        f->alive_pending = false;
    }
    f->registers[offset / 4] = value;
    if (offset == IWM_HBUS_TARG_PRPH_RADDR) f->read_address = value;
    if (offset == IWM_HBUS_TARG_PRPH_WADDR) f->write_address = value;
    if (offset == IWM_HBUS_TARG_PRPH_WDAT) *peripheral(f, f->write_address) = value;
    if (offset == IWM_FH_SRVC_CHNL_SRAM_ADDR_REG(IWM_FH_SRVC_CHNL)) f->dma_address = value;
    if (offset == IWM_FH_TFDIB_CTRL1_REG(IWM_FH_SRVC_CHNL)) {
        assert(value >> 28 == f->transport.upload.address >> 32);
        f->dma_length = value & 0x0fffffffu;
    }
    if (offset == IWM_FH_TCSR_CHNL_TX_CONFIG_REG(IWM_FH_SRVC_CHNL) &&
        (value & IWM_FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_ENABLE)) {
        assert(f->master && !f->dma_pending && f->dma_length && f->dma_length <= IWL9000_UPLOAD_SIZE);
        assert(f->registers[IWM_CSR_INT_MASK / 4] & IWM_CSR_INT_BIT_FH_TX);
        assert(!(interrupt_causes(f) & IWM_CSR_INT_BIT_FH_TX));
        bool extended = f->dma_address >= IWM_FW_MEM_EXTENDED_START && f->dma_address <= IWM_FW_MEM_EXTENDED_END;
        assert(!!(*peripheral(f, IWM_LMPM_CHICK) & IWM_LMPM_CHICK_EXTENDED_ADDR_SPACE) == extended);
        if (extended) assert(f->dma_length <= IWM_FW_MEM_EXTENDED_END + 1u - f->dma_address);
        if (f->dma_address < IWM_FW_MEM_EXTENDED_START)
            assert(f->dma_length <= IWM_FW_MEM_EXTENDED_START - f->dma_address);
        if (f->expected_image) {
            uint32_t index = f->transport.boot_trace.section;
            uint32_t offset_bytes = f->transport.boot_trace.offset;
            assert(index < f->expected_image->count);
            const struct iwl9000_fw_section *section = &f->expected_image->sections[index];
            assert(offset_bytes < section->size && f->dma_length <= section->size - offset_bytes);
            assert(f->dma_address == section->address + offset_bytes);
            assert(!memcmp(f->transport.upload.data, section->data + offset_bytes, f->dma_length));
        } else if (f->dma_address >= 0x3fff0 && f->dma_address < 0x3fff0 + sizeof(section_bytes))
            assert(!memcmp(f->transport.upload.data, section_bytes + f->dma_address - 0x3fff0, f->dma_length));
        ++f->chunks;
        f->dma_pending = true;
        if (f->chunks == f->late_chunk)
            f->registers[IWM_CSR_FH_INT_STATUS / 4] |= IWM_CSR_FH_INT_BIT_RX_CHNL0;
    }
    if (offset == IWM_FH_UCODE_LOAD_STATUS && (value == 0xffffu || value == UINT32_MAX)) {
        assert(f->registers[IWM_CSR_INT_MASK / 4] == IWM_CSR_INI_SET_MASK);
        if (value == UINT32_MAX) f->alive_pending = true;
    }
    if (offset == IWM_HBUS_TARG_WRPTR && f->transport.commands_ready &&
        (value >> 8) == f->transport.command_queue) {
        struct iwl9000_transport *t = &f->transport;
        assert(t->command.active && !f->command_pending);
        assert(value == ((uint32_t)t->command_queue << 8 | t->command_next));
        uint8_t index = t->command.index;
        const struct iwm_tfd *descriptors = (const struct iwm_tfd *)t->tx_descriptors[t->command_queue].data;
        const struct iwm_tfd *descriptor = &descriptors[index];
        assert(descriptor->num_tbs == 1);
        uint64_t address = descriptor->tbs[0].lo | (uint64_t)(descriptor->tbs[0].hi_n_len & 15u) << 32;
        assert(address == t->command_data.address);
        f->request_size = descriptor->tbs[0].hi_n_len >> 4;
        assert(f->request_size <= sizeof(f->request));
        memcpy(f->request, t->command_data.data, f->request_size);
        assert(f->request[2] == index && f->request[3] == t->command_queue);
        const struct iwm_agn_scd_bc_tbl *scheduler = (const struct iwm_agn_scd_bc_tbl *)t->scheduler.data;
        uint16_t count = t->dword_bytecounts ? 2 : 8;
        assert(scheduler[t->command_queue].tfd_offset[index] == count);
        if (index < IWM_TFD_QUEUE_SIZE_BC_DUP)
            assert(scheduler[t->command_queue].tfd_offset[IWL9000_TX_COUNT + index] == count);
        ++f->commands;
        f->command_pending = true;
    }
}

/** @brief Check byte-only access to the interrupt coalescing timer.
 * @param context Fixture. @param offset Byte MMIO address. @param value Timer.
 */
static void write8(void *context, uint32_t offset, uint8_t value)
{
    (void)context;
    assert(offset == IWM_CSR_INT_COALESCING && value == IWM_HOST_INT_TIMEOUT_DEF);
}

/** @brief Read deterministic monotonic test time.
 * @param context Fixture. @return Test microseconds.
 */
static uint64_t now_us(void *context)
{
    return ((struct fixture *)context)->clock;
}

/** @brief Fill an out-of-order receive buffer with a simulated ALIVE notification.
 * @param f Fixture owning live coherent RX memory.
 */
static void alive_notification(struct fixture *f)
{
    struct iwm_alive_resp_v3 alive = {
        .status = IWM_ALIVE_STATUS_OK, .scd_base_ptr = 0x80000,
        .error_event_table_ptr = 0x400000, .error_info_addr = 0x400100,
    };
    if (f->alive_variant == 1) alive.status = IWM_ALIVE_STATUS_ERR;
    if (f->alive_variant == 2) alive.scd_base_ptr = UINT32_MAX;
    uint8_t *buffer = f->transport.rx_buffers[6].data;
    uint32_t length = sizeof(alive) + sizeof(struct iwm_cmd_header);
    if (f->alive_variant == 3) --length;
    memcpy(buffer, &length, 4);
    buffer[4] = IWM_ALIVE;
    buffer[7] = 0x80;
    memcpy(buffer + 8, &alive, sizeof(alive));
    ((uint32_t *)f->transport.rx_used.data)[0] = 7;
    __atomic_store_n((uint16_t *)f->transport.rx_status.data, 1, __ATOMIC_RELEASE);
    f->registers[IWM_CSR_INT / 4] |= IWM_CSR_INT_BIT_FH_RX;
}

/** @brief Copy one complete RX buffer into an available device-owned descriptor.
 * @param f Live fixture. @param bytes Encoded packets. @param size Complete byte count.
 */
static void inject_rx(struct fixture *f, const uint8_t *bytes, uint32_t size)
{
    struct iwl9000_transport *t = &f->transport;
    unsigned searched = 0;
    /* The production ownership enum's device-owned value is two. */
    while (t->rx_ownership[f->reply_buffer] != 2) {
        f->reply_buffer = (f->reply_buffer + 1) % IWL9000_RX_POSTED;
        assert(++searched <= IWL9000_RX_POSTED);
    }
    uint32_t id = f->reply_buffer + 1;
    f->reply_buffer = (f->reply_buffer + 1) % IWL9000_RX_POSTED;
    uint8_t *buffer = t->rx_buffers[id - 1].data;
    assert(size <= IWL9000_PAGE_SIZE);
    memcpy(buffer, bytes, size);
    uint16_t end = *(uint16_t *)t->rx_status.data & (IWL9000_RX_COUNT - 1);
    ((uint32_t *)t->rx_used.data)[end] = id;
    __atomic_store_n((uint16_t *)t->rx_status.data, (end + 1) % IWL9000_RX_COUNT, __ATOMIC_RELEASE);
    f->registers[IWM_CSR_INT / 4] |= IWM_CSR_INT_BIT_FH_RX;
}

/** @brief Deliver one command reply through a currently device-owned MQ buffer.
 * @param f Fixture with one pending captured command and a bounded reply.
 */
static void command_notification(struct fixture *f)
{
    uint8_t buffer[IWL9000_PAGE_SIZE] = {0};
    assert(f->reply_size <= sizeof(f->reply));
    uint32_t length = sizeof(struct iwm_cmd_header) + f->reply_size;
    memcpy(buffer, &length, sizeof(length));
    memcpy(buffer + 4, f->request, sizeof(struct iwm_cmd_header));
    if (f->reply_variant == 1) buffer[5] |= IWM_CMD_FAILED_MSK;
    if (f->reply_variant == 2) ++buffer[6];
    if (f->reply_variant == 3) ++buffer[4];
    if (f->reply_variant == 4) ++buffer[5];
    if (f->reply_variant == 5) ++buffer[7];
    memcpy(buffer + 8, f->reply, f->reply_size);
    if (f->reply_variant == 6) {
        assert(length + 4 <= 64);
        memcpy(buffer + 64, buffer, length + 4);
    }
    inject_rx(f, buffer, sizeof(buffer));
}

/** @brief Advance time and deliver asynchronous DMA completions outside locks.
 * A failed transfer signals error and completion together to check priority.
 * @param context Fixture. @param microseconds Requested bounded delay.
 * @return Zero. Cancellation is delivered through the transport's real flag.
 */
static int wait_us(void *context, uint32_t microseconds)
{
    struct fixture *f = context;
    assert(!held_locks);
    f->clock += microseconds;
    if (f->cancel_at && f->clock >= f->cancel_at) iwl9000_transport_cancel(&f->transport);
    if (f->master && f->dma_pending && f->chunks != f->no_chunk) {
        if (f->chunks != f->late_chunk) {
            f->dma_pending = false;
            f->registers[IWM_CSR_FH_INT_STATUS / 4] |= IWM_CSR_FH_INT_BIT_TX_CHNL1;
            if (f->chunks == f->fail_chunk)
                f->registers[IWM_CSR_FH_INT_STATUS / 4] |= IWM_CSR_FH_INT_BIT_ERR;
        }
    }
    if (f->master && f->alive_pending && f->deliver_alive) {
        f->alive_pending = false;
        alive_notification(f);
    }
    if (f->master && f->command_pending && !f->suppress_reply) {
        f->command_pending = false;
        if (f->make_reply) f->make_reply(f);
        command_notification(f);
    }
    if (f->master && f->idle_events) f->idle_events(f);
    if (f->asynchronous_irq && (f->registers[IWM_CSR_INT_MASK / 4] & interrupt_causes(f)))
        (void)iwl9000_transport_interrupt(&f->transport);
    return 0;
}

/** @brief Model verified PCI command readback when changing bus mastering.
 * @param context Fixture. @param enable Desired mastering state. @return Zero.
 */
static int busmaster(void *context, bool enable)
{
    struct fixture *f = context;
    assert(!held_locks);
    f->master = enable;
    if (!enable) {
        f->dma_pending = false;
        f->command_pending = false;
    }
    return 0;
}

/** @brief Allocate one aligned coherent test lease, optionally injecting ENOMEM.
 * @param context Fixture. @param size Exact request. @param mask 36-bit mask.
 * @param data Owned CPU output. @param address Owned bus-address output.
 * @return Zero or ENOMEM at the selected allocation call.
 */
static int dma_alloc(void *context, uint32_t size, uint64_t mask, uint8_t **data, uint64_t *address)
{
    struct fixture *f = context;
    assert(!f->master && !held_locks && mask == IWL9000_DMA_MASK);
    if (++f->allocation_calls == f->fail_allocation) return -ENOMEM;
    assert(f->allocated < 600);
    uint32_t rounded = (size + 4095u) & ~4095u;
    *data = aligned_alloc(4096, rounded);
    assert(*data);
    *address = f->next_dma;
    f->next_dma += rounded;
    f->allocations[f->allocated++] = (struct allocation){*data, *address, size};
    return 0;
}

/** @brief Release exactly one original coherent lease, rejecting DMA-time frees.
 * @param context Fixture. @param data Original CPU address.
 * @param address Original bus address. @param size Original request length.
 */
static void dma_free(void *context, uint8_t *data, uint64_t address, uint32_t size)
{
    struct fixture *f = context;
    assert(!f->master && !held_locks);
    for (unsigned i = 0; i < f->allocated; ++i) {
        struct allocation *allocation = &f->allocations[i];
        if (allocation->data != data) continue;
        assert(allocation->address == address && allocation->size == size);
        free(data);
        allocation->data = NULL;
        ++f->freed;
        return;
    }
    assert(!"unmatched DMA free");
}

/** @brief Retain bounded production stage events without reentering the transport.
 * @param context Exclusive fixture. @param stage Static stage name.
 * @param result Entry, completion or failure result.
 */
static void trace(void *context, const char *stage, int result)
{
    struct fixture *f = context;
    assert(!held_locks && stage && strlen(stage) < 64);
    assert(f->trace_count < sizeof(f->traces) / sizeof(f->traces[0]));
    f->traces[f->trace_count].stage = stage;
    f->traces[f->trace_count++].result = result;
}

static const struct iwl9000_bus_ops operations = {
    .read32 = read32, .write32 = write32, .write8 = write8, .now_us = now_us,
    .wait_us = wait_us, .busmaster = busmaster, .dma_alloc = dma_alloc, .dma_free = dma_free,
    .trace = trace,
};

/** @brief Reset the fixture only after every prior DMA lease has retired. */
static void reset_fixture(void)
{
    assert(fixture.allocated == fixture.freed && !held_locks);
    memset(&fixture, 0, sizeof(fixture));
    fixture.next_dma = UINT64_C(0xb00000000);
    fixture.deliver_alive = true;
    fixture.reply_size = 4;
    memcpy(fixture.reply, "test", 4);
    fixture.asynchronous_irq = true;
    fixture.registers[IWM_CSR_HW_REV / 4] = 0x312;
}

/** @brief Build validated-shape borrowed sections for direct transport testing.
 * @return Firmware metadata with sections crossing both extended boundaries.
 */
static struct iwl9000_firmware test_firmware(void)
{
    for (size_t i = 0; i < sizeof(section_bytes); ++i) section_bytes[i] = (uint8_t)(i * 13u);
    struct iwl9000_firmware firmware = {
        .phy_config = 0x330018, .command_count = 1,
        .commands = {{.opcode = IWM_ALIVE, .notification = 3}},
    };
    struct iwl9000_fw_image *image = &firmware.images[IWL9000_IMAGE_INIT];
    image->sections[0] = (struct iwl9000_fw_section){section_bytes, 0x3fff0, sizeof(section_bytes)};
    image->sections[1] = (struct iwl9000_fw_section){section_bytes, 0xc0080000, 4};
    image->count = 2;
    image->cpu_count[0] = 1;
    image->cpu_start[1] = image->cpu_count[1] = 1;
    image->paging_index = UINT32_MAX;
    return firmware;
}

/** @brief Boot one controller fixture through production allocation and upload.
 * @param firmware Borrowed metadata. @return Boot status for assertions.
 */
static int boot(const struct iwl9000_firmware *firmware)
{
    assert(!iwl9000_transport_allocate(&fixture.transport, &operations, &fixture));
    assert(!iwl9000_transport_prepare(&fixture.transport, true));
    return iwl9000_transport_boot(&fixture.transport, firmware, IWL9000_IMAGE_INIT);
}

/** @brief Deliver a single late FH completion through both IRQ and polling.
 * @param firmware Two-CPU image whose second chunk uses extended addressing.
 */
static void test_late_upload_completion(const struct iwl9000_firmware *firmware)
{
    for (unsigned irq = 0; irq < 2; ++irq) {
        reset_fixture();
        fixture.asynchronous_irq = irq;
        fixture.late_chunk = 2;
        int rc = boot(firmware);
        if (rc) fprintf(stderr, "late upload irq=%u chunks=%u rc=%d\n", irq, fixture.chunks, rc);
        assert(!rc && fixture.chunks == 5 && fixture.transport.alive_received);
        assert(fixture.transport.boot_trace.completed == 5);
        assert(fixture.transport.boot_trace.cpu == 2 && fixture.transport.boot_trace.section == 1);
        assert(!fixture.transport.boot_trace.timeout);
        assert(!fixture.registers[IWM_CSR_FH_INT_STATUS / 4]);
        assert(!iwl9000_transport_stop(&fixture.transport));
        assert(!iwl9000_transport_release(&fixture.transport));
    }
}

/** @brief Separate a missing chunk from a missing ALIVE, then reuse the same
 * transport with stale FH_TX state after a confirmed STOP and hardware reset.
 * @param firmware Two-CPU synthetic image with an extended second chunk.
 */
static void test_boot_timeouts(const struct iwl9000_firmware *firmware)
{
    struct iwl9000_transport *t = &fixture.transport;
    reset_fixture();
    fixture.no_chunk = 2;
    assert(boot(firmware) == -ETIMEDOUT);
    assert(fixture.trace_count == 2 && !strcmp(fixture.traces[1].stage, "firmware-upload"));
    assert(fixture.traces[1].result == -ETIMEDOUT && t->boot_trace.timeout);
    assert(t->boot_trace.completed == 1 && t->boot_trace.cpu == 1 && !t->boot_trace.section);
    assert(t->boot_trace.offset == 16 && t->boot_trace.length == 0x18000);
    assert(t->boot_trace.gp & IWM_CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY);
    assert(t->dma_started && !fixture.freed && !iwl9000_transport_stop(t));
    assert(!iwl9000_transport_prepare(t, true));
    assert(!t->boot_trace.timeout && !t->boot_trace.completed && !t->boot_trace.length);
    fixture.registers[IWM_CSR_FH_INT_STATUS / 4] = IWM_CSR_FH_INT_BIT_TX_CHNL1;
    t->pending_interrupts = IWM_CSR_INT_BIT_FH_TX;
    fixture.deliver_alive = false;
    assert(iwl9000_transport_boot(t, firmware, IWL9000_IMAGE_INIT) == -ETIMEDOUT);
    assert(fixture.trace_count == 6 && !strcmp(fixture.traces[3].stage, "firmware-upload"));
    assert(!fixture.traces[3].result && !strcmp(fixture.traces[5].stage, "firmware-alive"));
    assert(fixture.traces[5].result == -ETIMEDOUT && t->boot_trace.timeout);
    assert(t->boot_trace.completed == 5 && !t->alive_received && !t->rx_next);
    assert(!iwl9000_transport_stop(t));
    fixture.deliver_alive = true;
    assert(!iwl9000_transport_prepare(t, true));
    assert(!iwl9000_transport_boot(t, firmware, IWL9000_IMAGE_INIT));
    assert(!t->boot_trace.timeout && t->boot_trace.completed == 5 && t->alive_received);
    assert(!iwl9000_transport_stop(t));
    assert(!iwl9000_transport_release(t));
}

static void test_packaged_context(const struct iwl9000_firmware *firmware);
static void test_packaged_scans(const struct iwl9000_firmware *firmware);

/** @brief Check optional packaged firmware chunk bytes through the emulated
 * service channel for both images. The fixture supplies the ALIVE response.
 * @param path Raw API-46 firmware file retained until both images are stopped.
 */
static void test_packaged_upload(const char *path)
{
    FILE *stream = fopen(path, "rb");
    assert(stream && !fseek(stream, 0, SEEK_END));
    long size = ftell(stream);
    assert(size > 0 && size <= IWL9000_FIRMWARE_LIMIT && !fseek(stream, 0, SEEK_SET));
    uint8_t *bytes = malloc((size_t)size);
    assert(bytes && fread(bytes, 1, (size_t)size, stream) == (size_t)size);
    assert(!fclose(stream));
    struct iwl9000_firmware firmware;
    assert(!iwl9000_firmware_parse(bytes, (size_t)size, &firmware));
    reset_fixture();
    struct iwl9000_transport *t = &fixture.transport;
    assert(!iwl9000_transport_allocate(t, &operations, &fixture));
    const enum iwl9000_image_type images[] = {IWL9000_IMAGE_INIT, IWL9000_IMAGE_RUNTIME};
    for (unsigned i = 0; i < 2; ++i) {
        assert(!iwl9000_transport_prepare(t, true));
        fixture.expected_image = &firmware.images[images[i]];
        fixture.late_chunk = fixture.chunks + 1;
        assert(!iwl9000_transport_boot(t, &firmware, images[i]));
        assert(t->boot_trace.completed && t->alive_received);
        printf("API-46 fixture image=%u completed=%u\n", images[i], t->boot_trace.completed);
        assert(!iwl9000_transport_stop(t));
    }
    assert(!iwl9000_transport_release(t));
    test_packaged_context(&firmware);
    test_packaged_scans(&firmware);
    free(bytes);
}

/** @brief Check callback borrowing and count notification delivery.
 * @param context Fixture. @param event Checked notification. @return Zero.
 */
static int notification(void *context, const struct iwl9000_notification *event)
{
    struct fixture *f = context;
    assert(!held_locks && event->opcode == 0x77 && event->group == 1 && event->size == 4);
    assert(iwl9000_get_le32(event->data) == 0x12345678);
    ++f->notifications;
    return 0;
}

/** @brief Place one generic packet in an exact completed buffer.
 * @param id One-based valid buffer identity.
 */
static void generic_packet(unsigned id)
{
    uint8_t *bytes = fixture.transport.rx_buffers[id - 1].data;
    uint32_t value = 8;
    memcpy(bytes, &value, 4);
    bytes[4] = 0x77;
    bytes[5] = 1;
    value = 0x12345678;
    memcpy(bytes + 8, &value, 4);
}

/** @brief Exercise real command serialization, wide headers and sequence wrap.
 * @param firmware Borrowed INIT image metadata, copied before capability changes.
 */
static void test_commands(struct iwl9000_firmware firmware)
{
    for (unsigned profile = 0; profile < 2; ++profile) {
        reset_fixture();
        unsigned dqa = IWM_UCODE_TLV_CAPA_DQA_SUPPORT;
        if (profile) {
            firmware.capabilities[dqa / 32] |= 1u << (dqa % 32);
            firmware.flags |= IWM_UCODE_TLV_FLAGS_DW_BC_TABLE;
        }
        assert(!boot(&firmware));
        assert(!iwl9000_transport_start_commands(&fixture.transport, &firmware));
        assert(fixture.transport.command_queue == (profile ? IWM_DQA_CMD_QUEUE : IWM_CMD_QUEUE));
        assert(iwl9000_transport_start_commands(&fixture.transport, &firmware) == -EALREADY);
        uint8_t payload[IWL9000_COMMAND_MAX];
        memset(payload, 0x5a, sizeof(payload));
        for (unsigned i = 0; i < 600; ++i) {
            uint8_t group = i & 1 ? 1 : 0;
            uint8_t version = group ? 2 : 0;
            uint32_t length = i == 599 ? sizeof(payload) : 17;
            uint32_t reply = 0, reply_size = 0;
            assert(!iwl9000_transport_command(&fixture.transport, 0x88, group, version,
                                              payload, length, &reply, sizeof(reply), &reply_size));
            assert(reply_size == 4 && !memcmp(&reply, "test", 4));
            assert(fixture.request[0] == 0x88 && fixture.request[1] == group);
            assert(fixture.request[2] == (uint8_t)i);
            unsigned header = group ? 8 : 4;
            assert(fixture.request_size == length + header);
            assert(!memcmp(fixture.request + header, payload, length));
            if (group) {
                uint16_t encoded;
                memcpy(&encoded, fixture.request + 4, sizeof(encoded));
                assert(encoded == length && !fixture.request[6] && fixture.request[7] == version);
            }
            assert(!fixture.transport.command.active && !fixture.transport.command.response);
            for (unsigned n = 0; n < IWL9000_PAGE_SIZE; ++n)
                assert(!fixture.transport.command_data.data[n]);
        }
        assert(fixture.commands == 600 && fixture.transport.command_next == (uint8_t)600);
        assert(iwl9000_transport_command(&fixture.transport, 0x88, 0, 0, payload,
                                        sizeof(payload) + 1, NULL, 0, NULL) == -EMSGSIZE);
        fixture.reply_variant = 1;
        assert(iwl9000_transport_command(&fixture.transport, 0x88, 0, 0,
                                        NULL, 0, NULL, 0, NULL) == -EIO);
        fixture.reply_variant = 0;
        uint8_t small = 0xa5;
        uint32_t actual = 0;
        assert(iwl9000_transport_command(&fixture.transport, 0x88, 0, 0,
                                        NULL, 0, &small, 1, &actual) == -EMSGSIZE);
        assert(actual == 4 && small == 0xa5);
        assert(!iwl9000_transport_command(&fixture.transport, 0x88, 1, 0,
                                         NULL, 0, NULL, 0, &actual));
        assert(actual == 4 && fixture.transport.state == IWL9000_TRANSPORT_ALIVE);
        assert(!iwl9000_transport_stop(&fixture.transport));
        assert(!iwl9000_transport_release(&fixture.transport));
    }
    for (unsigned variant = 0; variant < 8; ++variant) {
        reset_fixture();
        assert(!boot(&firmware));
        assert(!iwl9000_transport_start_commands(&fixture.transport, &firmware));
        fixture.reply_variant = variant < 5 ? variant + 2 : 0;
        fixture.suppress_reply = variant == 5 || variant == 6;
        if (variant == 6) fixture.cancel_at = fixture.clock + 500;
        if (variant == 7) fixture.asynchronous_irq = false;
        int rc = iwl9000_transport_command(&fixture.transport, 0x88, 0, 0,
                                           NULL, 0, NULL, 0, NULL);
        int expected = variant == 7 ? 0 : variant == 6 ? -ECANCELED :
                       variant == 3 || variant == 5 ? -ETIMEDOUT : -EBADMSG;
        assert(rc == expected);
        assert(fixture.transport.dma_started && !fixture.freed);
        if (rc) {
            assert(fixture.transport.state == IWL9000_TRANSPORT_FAILED);
            assert(iwl9000_transport_command(&fixture.transport, 0x88, 0, 0,
                                            NULL, 0, NULL, 0, NULL) == expected);
        }
        assert(!iwl9000_transport_stop(&fixture.transport));
        assert(!iwl9000_transport_release(&fixture.transport));
    }
}

/** @brief Inject one API-46 non-aggregated TX completion through MQ RX.
 * @param queue Enabled firmware queue. @param index Completed TFD index.
 * @param ssn New contiguous scheduler sequence. @param status Firmware result.
 */
static void inject_tx_completion(uint8_t queue, uint8_t index, uint16_t ssn, uint16_t status)
{
    uint8_t packet[64] = {0};
    uint32_t length = sizeof(struct iwm_cmd_header) + sizeof(struct iwm_tx_resp) + sizeof(uint32_t);
    memcpy(packet, &length, sizeof(length));
    packet[4] = IWM_TX_CMD;
    packet[6] = index;
    packet[7] = queue;
    struct iwm_tx_resp response = {.frame_count = 1};
    response.status.status = status;
    /* Non-aggregated API-46 firmware need not echo the header sequence here. */
    memcpy(packet + 8, &response, sizeof(response));
    uint32_t sequence = ssn;
    memcpy(packet + 8 + sizeof(response), &sequence, sizeof(sequence));
    inject_rx(&fixture, packet, sizeof(packet));
}

/** @brief Verify runtime raw-MPDU TX assembly, fullness and SCD wrap recovery.
 * @param firmware Validated test images copied into INIT and runtime roles.
 */
static void test_transmit(struct iwl9000_firmware firmware)
{
    reset_fixture();
    firmware.images[IWL9000_IMAGE_RUNTIME] = firmware.images[IWL9000_IMAGE_INIT];
    assert(!iwl9000_transport_allocate(&fixture.transport, &operations, &fixture));
    assert(!iwl9000_transport_prepare(&fixture.transport, true));
    assert(!iwl9000_transport_boot(&fixture.transport, &firmware, IWL9000_IMAGE_INIT));
    assert(fixture.transport.last_rx.valid);
    assert(!iwl9000_transport_stop(&fixture.transport));
    assert(!iwl9000_transport_prepare(&fixture.transport, true));
    assert(!fixture.transport.last_rx.valid);
    assert(!iwl9000_transport_boot(&fixture.transport, &firmware, IWL9000_IMAGE_RUNTIME));
    assert(!iwl9000_transport_start_commands(&fixture.transport, &firmware));
    assert(!iwl9000_transport_enable_queue(&fixture.transport, &firmware,
                                           0, IWM_TX_FIFO_BE, 0, IWM_TID_NON_QOS));

    uint8_t frame[24] = {0};
    frame[0] = 0x08;
    frame[4] = 0x02;
    frame[10] = 0x02;
    frame[16] = 0x02;
    assert(iwl9000_transport_transmit(&fixture.transport, 9, frame, sizeof(frame)) == -EINVAL);
    assert(iwl9000_transport_transmit(&fixture.transport, 0, frame, sizeof(frame) - 1) == -EBADMSG);
    assert(iwl9000_transport_transmit(&fixture.transport, 0, frame, IWL9000_TX_FRAME_MAX + 1u) == -EMSGSIZE);
    frame[0] = 0x04;
    assert(iwl9000_transport_transmit(&fixture.transport, 0, frame, sizeof(frame)) == -EOPNOTSUPP);
    frame[0] = 0x88;
    assert(iwl9000_transport_transmit(&fixture.transport, 0, frame, sizeof(frame)) == -EOPNOTSUPP);
    frame[0] = 0x08;

    assert(!iwl9000_transport_transmit(&fixture.transport, 0, frame, sizeof(frame)));
    struct iwm_tfd *descriptors = (struct iwm_tfd *)fixture.transport.tx_descriptors[0].data;
    struct iwm_tfd *descriptor = &descriptors[0];
    uint64_t slot_address = fixture.transport.tx_data[0].address;
    assert(descriptor->num_tbs == 2);
    assert(descriptor->tbs[0].lo == (uint32_t)slot_address);
    assert(descriptor->tbs[0].hi_n_len == (uint16_t)((slot_address >> 32) | (16u << 4)));
    assert(descriptor->tbs[1].lo == (uint32_t)(slot_address + 16));
    assert(descriptor->tbs[1].hi_n_len == (uint16_t)(((slot_address + 16) >> 32) | (68u << 4)));
    const struct iwm_cmd_header *header = (const struct iwm_cmd_header *)fixture.transport.tx_data[0].data;
    const struct iwm_tx_cmd *command = (const struct iwm_tx_cmd *)(header + 1);
    assert(header->code == IWM_TX_CMD && header->idx == 0 && header->qid == 0);
    assert(command->len == sizeof(frame) && command->sta_id == 0 && command->tid_tspec == IWM_TID_NON_QOS);
    assert(command->dram_lsb_ptr == (uint32_t)(slot_address + sizeof(*header) +
                                                offsetof(struct iwm_tx_cmd, scratch)));
    assert(command->dram_msb_ptr == (uint8_t)((slot_address + sizeof(*header) +
                                               offsetof(struct iwm_tx_cmd, scratch)) >> 32));
    assert(command->tx_flags & IWM_TX_CMD_FLG_ACK);
    assert(command->tx_flags & IWM_TX_CMD_FLG_STA_RATE);
    const struct iwm_agn_scd_bc_tbl *scheduler =
        (const struct iwm_agn_scd_bc_tbl *)fixture.transport.scheduler.data;
    assert(scheduler[0].tfd_offset[0] == sizeof(frame) + IWM_TX_CRC_SIZE + IWM_TX_DELIMITER_SIZE);

    for (unsigned i = 1; i < IWL9000_TX_COUNT - 1u; ++i)
        assert(!iwl9000_transport_transmit(&fixture.transport, 0, frame, sizeof(frame)));
    assert(fixture.transport.tx_queued[0] == IWL9000_TX_COUNT - 1u);
    assert(iwl9000_transport_transmit(&fixture.transport, 0, frame, sizeof(frame)) == -EAGAIN);
    inject_tx_completion(0, 0, 1, IWM_TX_STATUS_SUCCESS);
    assert(iwl9000_transport_receive(&fixture.transport, 1) == 1);
    assert(fixture.transport.tx_queued[0] == IWL9000_TX_COUNT - 2u);
    assert(!fixture.transport.tx_busy[0][0]);
    assert(scheduler[0].tfd_offset[0] == 1);

    assert(!iwl9000_transport_transmit(&fixture.transport, 0, frame, sizeof(frame)));
    assert(fixture.transport.tx_producer[0] == 0 && fixture.transport.tx_busy[0][255]);
    inject_tx_completion(0, 255, 0, IWM_TX_STATUS_SUCCESS);
    assert(iwl9000_transport_receive(&fixture.transport, 1) == 1);
    assert(!fixture.transport.tx_queued[0] && fixture.transport.tx_consumer[0] == 0);
    assert(!memcmp(fixture.transport.tx_data[0].data, (uint8_t[64]){0}, 64));

    assert(!iwl9000_transport_transmit(&fixture.transport, 0, frame, sizeof(frame)));
    inject_tx_completion(0, 0, 1, IWM_TX_STATUS_FAIL_SHORT_LIMIT);
    assert(iwl9000_transport_receive(&fixture.transport, 1) == 1);
    assert(fixture.transport.tx_failed == 1 && !fixture.transport.tx_queued[0]);

    assert(!iwl9000_transport_transmit(&fixture.transport, 0, frame, sizeof(frame)));
    uint8_t payload[sizeof(struct iwm_tx_resp) + sizeof(uint32_t)] = {0};
    struct iwm_tx_resp response = {.frame_count = 1};
    response.status.idx = 0;
    response.status.qid = 0;
    memcpy(payload, &response, sizeof(response));
    uint32_t sequence = 2;
    memcpy(payload + sizeof(response), &sequence, sizeof(sequence));
    struct iwl9000_notification event = {
        .data = payload, .size = sizeof(payload), .opcode = IWM_TX_CMD,
        .queue = 0, .index = 1,
    };
    --event.size;
    assert(iwl9000_transport_tx_complete(&fixture.transport, &event) == -EBADMSG);
    ++event.size;
    event.group = 1;
    assert(!iwl9000_transport_tx_complete(&fixture.transport, &event));
    event.group = 0;
    response.frame_count = 2;
    memcpy(payload, &response, sizeof(response));
    assert(iwl9000_transport_tx_complete(&fixture.transport, &event) == -EBADMSG);
    response.frame_count = 1;
    response.status.idx = 0xab;
    response.status.qid = 0xcd;
    memcpy(payload, &response, sizeof(response));
    sequence = 3;
    memcpy(payload + sizeof(response), &sequence, sizeof(sequence));
    assert(iwl9000_transport_tx_complete(&fixture.transport, &event) == -EBADMSG);
    assert(fixture.transport.tx_busy[0][1] && fixture.transport.tx_queued[0] == 1);
    sequence = 2;
    memcpy(payload + sizeof(response), &sequence, sizeof(sequence));
    assert(iwl9000_transport_tx_complete(&fixture.transport, &event) == 1);
    assert(!fixture.transport.tx_busy[0][1] && !fixture.transport.tx_queued[0]);
    assert(iwl9000_transport_tx_complete(&fixture.transport, &event) == -EBADMSG);
    assert(!iwl9000_transport_transmit(&fixture.transport, 0, frame, sizeof(frame)));
    assert(!iwl9000_transport_transmit(&fixture.transport, 0, frame, sizeof(frame)));
    fixture.transport.tx_busy[0][3] = 0;
    event.index = 2;
    sequence = 4;
    memcpy(payload + sizeof(response), &sequence, sizeof(sequence));
    assert(iwl9000_transport_tx_complete(&fixture.transport, &event) == -EBADMSG);
    assert(fixture.transport.tx_busy[0][2] && fixture.transport.tx_queued[0] == 2);
    assert(fixture.transport.tx_consumer[0] == 2);
    assert(fixture.transport.tx_data[0].data[2 * IWL9000_TX_SLOT_SIZE] == IWM_TX_CMD);
    fixture.transport.tx_busy[0][3] = 1;
    assert(iwl9000_transport_tx_complete(&fixture.transport, &event) == 1);
    assert(!fixture.transport.tx_queued[0] && fixture.transport.tx_consumer[0] == 4);
    assert(!iwl9000_transport_stop(&fixture.transport));
    assert(!iwl9000_transport_release(&fixture.transport));
}

/** @brief Return the command fields as a valid DQA queue acknowledgement.
 * @param f Fixture with a serialized SCD_QUEUE_CFG request.
 */
static void tx_queue_reply(struct fixture *f)
{
    assert(f->request[0] == IWM_SCD_QUEUE_CFG && !f->request[1]);
    assert(f->request_size == sizeof(struct iwm_cmd_header) + sizeof(struct iwm_scd_txq_cfg_cmd));
    struct iwm_scd_txq_cfg_cmd command;
    memcpy(&command, f->request + sizeof(struct iwm_cmd_header), sizeof(command));
    assert(command.token == 0 && command.sta_id == 3 && command.tid == IWM_TID_NON_QOS);
    assert(command.scd_queue == IWM_DQA_MIN_MGMT_QUEUE && command.enable == 1);
    struct iwm_scd_txq_cfg_rsp response = {
        .token = command.token,
        .sta_id = command.sta_id,
        .tid = command.tid,
        .scd_queue = command.scd_queue,
    };
    memcpy(f->reply, &response, sizeof(response));
    f->reply_size = sizeof(response);
}

/** @brief Verify DQA queue identity and dword scheduler byte-count encoding.
 * @param firmware Validated test images copied into INIT and runtime roles.
 */
static void test_dqa_transmit(struct iwl9000_firmware firmware)
{
    reset_fixture();
    firmware.images[IWL9000_IMAGE_RUNTIME] = firmware.images[IWL9000_IMAGE_INIT];
    firmware.capabilities[IWM_UCODE_TLV_CAPA_DQA_SUPPORT / 32] |=
        1u << (IWM_UCODE_TLV_CAPA_DQA_SUPPORT % 32);
    firmware.flags |= IWM_UCODE_TLV_FLAGS_DW_BC_TABLE;
    assert(!iwl9000_transport_allocate(&fixture.transport, &operations, &fixture));
    assert(!iwl9000_transport_prepare(&fixture.transport, true));
    assert(!iwl9000_transport_boot(&fixture.transport, &firmware, IWL9000_IMAGE_INIT));
    assert(!iwl9000_transport_stop(&fixture.transport));
    assert(!iwl9000_transport_prepare(&fixture.transport, true));
    assert(!iwl9000_transport_boot(&fixture.transport, &firmware, IWL9000_IMAGE_RUNTIME));
    assert(!iwl9000_transport_start_commands(&fixture.transport, &firmware));
    fixture.make_reply = tx_queue_reply;
    assert(!iwl9000_transport_enable_queue(&fixture.transport, &firmware,
                                            IWM_DQA_MIN_MGMT_QUEUE, IWM_TX_FIFO_BE, 3,
                                            IWM_TID_NON_QOS));

    uint8_t frame[24] = {0};
    frame[0] = 0x08;
    frame[4] = 0x02;
    frame[10] = 0x02;
    frame[16] = 0x02;
    assert(!iwl9000_transport_transmit(&fixture.transport, IWM_DQA_MIN_MGMT_QUEUE,
                                        frame, sizeof(frame)));
    struct iwm_cmd_header *header = (struct iwm_cmd_header *)fixture.transport.tx_data[0].data;
    assert(header->code == IWM_TX_CMD && header->idx == 0 &&
           header->qid == IWM_DQA_MIN_MGMT_QUEUE);
    const struct iwm_agn_scd_bc_tbl *scheduler =
        (const struct iwm_agn_scd_bc_tbl *)fixture.transport.scheduler.data;
    assert(scheduler[IWM_DQA_MIN_MGMT_QUEUE].tfd_offset[0] == (3u << 12 | 8u));
    inject_tx_completion(IWM_DQA_MIN_MGMT_QUEUE, 0, 1, IWM_TX_STATUS_SUCCESS);
    assert(iwl9000_transport_receive(&fixture.transport, 1) == 1);
    assert(!fixture.transport.tx_queued[0]);
    assert(scheduler[IWM_DQA_MIN_MGMT_QUEUE].tfd_offset[0] == (3u << 12 | 1u));
    for (unsigned index = 1; index <= 600; ++index) {
        assert(!iwl9000_transport_transmit(&fixture.transport, IWM_DQA_MIN_MGMT_QUEUE,
                                            frame, sizeof(frame)));
        inject_tx_completion(IWM_DQA_MIN_MGMT_QUEUE, (uint8_t)index,
                               index + 1, IWM_TX_STATUS_SUCCESS);
        assert(iwl9000_transport_receive(&fixture.transport, 1) == 1);
        assert(!fixture.transport.tx_queued[0] && !fixture.transport.tx_failed);
        assert(fixture.transport.tx_consumer[0] == (uint8_t)(index + 1));
    }
    assert(!iwl9000_transport_stop(&fixture.transport));
    assert(!iwl9000_transport_release(&fixture.transport));
}

static struct iwl9000_nvm_section nvm_sections[IWL9000_NVM_SECTIONS];
static uint8_t nvm_bytes[IWL9000_NVM_SECTION_MAX];
static unsigned nvm_variant;

/** @brief Model NVM cache firmware, preserving request offsets and section IDs.
 * @param f Fixture containing the checked serialized production request.
 */
static void nvm_reply(struct fixture *f)
{
    assert(f->request[0] == IWM_NVM_ACCESS_CMD && !f->request[1]);
    assert(f->request_size == 4 + sizeof(struct iwm_nvm_access_cmd));
    struct iwm_nvm_access_cmd command;
    memcpy(&command, f->request + 4, sizeof(command));
    assert(!command.op_code && !command.target && command.type < IWL9000_NVM_SECTIONS);
    assert(command.length == 2048 && command.offset % 2048 == 0);
    const struct iwl9000_nvm_section *section = &nvm_sections[command.type];
    struct iwm_nvm_access_resp response = {.type = command.type, .offset = command.offset};
    if (command.offset >= section->size) response.status = 1;
    else {
        uint32_t length = section->size - command.offset;
        response.length = length < command.length ? length : command.length;
        memcpy(f->reply + sizeof(response), section->data + command.offset, response.length);
    }
    f->reply_size = sizeof(response) + response.length;
    if (nvm_variant == 1) ++response.offset;
    if (nvm_variant == 2) ++response.type;
    if (nvm_variant == 3) ++response.length;
    if (nvm_variant == 4) f->reply_size = 7;
    if (nvm_variant == 5) {
        response.status = 2;
        response.length = 0;
        f->reply_size = sizeof(response);
    }
    if (nvm_variant == 6) response.status = 1;
    /* AC 9462 API-46 rejects an unavailable section with an eight-byte
     * response, status 0x100 and the original requested length still set. */
    if ((nvm_variant == 7 || nvm_variant == 8) && response.status) {
        response.status = nvm_variant == 7 ? 0x100 : 1;
        response.length = command.length;
    }
    memcpy(f->reply, &response, sizeof(response));
}

/** @brief Assert complete and malformed NVM reads use the production MQ path.
 * @param firmware Borrowed boot metadata.
 */
static void test_nvm_reads(const struct iwl9000_firmware *firmware)
{
    reset_fixture();
    assert(!boot(firmware));
    assert(!iwl9000_transport_start_commands(&fixture.transport, firmware));
    fixture.make_reply = nvm_reply;
    for (unsigned i = 0; i < sizeof(nvm_bytes); ++i) nvm_bytes[i] = (uint8_t)(i * 13 + (i >> 10));
    const unsigned lengths[] = {1, 2048, 2049, 4096, IWL9000_NVM_SECTION_MAX};
    uint8_t output[IWL9000_NVM_SECTION_MAX];
    for (unsigned i = 0; i < sizeof(lengths) / sizeof(lengths[0]); ++i) {
        nvm_sections[1] = (struct iwl9000_nvm_section){nvm_bytes, lengths[i]};
        uint32_t actual = 0;
        assert(!iwl9000_nvm_read_section(&fixture.transport, 1, output, sizeof(output), &actual));
        assert(actual == lengths[i] && !memcmp(output, nvm_bytes, actual));
        if (lengths[i] == 2049) {
            assert(fixture.transport.nvm_trace.section == 1);
            assert(fixture.transport.nvm_trace.offset == 2048);
            assert(fixture.transport.nvm_trace.response_valid);
            assert(fixture.transport.nvm_trace.response_size == 9);
            assert(fixture.transport.nvm_trace.response_offset == 2048);
            assert(fixture.transport.nvm_trace.response_length == 1);
            assert(fixture.transport.nvm_trace.response_type == 1);
            assert(!fixture.transport.nvm_trace.response_status);
            assert(fixture.transport.last_rx.valid);
            assert(fixture.transport.last_rx.opcode == IWM_NVM_ACCESS_CMD);
            assert(fixture.transport.last_rx.size == 9);
        }
    }
    uint32_t actual = 123;
    assert(iwl9000_nvm_read_section(&fixture.transport, 2, output, sizeof(output), &actual) == -ENOENT);
    assert(!actual);
    unsigned commands = fixture.commands;
    assert(iwl9000_nvm_read_section(&fixture.transport, 1, output, sizeof(output) - 1, &actual) == -EINVAL);
    assert(iwl9000_nvm_read_section(&fixture.transport, 13, output, sizeof(output), &actual) == -EINVAL);
    assert(fixture.commands == commands);
    for (nvm_variant = 1; nvm_variant <= 6; ++nvm_variant) {
        actual = 123;
        int rc = iwl9000_nvm_read_section(&fixture.transport, 1, output, sizeof(output), &actual);
        assert(rc == (nvm_variant == 5 ? -ENODATA : -EBADMSG) && !actual);
        assert(fixture.transport.nvm_trace.section == 1 && !fixture.transport.nvm_trace.offset);
        assert(fixture.transport.nvm_trace.response_valid == (nvm_variant != 4));
        if (nvm_variant == 4) assert(fixture.transport.nvm_trace.response_size == 7);
        if (nvm_variant == 5) assert(fixture.transport.nvm_trace.response_status == 2);
        for (unsigned i = 0; i < sizeof(output); ++i) assert(!output[i]);
    }
    for (nvm_variant = 7; nvm_variant <= 8; ++nvm_variant) {
        const unsigned sizes[] = {0, 2048, 4096};
        for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
            nvm_sections[1] = (struct iwl9000_nvm_section){nvm_bytes, sizes[i]};
            actual = 123;
            int rc = iwl9000_nvm_read_section(&fixture.transport, 1, output, sizeof(output), &actual);
            int expected = nvm_variant == 7 ? -ENODATA : sizes[i] ? 0 : -ENOENT;
            if (rc != expected)
                fprintf(stderr, "NVM error-header variant=%u size=%u rc=%d expected=%d\n",
                        nvm_variant, sizes[i], rc, expected);
            assert(rc == expected);
            assert(actual == (rc ? 0u : sizes[i]));
            assert(fixture.transport.nvm_trace.response_size == 8);
            assert(fixture.transport.nvm_trace.response_length == 2048);
            if (rc)
                for (unsigned byte = 0; byte < sizeof(output); ++byte) assert(!output[byte]);
            else assert(!memcmp(output, nvm_bytes, actual));
        }
    }
    nvm_variant = 0;
    assert(!iwl9000_transport_stop(&fixture.transport));
    assert(!iwl9000_transport_release(&fixture.transport));
    memset(nvm_sections, 0, sizeof(nvm_sections));
}

/** @brief Assert checked extended-NVM parsing and preservation of radio limits. */
static void test_nvm_parse(void)
{
    uint8_t sw[11] = {0}, regulatory[0xa11] = {0}, phy[9] = {0};
    uint8_t override[9] = {0};
    /* Deliberately unaligned field storage. */
    uint32_t value = 0x10000e39;
    memcpy(sw + 1, &value, 4);
    value = 0xfffffff1;
    memcpy(sw + 7, &value, 4);
    value = 0x11000000;
    memcpy(phy + 1, &value, 4);
    value = 0x2f;
    memcpy(phy + 5, &value, 4);
    const uint8_t mac[6] = {0x50, 0x3e, 0xaa, 0x0b, 0x12, 0x34};
    memcpy(override + 3, mac, 6);
    for (unsigned i = 0; i < IWL9000_NVM_CHANNELS; ++i) {
        uint16_t flags = i == 22 ? 0 : IWM_NVM_CHANNEL_VALID | IWM_NVM_CHANNEL_RADAR;
        memcpy(regulatory + 1 + i * 2, &flags, 2);
    }
    regulatory[1 + IWM_NVM_LAR_OFFSET_8000 * 2] = 7;
    nvm_sections[IWM_NVM_SECTION_TYPE_SW] = (struct iwl9000_nvm_section){sw + 1, 10};
    nvm_sections[IWM_NVM_SECTION_TYPE_REGULATORY] = (struct iwl9000_nvm_section){regulatory + 1, sizeof(regulatory) - 1};
    nvm_sections[IWM_NVM_SECTION_TYPE_PHY_SKU] = (struct iwl9000_nvm_section){phy + 1, 8};
    nvm_sections[IWM_NVM_SECTION_TYPE_MAC_OVERRIDE] = (struct iwl9000_nvm_section){override + 1, 8};
    struct iwl9000_nvm result;
    uint32_t phy_config = 0x330018;
    assert(!iwl9000_nvm_parse(nvm_sections, phy_config, NULL, &result));
    assert(result.version == 0x10000e39 && result.address_count == 1);
    assert(result.tx_antennas == 1 && result.rx_antennas == 1 && result.lar_enabled);
    assert(!memcmp(result.mac, mac, 6));
    assert(result.channels[0].number == 1 && result.channels[0].frequency == 2412);
    assert(result.channels[13].number == 14 && result.channels[13].frequency == 2484);
    assert(result.channels[50].number == 181 && result.channels[50].frequency == 5905);
    assert(!result.channels[22].enabled && result.channels[21].enabled);
    assert(result.channels[21].flags == (IWM_NVM_CHANNEL_VALID | IWM_NVM_CHANNEL_RADAR));
    for (unsigned type = 0; type < IWL9000_NVM_SECTIONS; ++type) {
        struct iwl9000_nvm_section saved = nvm_sections[type];
        if (!saved.size) continue;
        for (uint32_t size = 0; size < saved.size; ++size) {
            nvm_sections[type].size = size;
            int rc = iwl9000_nvm_parse(nvm_sections, phy_config, NULL, &result);
            uint32_t minimum = type == IWM_NVM_SECTION_TYPE_SW ? 10 :
                               type == IWM_NVM_SECTION_TYPE_REGULATORY ? (IWM_NVM_LAR_OFFSET_8000 + 1) * 2 : 8;
            if (size < minimum) {
                assert(rc == (size ? -EBADMSG : -ENOENT));
                const uint8_t *bytes = (const uint8_t *)&result;
                for (unsigned i = 0; i < sizeof(result); ++i) assert(!bytes[i]);
            } else assert(!rc);
        }
        nvm_sections[type] = saved;
    }
    override[3] |= 1;
    assert(iwl9000_nvm_parse(nvm_sections, phy_config, NULL, &result) == -EADDRNOTAVAIL);
    assert(!iwl9000_nvm_parse(nvm_sections, phy_config, mac, &result));
    nvm_sections[IWM_NVM_SECTION_TYPE_HW_8000] = (struct iwl9000_nvm_section){sw, 1};
    assert(!iwl9000_nvm_parse(nvm_sections, phy_config, mac, &result));
    assert(!memcmp(result.mac, mac, 6));
    const uint8_t reserved[6] = {0x02, 0xcc, 0xaa, 0xff, 0xee, 0x00};
    memcpy(override + 3, reserved, 6);
    assert(!iwl9000_nvm_parse(nvm_sections, phy_config, mac, &result));
    assert(iwl9000_nvm_parse(nvm_sections, 0x220018, mac, &result) == -EBADMSG);
    phy[5] = IWM_NVM_SKU_CAP_BAND_24GHZ;
    assert(!iwl9000_nvm_parse(nvm_sections, phy_config, mac, &result));
    assert(result.channels[0].enabled && !result.channels[14].enabled);
    value = 0xe38;
    memcpy(sw + 1, &value, 4);
    regulatory[1 + IWM_NVM_LAR_OFFSET_8000_OLD * 2] = 0;
    assert(!iwl9000_nvm_parse(nvm_sections, phy_config, mac, &result) && !result.lar_enabled);
    memset(nvm_sections, 0, sizeof(nvm_sections));
}

/** @brief Exercise full NVM collection, CSR identity and atomic failure output.
 * @param firmware Borrowed metadata used to boot a real command/MQ fixture.
 */
static void test_nvm_load(const struct iwl9000_firmware *firmware)
{
    uint8_t sw[10] = {0}, phy[8] = {0}, regulatory[0xa10] = {0}, override[8] = {0};
    uint8_t scratch[IWL9000_NVM_SECTION_MAX];
    const uint8_t mac[6] = {0x50, 0x3e, 0xaa, 0x0b, 0x12, 0x34};
    uint32_t value = 0xe39;
    memcpy(sw, &value, sizeof(value));
    sw[6] = 1;
    value = 0x11000000;
    memcpy(phy, &value, sizeof(value));
    phy[4] = IWM_NVM_SKU_CAP_BAND_24GHZ | IWM_NVM_SKU_CAP_BAND_52GHZ;
    regulatory[0] = IWM_NVM_CHANNEL_VALID;
    memcpy(override + 2, mac, sizeof(mac));
    for (unsigned variant = 0; variant < 15; ++variant) {
        reset_fixture();
        assert(!boot(firmware));
        assert(!iwl9000_transport_start_commands(&fixture.transport, firmware));
        fixture.make_reply = nvm_reply;
        fixture.registers[0x388 / 4] = 0x503eaa0b;
        fixture.registers[0x38c / 4] = 0x1234;
        nvm_sections[IWM_NVM_SECTION_TYPE_SW] = (struct iwl9000_nvm_section){sw, sizeof(sw)};
        nvm_sections[IWM_NVM_SECTION_TYPE_PHY_SKU] = (struct iwl9000_nvm_section){phy, sizeof(phy)};
        nvm_sections[IWM_NVM_SECTION_TYPE_REGULATORY] = (struct iwl9000_nvm_section){regulatory, sizeof(regulatory)};
        nvm_sections[IWM_NVM_SECTION_TYPE_MAC_OVERRIDE] = (struct iwl9000_nvm_section){override, sizeof(override)};
        if (variant == 1 || variant == 2 || variant == 7 || variant == 9) {
            nvm_sections[IWM_NVM_SECTION_TYPE_MAC_OVERRIDE].size = 0;
            nvm_sections[IWM_NVM_SECTION_TYPE_HW_8000] = (struct iwl9000_nvm_section){sw, 1};
        }
        if (variant == 2 || variant == 11 || variant == 13)
            fixture.registers[0x388 / 4] = 0x513eaa0b;
        if (variant == 3) --nvm_sections[IWM_NVM_SECTION_TYPE_SW].size;
        if (variant == 4) nvm_sections[IWM_NVM_SECTION_TYPE_REGULATORY].size = 0;
        if (variant == 5) --nvm_sections[IWM_NVM_SECTION_TYPE_PHY_SKU].size;
        if (variant == 6) nvm_variant = 5;
        if (variant == 7) fixture.clock_blocked = true;
        if (variant == 8) fixture.transport.image_type = IWL9000_IMAGE_RUNTIME;
        if (variant == 9) nvm_variant = 7;
        if (variant == 10) {
            nvm_sections[IWM_NVM_SECTION_TYPE_MAC_OVERRIDE].size = 0;
            nvm_sections[IWM_NVM_SECTION_TYPE_HW_8000] = (struct iwl9000_nvm_section){sw, 1};
            fixture.registers[0x388 / 4] = 0x503eaa0b;
            fixture.registers[0x38c / 4] = 0x1234;
            fixture.clock_blocked = true;
        }
        if (variant == 11 || variant == 12 || variant == 14) {
            fixture.registers[0x380 / 4] = variant == 12 ? 0x703eaa0b : 0x503eaa0b;
            fixture.registers[0x384 / 4] = 0x1234;
        }
        if (variant == 14) {
            fixture.registers[0x388 / 4] = 0x02ccaaff;
            fixture.registers[0x38c / 4] = 0xee00;
        }
        struct iwl9000_nvm result;
        memset(&result, 0xa5, sizeof(result));
        memset(scratch, 0xa5, sizeof(scratch));
        int rc = iwl9000_nvm_load(&fixture.transport, firmware, scratch, sizeof(scratch), &result);
        const int expected[] = {0, 0, -EADDRNOTAVAIL, -EBADMSG, -ENOENT,
                                -EBADMSG, -ENOENT, 0, -EINVAL, 0, 0, 0, 0, -EADDRNOTAVAIL, 0};
        if (rc != expected[variant])
            fprintf(stderr, "NVM load variant=%u rc=%d expected=%d\n", variant, rc, expected[variant]);
        assert(rc == expected[variant]);
        if (variant != 8) {
            assert(fixture.transport.nvm_trace.parsing);
            assert(fixture.transport.nvm_trace.section_sizes[IWM_NVM_SECTION_TYPE_SW] ==
                   (variant == 6 ? 0u : variant == 3 ? 9u : 10u));
        }
        if (variant < 6) {
            assert(fixture.transport.nvm_trace.version == 0xe39);
            assert(fixture.transport.nvm_trace.radio == 0x11000000);
            assert(fixture.transport.nvm_trace.sku == 3);
            assert(fixture.transport.nvm_trace.address_count == 1);
            assert(fixture.transport.nvm_trace.phy_config == firmware->phy_config);
        }
        if (!rc) {
            assert(!memcmp(result.mac, mac, sizeof(mac)));
            assert(result.version == 0xe39 && result.channels[0].enabled);
        } else {
            const uint8_t *bytes = (const uint8_t *)&result;
            for (unsigned i = 0; i < sizeof(result); ++i) assert(!bytes[i]);
        }
        if (variant != 8)
            for (unsigned i = 0; i < sizeof(scratch); ++i) assert(!scratch[i]);
        assert(!(fixture.registers[IWM_CSR_GP_CNTRL / 4] & IWM_CSR_GP_CNTRL_REG_FLAG_MAC_ACCESS_REQ));
        fixture.clock_blocked = false;
        nvm_variant = 0;
        assert(!iwl9000_transport_stop(&fixture.transport));
        assert(!iwl9000_transport_release(&fixture.transport));
        memset(nvm_sections, 0, sizeof(nvm_sections));
    }
}

static uint8_t paging_bytes[IWM_MAX_PAGING_IMAGE_SIZE];
static uint8_t paging_css[512];

/** @brief Validate the DMA paging command against every retained production lease.
 * @param f Fixture containing the captured wide paging command.
 */
static void paging_reply(struct fixture *f)
{
    assert(f->request[0] == IWM_FW_PAGING_BLOCK_CMD && f->request[1] == IWM_LONG_GROUP);
    assert(f->request_size == 8 + sizeof(struct iwm_fw_paging_cmd));
    struct iwm_fw_paging_cmd command;
    memcpy(&command, f->request + 8, sizeof(command));
    struct iwl9000_transport *t = &f->transport;
    assert(command.block_num == t->paging_blocks && command.block_size == IWM_BLOCK_2_EXP_SIZE);
    assert(command.flags == (IWM_PAGING_CMD_IS_SECURED | IWM_PAGING_CMD_IS_ENABLED | t->paging_last_pages));
    for (unsigned i = 0; i <= t->paging_blocks; ++i)
        assert(command.device_phy_addr[i] == t->paging[i].address >> 12);
    for (unsigned i = t->paging_blocks + 1; i < IWL9000_PAGING_BLOCKS; ++i)
        assert(!command.device_phy_addr[i]);
    f->reply_size = 0;
}

/** @brief Check paging geometry, partial pages, allocation failures and STOP ownership.
 * @param firmware Boot metadata copied before adding a paged image.
 */
static void test_paging(struct iwl9000_firmware firmware)
{
    for (unsigned i = 0; i < sizeof(paging_bytes); ++i) paging_bytes[i] = (uint8_t)(i * 17 + (i >> 9));
    memset(paging_css, 0xa6, sizeof(paging_css));
    struct iwl9000_fw_image *image = &firmware.images[IWL9000_IMAGE_INIT];
    image->count = 4;
    image->paging_index = 2;
    image->sections[2] = (struct iwl9000_fw_section){paging_css, 0, sizeof(paging_css)};
    const uint32_t sizes[] = {4096, 32768, 40960, 241664, sizeof(paging_bytes)};
    for (unsigned size_index = 0; size_index < sizeof(sizes) / sizeof(sizes[0]); ++size_index) {
        reset_fixture();
        firmware.paging_size = sizes[size_index];
        image->sections[3] = (struct iwl9000_fw_section){paging_bytes, 0, firmware.paging_size};
        assert(!boot(&firmware));
        struct iwl9000_transport *t = &fixture.transport;
        assert(t->paging_for_boot && t->paging_bytes == firmware.paging_size);
        assert(!memcmp(t->paging[0].data, paging_css, sizeof(paging_css)));
        for (unsigned i = sizeof(paging_css); i < IWL9000_PAGE_SIZE; ++i)
            assert(!t->paging[0].data[i]);
        uint32_t offset = 0;
        for (unsigned block = 1; block <= t->paging_blocks; ++block) {
            uint32_t bytes = firmware.paging_size - offset;
            if (bytes > IWM_PAGING_BLOCK_SIZE) bytes = IWM_PAGING_BLOCK_SIZE;
            assert(!memcmp(t->paging[block].data, paging_bytes + offset, bytes));
            for (unsigned i = bytes; i < IWM_PAGING_BLOCK_SIZE; ++i) assert(!t->paging[block].data[i]);
            offset += bytes;
        }
        assert(offset == firmware.paging_size);
        assert(!iwl9000_transport_start_commands(t, &firmware));
        fixture.make_reply = paging_reply;
        assert(!iwl9000_transport_start_paging(t) && t->paging_published);
        assert(iwl9000_transport_start_paging(t) == -EALREADY);
        fixture.stop_stuck = true;
        assert(iwl9000_transport_stop(t) == -ETIMEDOUT);
        assert(t->paging[0].data && !fixture.freed && iwl9000_transport_release(t) == -EBUSY);
        fixture.stop_stuck = false;
        assert(!iwl9000_transport_stop(t));
        unsigned allocated = fixture.allocated;
        assert(!iwl9000_transport_prepare(t, true));
        assert(!iwl9000_transport_boot(t, &firmware, IWL9000_IMAGE_INIT));
        assert(fixture.allocated == allocated && !t->paging_published);
        assert(!iwl9000_transport_stop(t));
        assert(!iwl9000_transport_release(t));
    }
    for (unsigned failure = 1; failure <= IWL9000_PAGING_BLOCKS; ++failure) {
        reset_fixture();
        assert(!iwl9000_transport_allocate(&fixture.transport, &operations, &fixture));
        fixture.fail_allocation = fixture.allocation_calls + failure;
        assert(!iwl9000_transport_prepare(&fixture.transport, true));
        assert(iwl9000_transport_boot(&fixture.transport, &firmware, IWL9000_IMAGE_INIT) == -ENOMEM);
        assert(!fixture.master && !fixture.transport.paging_blocks);
        assert(!iwl9000_transport_stop(&fixture.transport));
        assert(!iwl9000_transport_release(&fixture.transport));
    }
    for (unsigned variant = 0; variant < 3; ++variant) {
        reset_fixture();
        assert(!boot(&firmware));
        assert(!iwl9000_transport_start_commands(&fixture.transport, &firmware));
        fixture.reply_variant = variant == 0 ? 1 : 0;
        fixture.suppress_reply = variant != 0;
        if (variant == 2) fixture.cancel_at = fixture.clock + 500;
        assert(iwl9000_transport_start_paging(&fixture.transport) ==
               (variant == 0 ? -EIO : variant == 1 ? -ETIMEDOUT : -ECANCELED));
        assert(fixture.transport.paging[0].data && !fixture.freed);
        assert(fixture.transport.state == IWL9000_TRANSPORT_FAILED);
        assert(!iwl9000_transport_stop(&fixture.transport));
        assert(!iwl9000_transport_release(&fixture.transport));
    }
}

static struct iwl9000_phy_db phy_database;
static const struct iwl9000_phy_db *expected_database = &phy_database;
static unsigned calibration_phase, calibration_variant, replayed;
static bool calibration_started;

enum {
    CALIBRATION_COMPLETE_WORD = 8,
    CALIBRATION_COMPLETE_SHORT,
    CALIBRATION_COMPLETE_LONG,
};

/** @brief Check calibration commands and arm the deterministic notification stream.
 * @param f Fixture containing one captured legacy command.
 */
static void calibration_reply(struct fixture *f)
{
    assert(!f->request[1]);
    switch (f->request[0]) {
    case IWM_REPLY_SF_CFG_CMD: {
        struct iwm_sf_cfg_cmd command;
        assert(f->request_size == sizeof(command) + 4);
        memcpy(&command, f->request + 4, sizeof(command));
        assert(command.state == IWM_SF_INIT_OFF);
        assert(command.watermark[0] == 4096 && command.watermark[1] == 8192);
        break;
    }
    case IWM_TX_ANT_CONFIGURATION_CMD:
        assert(f->request_size == 8 && iwl9000_get_le32(f->request + 4) == 1);
        break;
    case IWM_PHY_CONFIGURATION_CMD:
        assert(f->request_size == sizeof(struct iwm_phy_cfg_cmd) + 4);
        assert(iwl9000_get_le32(f->request + 4) == 0x330018);
        calibration_started = true;
        break;
    case IWM_PHY_DB_CMD: {
        struct iwm_phy_db_cmd header;
        memcpy(&header, f->request + 4, sizeof(header));
        assert(header.length == f->request_size - 8);
        unsigned index = header.type - 1;
        if (header.type == IWM_PHY_DB_CALIB_CHG_PAPD || header.type == IWM_PHY_DB_CALIB_CHG_TXP) {
            uint16_t group;
            memcpy(&group, f->request + 8, sizeof(group));
            index = 2 + group + (header.type == IWM_PHY_DB_CALIB_CHG_TXP ? IWL9000_PHY_GROUPS : 0);
        }
        assert(index < IWL9000_PHY_ENTRIES && (expected_database->present & (1u << index)));
        assert(!memcmp(f->request + 8, expected_database->entries[index].data, header.length));
        ++replayed;
        break;
    }
    default:
        assert(!"unexpected calibration command");
    }
    f->reply_size = 0;
}

/** @brief Emit bounded asynchronous PHY data before or after command completion.
 * @param f Fixture receiving one new notification per wait iteration.
 */
static void calibration_events(struct fixture *f)
{
    if (!calibration_started || calibration_phase >= 5 || calibration_variant == 6) return;
    uint8_t packet[64] = {0};
    uint32_t length = 4;
    packet[4] = calibration_phase == 4 ? IWM_INIT_COMPLETE_NOTIF : IWM_CALIB_RES_NOTIF_PHY_DB;
    packet[7] = 0x80;
    if (calibration_phase < 4) {
        struct iwm_calib_res_notif_phy_db header = {
            .type = calibration_phase < 2 ? calibration_phase + 1 : calibration_phase + 2,
            .length = 8,
        };
        if (calibration_variant == 1) ++header.length;
        if (calibration_variant == 2) header.type = 3;
        if (calibration_variant == 3 && calibration_phase == 2) packet[12] = IWL9000_PHY_GROUPS;
        if (calibration_variant == 4) header.length = 1;
        if (calibration_variant == 5) packet[7] = 0;
        memcpy(packet + 8, &header, sizeof(header));
        packet[14] = 0x56;
        length += 4 + 8;
        if (calibration_variant == 4) length -= 7;
    } else if (calibration_variant >= CALIBRATION_COMPLETE_WORD) {
        static const uint8_t payload_lengths[] = {4, 3, 5};
        packet[6] = 12;
        packet[8] = 0x5a;
        length += payload_lengths[calibration_variant - CALIBRATION_COMPLETE_WORD];
    }
    memcpy(packet, &length, 4);
    inject_rx(f, packet, length + 4);
    ++calibration_phase;
}

/** @brief Cover calibration collection, restoration, replay and malformed firmware.
 * @param firmware Parsed-shape boot metadata.
 */
static void test_calibration(const struct iwl9000_firmware *firmware)
{
    for (calibration_variant = 0; calibration_variant <= CALIBRATION_COMPLETE_LONG; ++calibration_variant) {
        reset_fixture();
        calibration_phase = replayed = 0;
        calibration_started = false;
        assert(!boot(firmware));
        assert(!iwl9000_transport_start_commands(&fixture.transport, firmware));
        fixture.make_reply = calibration_reply;
        fixture.idle_events = calibration_events;
        if (calibration_variant == 7) fixture.cancel_at = fixture.clock + 6000;
        const struct iwl9000_nvm nvm = {.tx_antennas = 1};
        fixture.transport.notification = notification;
        fixture.transport.notification_context = &fixture;
        int rc = iwl9000_calibrate(&fixture.transport, firmware, &nvm, &phy_database);
        int expected = -EBADMSG;
        if (!calibration_variant || calibration_variant == CALIBRATION_COMPLETE_WORD) expected = 0;
        if (calibration_variant == 6) expected = -ETIMEDOUT;
        if (calibration_variant == 7) expected = -ECANCELED;
        assert(rc == expected);
        assert(fixture.transport.notification == notification && fixture.transport.notification_context == &fixture);
        assert(phy_database.ready == !rc);
        fixture.idle_events = NULL;
        if (!rc) {
            assert(phy_database.init_complete && calibration_phase == 5);
            assert(phy_database.entries[0].size == 8);
            assert(phy_database.entries[2 + IWL9000_PHY_GROUPS].size == 8);
            assert(!iwl9000_transport_stop(&fixture.transport));
            assert(!iwl9000_transport_prepare(&fixture.transport, false));
            fixture.transport.notification = NULL;
            struct iwl9000_firmware runtime = *firmware;
            runtime.images[IWL9000_IMAGE_RUNTIME] = runtime.images[IWL9000_IMAGE_INIT];
            assert(!iwl9000_transport_boot(&fixture.transport, &runtime, IWL9000_IMAGE_RUNTIME));
            assert(!iwl9000_transport_start_commands(&fixture.transport, &runtime));
            assert(iwl9000_calibrate(&fixture.transport, &runtime, &nvm, &phy_database) == -EINVAL);
            assert(!iwl9000_phy_db_replay(&fixture.transport, &phy_database));
            assert(replayed == 4);
        } else {
            assert(iwl9000_phy_db_replay(&fixture.transport, &phy_database) == -ENODATA);
            assert(fixture.transport.dma_started && !fixture.freed);
        }
        assert(!iwl9000_transport_stop(&fixture.transport));
        assert(!iwl9000_transport_release(&fixture.transport));
    }
}

static uint8_t regulatory_version = 3;
static bool regulatory_multisource = true;

/** @brief Encode one current geographic profile with per-channel restrictions.
 * @param data Writable buffer for 16 + 51 * 4 bytes. @param version Reply ABI.
 * @return Encoded byte count.
 */
static uint32_t regulatory_response(uint8_t *data, uint8_t version)
{
    uint32_t header = version == 1 ? 12 : 16;
    uint32_t count = IWL9000_NVM_CHANNELS;
    memset(data, 0, header + count * 4);
    data[4] = 'S'; data[5] = 'U';
    data[7] = IWM_MCC_SOURCE_WIFI;
    memcpy(data + header - 4, &count, sizeof(count));
    for (unsigned i = 0; i < count; ++i) {
        uint32_t flags = IWM_NVM_CHANNEL_VALID | IWM_NVM_CHANNEL_ACTIVE;
        if (i == 13) flags = IWM_NVM_CHANNEL_VALID;
        if (i == 21) flags |= IWM_NVM_CHANNEL_RADAR;
        if (i == 22) flags = 0;
        memcpy(data + header + i * 4, &flags, sizeof(flags));
    }
    return header + count * 4;
}

/** @brief Verify the current-profile query and return a bounded firmware reply.
 * @param f Fixture containing the production legacy MCC command.
 */
static void regulatory_reply(struct fixture *f)
{
    assert(f->request[0] == IWM_MCC_UPDATE_CMD && !f->request[1]);
    uint32_t command_size = regulatory_version == 1 ? 4 : sizeof(struct iwm_mcc_update_cmd);
    assert(f->request_size == 4 + command_size);
    assert(f->request[4] == 'Z' && f->request[5] == 'Z');
    assert(f->request[6] == (regulatory_multisource ? IWM_MCC_SOURCE_GET_CURRENT : IWM_MCC_SOURCE_OLD_FW));
    for (unsigned i = 7; i < f->request_size; ++i) assert(!f->request[i]);
    f->reply_size = regulatory_response(f->reply, regulatory_version);
}

/** @brief Check unaligned MCC layouts, all truncations, SKU bounds and refresh failures.
 * @param firmware Valid boot metadata extended with regulatory capabilities.
 */
static void test_regulatory(struct iwl9000_firmware firmware)
{
    const unsigned mcc_command = firmware.command_count++;
    static const uint8_t numbers[IWL9000_NVM_CHANNELS] = {
        1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14,
        36, 40, 44, 48, 52, 56, 60, 64, 68, 72, 76, 80, 84, 88, 92,
        96, 100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
        149, 153, 157, 161, 165, 169, 173, 177, 181,
    };
    struct iwl9000_nvm nvm = {.sku = 3, .lar_enabled = true};
    for (unsigned i = 0; i < IWL9000_NVM_CHANNELS; ++i) {
        nvm.channels[i].number = numbers[i];
        nvm.channels[i].frequency = i == 13 ? 2484 : i < 14 ? 2407 + numbers[i] * 5 : 5000 + numbers[i] * 5;
    }
    uint8_t storage[1 + 16 + IWL9000_NVM_CHANNELS * 4 + 4];
    uint8_t *bytes = storage + 1;
    struct iwl9000_regulatory result;
    static const struct iwl9000_regulatory empty;
    for (regulatory_version = 1; regulatory_version <= 3; ++regulatory_version) {
        uint32_t length = regulatory_response(bytes, regulatory_version);
        assert(!iwl9000_regulatory_parse(&nvm, bytes, length, regulatory_version, &result));
        assert(result.ready && !memcmp(result.alpha2, "US", 2));
        assert(result.channels[0].enabled && result.channels[50].enabled && !result.channels[22].enabled);
        assert(result.channels[13].frequency == 2484 && result.channels[14].frequency == 5180);
        assert(result.channels[21].flags & IWM_NVM_CHANNEL_RADAR);
        for (uint32_t cut = 0; cut < length; ++cut) {
            assert(iwl9000_regulatory_parse(&nvm, bytes, cut, regulatory_version, &result) == -EBADMSG);
            assert(!memcmp(&result, &empty, sizeof(result)));
        }
        assert(iwl9000_regulatory_parse(&nvm, bytes, length + 4, regulatory_version, &result) == -EBADMSG);
        uint32_t count = UINT32_MAX;
        uint32_t header = regulatory_version == 1 ? 12 : 16;
        memcpy(bytes + header - 4, &count, 4);
        assert(iwl9000_regulatory_parse(&nvm, bytes, length, regulatory_version, &result) == -EBADMSG);
        count = 14; memcpy(bytes + header - 4, &count, 4);
        assert(!iwl9000_regulatory_parse(&nvm, bytes, header + count * 4, regulatory_version, &result));
        assert(result.channels[13].enabled && !result.channels[14].enabled && !result.channels[50].enabled);
        regulatory_response(bytes, regulatory_version);
        nvm.sku = IWM_NVM_SKU_CAP_BAND_24GHZ;
        assert(!iwl9000_regulatory_parse(&nvm, bytes, length, regulatory_version, &result));
        assert(result.channels[0].enabled && !result.channels[14].enabled);
        nvm.sku = 3;
        for (unsigned status = 0; status <= 9; ++status) {
            memcpy(bytes, &status, 4);
            int rc = iwl9000_regulatory_parse(&nvm, bytes, length, regulatory_version, &result);
            int expected = status < 2 ? 0 : status == 3 ? -EOPNOTSUPP :
                           status == 5 ? -EAGAIN : status == 9 ? -EBADMSG : -EACCES;
            assert(rc == expected);
            if (rc) assert(!memcmp(&result, &empty, sizeof(result)));
        }
        regulatory_response(bytes, regulatory_version);
        bytes[4] = bytes[5] = 0;
        assert(!iwl9000_regulatory_parse(&nvm, bytes, length, regulatory_version, &result));
        assert(!memcmp(result.alpha2, "00", 2));
        bytes[4] = bytes[5] = 'Z';
        assert(iwl9000_regulatory_parse(&nvm, bytes, length, regulatory_version, &result) == -EBADMSG);
        bytes[4] = 'n'; bytes[5] = 'C';
        assert(iwl9000_regulatory_parse(&nvm, bytes, length, regulatory_version, &result) == -EBADMSG);
        regulatory_response(bytes, regulatory_version);
        bytes[7] = 0xff;
        assert(iwl9000_regulatory_parse(&nvm, bytes, length, regulatory_version, &result) == -EBADMSG);

        for (unsigned multisource = 0; multisource < 2; ++multisource) {
            reset_fixture();
            unsigned capability = IWM_UCODE_TLV_CAPA_LAR_SUPPORT;
            firmware.capabilities[capability / 32] |= 1u << (capability % 32);
            unsigned api = IWM_UCODE_TLV_API_WIFI_MCC_UPDATE;
            firmware.api[api / 32] &= ~(1u << (api % 32));
            if (multisource) firmware.api[api / 32] |= 1u << (api % 32);
            firmware.commands[mcc_command].opcode = IWM_MCC_UPDATE_CMD;
            firmware.commands[mcc_command].group = IWM_LONG_GROUP;
            firmware.commands[mcc_command].notification = regulatory_version;
            assert(!boot(&firmware));
            assert(!iwl9000_transport_start_commands(&fixture.transport, &firmware));
            fixture.make_reply = regulatory_reply;
            regulatory_multisource = multisource;
            assert(iwl9000_regulatory_load(&fixture.transport, &firmware, &nvm, &result) == -EINVAL);
            assert(!fixture.commands && !result.ready);
            fixture.transport.image_type = IWL9000_IMAGE_RUNTIME;
            assert(!iwl9000_regulatory_load(&fixture.transport, &firmware, &nvm, &result));
            assert(fixture.commands == 1 && result.ready && !memcmp(result.alpha2, "US", 2));
            fixture.reply_variant = 1;
            assert(iwl9000_regulatory_load(&fixture.transport, &firmware, &nvm, &result) == -EIO);
            assert(!memcmp(&result, &empty, sizeof(result)));
            fixture.reply_variant = 0;
            firmware.commands[mcc_command].notification = 8;
            assert(iwl9000_regulatory_load(&fixture.transport, &firmware, &nvm, &result) == -EOPNOTSUPP);
            assert(fixture.commands == 2 && !result.ready);
            nvm.lar_enabled = false;
            assert(!iwl9000_regulatory_load(&fixture.transport, &firmware, &nvm, &result));
            assert(result.ready && !memcmp(result.channels, nvm.channels, sizeof(result.channels)));
            assert(fixture.commands == 2);
            nvm.lar_enabled = true;
            assert(!iwl9000_transport_stop(&fixture.transport));
            assert(!iwl9000_transport_release(&fixture.transport));
        }
    }
    regulatory_version = 3;
    regulatory_multisource = true;
}

static struct iwl9000_scan scanner;
static struct iwl9000_scan *expected_scan;
static unsigned scan_reply_variant;
static unsigned scan_mcc_changes;
static bool scan_early_complete;

/** @brief Inject an unsolicited packet through real MQ ownership and framing.
 * @param f Live fixture. @param opcode Notification opcode. @param group Group.
 * @param data Borrowed payload. @param size Payload length within one RX page.
 */
static void inject_event(struct fixture *f, uint8_t opcode, uint8_t group, const void *data, uint32_t size)
{
    uint8_t bytes[IWL9000_PAGE_SIZE] = {0};
    uint32_t length = sizeof(struct iwm_cmd_header) + size;
    assert(size <= sizeof(bytes) - 8);
    memcpy(bytes, &length, sizeof(length));
    bytes[4] = opcode;
    bytes[5] = group;
    bytes[7] = 0x80;
    memcpy(bytes + 8, data, size);
    inject_rx(f, bytes, sizeof(bytes));
}

/** @brief Model the auxiliary station and every supported scan wire layout.
 * @param f Live fixture containing the complete production command bytes.
 */
static void scan_reply(struct fixture *f)
{
    const struct iwl9000_scan *scan = expected_scan;
    f->reply_size = 0;
    if (f->request[0] == IWM_SCD_QUEUE_CFG && !f->request[1]) {
        assert(f->request_size == 4 + sizeof(struct iwm_scd_txq_cfg_cmd));
        const uint8_t *command = f->request + 4;
        assert(!command[0] && command[1] == IWL9000_AUX_STA_ID && command[2] == IWM_MAX_TID_COUNT);
        assert(command[3] == IWM_DQA_AUX_QUEUE && command[4] == 1 && !command[5]);
        assert(command[6] == IWM_TX_FIFO_MCAST && command[7] == IWM_FRAME_LIMIT);
        assert(!iwl9000_get_le32(command + 8));
        memcpy(f->reply, command, 4);
        f->reply_size = 4;
        if (scan_reply_variant == 1) ++f->reply[1];
        if (scan_reply_variant == 2) f->reply_size = 3;
        if (scan_reply_variant == 3) f->reply_size = 5;
        if (scan_reply_variant == 4) f->reply_size = 0;
    } else if (f->request[0] == IWM_ADD_STA && f->request[1] == IWM_LONG_GROUP) {
        unsigned size = scan->station_version == 10 ? sizeof(struct iwm_add_sta_cmd) :
                                                     sizeof(struct iwm_add_sta_cmd_v7);
        assert(f->request[7] == scan->station_version);
        assert(f->request_size == 8 + size);
        struct iwm_add_sta_cmd station = {0};
        memcpy(&station, f->request + 8, size);
        assert(station.sta_id == IWL9000_AUX_STA_ID && station.tid_disable_tx == UINT16_MAX);
        assert(station.mac_id_n_color == IWM_FW_CMD_ID_AND_COLOR(IWM_MAC_INDEX_AUX, 0));
        assert(station.station_type == (scan->station_version == 10 ? IWM_STA_AUX_ACTIVITY : 0));
        unsigned queue = f->transport.command_queue == IWM_DQA_CMD_QUEUE ? IWM_DQA_AUX_QUEUE : IWM_AUX_QUEUE;
        assert(station.tfd_queue_msk == (1u << queue));
        uint32_t status = scan_reply_variant == 5 ? 2 : IWM_ADD_STA_SUCCESS;
        memcpy(f->reply, &status, sizeof(status));
        f->reply_size = scan_reply_variant == 6 ? 3 : sizeof(status);
    } else if (f->request[0] == IWM_SCAN_CFG_CMD && f->request[1] == IWM_LONG_GROUP) {
        /* Linux keeps the 9000-family payload at 36 bytes even when the
         * firmware advertises SCAN_CFG_CMD version 2 and scan request v8.
         */
        unsigned header = 36;
        assert(!f->request[7]);
        assert(f->request_size == 8 + header + scan->firmware->scan_channels);
        const uint8_t *command = f->request + 8;
        uint32_t flags = iwl9000_get_le32(command);
        unsigned count = flags >> 26;
        assert(count && count <= IWL9000_NVM_CHANNELS);
        assert(flags & IWM_SCAN_CONFIG_FLAG_SET_ALL_TIMES);
        assert(iwl9000_get_le32(command + 4) == scan->nvm->tx_antennas);
        assert(iwl9000_get_le32(command + 8) == scan->nvm->rx_antennas);
        assert(iwl9000_get_le32(command + 12) == 0x0fff0fffu);
        assert(!memcmp(command + header - 12, "\x0a\x6e\x2c\x5a", 4));
        assert(!memcmp(command + header - 8, scan->nvm->mac, 6));
        assert(command[header - 2] == IWL9000_AUX_STA_ID && command[header - 1] == 0x0f);
        for (unsigned i = 0, n = 0; i < IWL9000_NVM_CHANNELS; ++i) {
            if (!scan->profile->channels[i].enabled) continue;
            assert(n < count && command[header + n++] == scan->profile->channels[i].number);
        }
        for (unsigned i = count; i < scan->firmware->scan_channels; ++i) assert(!command[header + i]);
    } else if (f->request[0] == IWM_SCAN_REQ_UMAC && f->request[1] == IWM_LONG_GROUP) {
        unsigned base = scan->request_version == 8 ? 52 : scan->request_version == 7 ? 48 :
                        scan->request_version == 6 ? 44 : 36;
        const uint8_t *command = f->request + 8;
        assert(!iwl9000_get_le32(command) && !iwl9000_get_le32(command + 4));
        unsigned count = command[base - 3];
        assert(count && count <= scan->firmware->scan_channels);
        const uint8_t *tail = command + base + scan->firmware->scan_channels * 8;
        unsigned tail_size = scan->extended_tail ? sizeof(struct iwm_scan_req_umac_tail_v2) :
                                                  sizeof(struct iwm_scan_req_umac_tail_v1);
        assert(f->request_size == 8 + base + scan->firmware->scan_channels * 8 + tail_size);
        assert(!tail[0] && !tail[1] && tail[2] == 1);
        unsigned preq_size = scan->extended_tail ? sizeof(struct iwm_scan_probe_req) :
                                                  sizeof(struct iwm_scan_probe_req_v1);
        const struct iwm_ssid_ie *ssid = (const struct iwm_ssid_ie *)(tail + 12 + preq_size);
        assert(!ssid->id && ssid->len == scan->target.ssid_len);
        assert(!memcmp(ssid->ssid, scan->target.ssid, ssid->len));
        unsigned buf_offset = scan->extended_tail ? 20 : 16;
        const uint8_t *probe = tail + 12;
        assert(probe[2] == 26 && !probe[3]);
        assert(probe[buf_offset] == 0x40);
        assert(!memcmp(probe + buf_offset + 10, scan->nvm->mac, 6));
        for (unsigned i = 0; i < count; ++i) {
            const uint8_t *entry = command + base + i * 8;
            bool found = false;
            for (unsigned n = 0; n < IWL9000_NVM_CHANNELS; ++n) {
                const struct iwl9000_nvm_channel *channel = &scan->profile->channels[n];
                if (channel->number != entry[4]) continue;
                assert(channel->enabled);
                assert(!scan->target.frequency || scan->target.frequency == channel->frequency);
                bool active = scan->target.ssid_len && (channel->flags & IWM_NVM_CHANNEL_ACTIVE) &&
                              !(channel->flags & (IWM_NVM_CHANNEL_RADAR | IWM_NVM_CHANNEL_DFS));
                assert(iwl9000_get_le32(entry) == (uint32_t)active);
                /* Check the wire offsets independently of the driver's union. */
                assert(entry[5] == (scan->extended_tail ? (channel->number <= 14 ? 1 : 0) : 1));
                assert(entry[6] == (scan->extended_tail ? 1 : 0) && !entry[7]);
                found = true;
            }
            assert(found);
        }
        for (unsigned i = count * 8; i < scan->firmware->scan_channels * 8; ++i) assert(!command[base + i]);
        if (scan_early_complete) {
            const struct iwm_umac_scan_complete complete = {.status = IWM_SCAN_OFFLOAD_COMPLETED};
            inject_event(f, IWM_SCAN_COMPLETE_UMAC, 0, &complete, sizeof(complete));
        }
    } else if (f->request[0] == IWM_MCC_UPDATE_CMD && !f->request[1]) {
        assert(f->request_size == 4 + sizeof(struct iwm_mcc_update_cmd));
        uint16_t mcc;
        memcpy(&mcc, f->request + 4, sizeof(mcc));
        assert(mcc == scan->pending_mcc && f->request[6] == scan->pending_source);
        f->reply_size = regulatory_response(f->reply, 3);
        memcpy(f->reply + 4, &mcc, sizeof(mcc));
        for (unsigned i = 0; i < IWL9000_NVM_CHANNELS; ++i) {
            uint32_t flags = scan->nvm->channels[i].enabled ?
                             scan->nvm->channels[i].flags | IWM_NVM_CHANNEL_VALID : 0;
            memcpy(f->reply + 16 + i * 4, &flags, sizeof(flags));
        }
        if (scan_mcc_changes) {
            --scan_mcc_changes;
            const struct iwm_mcc_chub_notif changed = {.mcc = ('C' << 8) | 'N', .source_id = IWM_MCC_SOURCE_WIFI};
            inject_event(f, IWM_MCC_CHUB_UPDATE_CMD, 0, &changed, sizeof(changed));
        }
    } else {
        assert(f->request[0] == IWM_SCAN_ABORT_UMAC && f->request[1] == IWM_LONG_GROUP);
        assert(f->request_size == 8 + sizeof(struct iwm_umac_scan_abort));
        assert(!iwl9000_get_le32(f->request + 8) && !iwl9000_get_le32(f->request + 12));
    }
}

/** @brief Represent the four supported scan versions with fixed ABI metadata.
 * @param firmware Initial transport metadata. @param version Scan request ABI.
 * @param dqa Select firmware-managed scheduler setup. @param extended Extended tail.
 * @return Copied metadata with scan bits and explicit versions.
 */
static struct iwl9000_firmware scan_firmware(struct iwl9000_firmware firmware,
                                              uint8_t version, bool dqa, bool extended)
{
    const unsigned caps[] = {IWM_UCODE_TLV_CAPA_UMAC_SCAN, IWM_UCODE_TLV_CAPA_DS_PARAM_SET_IE_SUPPORT,
        IWM_UCODE_TLV_CAPA_LAR_SUPPORT, IWM_UCODE_TLV_CAPA_LAR_SUPPORT_V3};
    for (unsigned i = 0; i < sizeof(caps) / sizeof(caps[0]); ++i)
        firmware.capabilities[caps[i] / 32] |= 1u << (caps[i] % 32);
    if (dqa) firmware.capabilities[IWM_UCODE_TLV_CAPA_DQA_SUPPORT / 32] |= 1u << (IWM_UCODE_TLV_CAPA_DQA_SUPPORT % 32);
    if (version >= 7) firmware.api[1] |= 1u << (IWM_UCODE_TLV_API_ADAPTIVE_DWELL % 32);
    if (version >= 6) firmware.api[0] |= 1u << IWM_UCODE_TLV_API_STA_TYPE;
    if (version == 8) firmware.api[1] |= 1u << (IWM_UCODE_TLV_API_ADAPTIVE_DWELL_V2 % 32);
    if (extended) firmware.api[1] |= 1u << (IWM_UCODE_TLV_API_SCAN_EXT_CHAN_VER % 32);
    unsigned index = firmware.command_count++;
    firmware.commands[index].opcode = IWM_SCAN_REQ_UMAC;
    firmware.commands[index].group = IWM_LONG_GROUP;
    firmware.commands[index].command = version;
    index = firmware.command_count++;
    firmware.commands[index].opcode = IWM_SCAN_CFG_CMD;
    firmware.commands[index].group = IWM_LONG_GROUP;
    firmware.commands[index].command = version == 1 ? 1 : 2;
    firmware.scan_channels = 52;
    firmware.probe_limit = 512;
    return firmware;
}

/** @brief Create enabled active/passive/radar channels and a disabled neighbor.
 * @param nvm Writable fixed identity. @param profile Writable current permissions.
 */
static void scan_profile(struct iwl9000_nvm *nvm, struct iwl9000_regulatory *profile)
{
    memset(nvm, 0, sizeof(*nvm));
    memset(profile, 0, sizeof(*profile));
    memcpy(nvm->mac, "\x50\x3e\xaa\x0b\x12\x34", 6);
    nvm->sku = IWM_NVM_SKU_CAP_BAND_24GHZ | IWM_NVM_SKU_CAP_BAND_52GHZ;
    nvm->tx_antennas = nvm->rx_antennas = 1;
    profile->ready = true;
    profile->channels[0] = (struct iwl9000_nvm_channel){1, 2412, IWM_NVM_CHANNEL_ACTIVE, true};
    profile->channels[1] = (struct iwl9000_nvm_channel){6, 2437, 0, true};
    profile->channels[2] = (struct iwl9000_nvm_channel){52, 5260, IWM_NVM_CHANNEL_ACTIVE | IWM_NVM_CHANNEL_RADAR, true};
    profile->channels[3] = (struct iwl9000_nvm_channel){36, 5180, IWM_NVM_CHANNEL_ACTIVE, false};
    memcpy(nvm->channels, profile->channels, sizeof(nvm->channels));
    nvm->lar_enabled = true;
}

/** @brief Build a padded or unpadded beacon with binary SSID and opaque RSN IE.
 * @param bytes Writable RX-page payload. @param padding Hardware pad selector.
 * @return Exact MQ payload size.
 */
static uint32_t beacon_payload(uint8_t *bytes, bool padding)
{
    memset(bytes, 0, IWL9000_PAGE_SIZE);
    struct iwm_rx_mpdu_desc descriptor = {
        .mac_flags2 = padding ? IWM_RX_MPDU_MFLG2_PAD : 0,
        .status = IWM_RX_MPDU_RES_STATUS_CRC_OK | IWM_RX_MPDU_RES_STATUS_OVERRUN_OK,
        .v1 = {.channel = 1, .energy_a = 70, .energy_b = 42, .gp2_on_air_rise = 0xfedcba98},
    };
    uint8_t *frame = bytes + sizeof(descriptor);
    frame[0] = 0x80;
    memset(frame + 4, 0xff, 6);
    memcpy(frame + 10, "\x02\x12\x34\x56\x78\x9a", 6);
    memcpy(frame + 16, frame + 10, 6);
    uint8_t *body = frame + 24 + (padding ? 2 : 0);
    uint64_t tsf = UINT64_C(0x123456789abcdef0);
    memcpy(body, &tsf, sizeof(tsf));
    body[8] = 100;
    body[10] = 0x11;
    static const uint8_t ies[] = {0, 3, 'a', 0, 'b', 3, 1, 1, 48, 4, 1, 0, 0xaa, 0xbb};
    memcpy(body + 12, ies, sizeof(ies));
    descriptor.mpdu_len = 24 + (padding ? 2 : 0) + 12 + sizeof(ies);
    memcpy(bytes, &descriptor, sizeof(descriptor));
    return sizeof(descriptor) + descriptor.mpdu_len;
}

/** @brief Check unaligned descriptors, every truncation and malformed air frames. */
static void test_receive_bss(void)
{
    struct iwl9000_nvm nvm;
    struct iwl9000_regulatory profile;
    static struct iwl9000_bss result;
    static const struct iwl9000_bss empty;
    uint8_t bytes[IWL9000_PAGE_SIZE + 1], saved[IWL9000_PAGE_SIZE];
    scan_profile(&nvm, &profile);
    for (unsigned padded = 0; padded < 2; ++padded) {
        uint32_t size = beacon_payload(bytes + 1, padded);
        struct iwl9000_notification event = {.data = bytes + 1, .size = size, .opcode = IWM_REPLY_RX_MPDU_CMD};
        assert(iwl9000_receive_bss(&profile, &event, &result) == 1);
        assert(result.bss.network.frequency == 2412 && result.bss.signal_mbm == -4200);
        assert(result.bss.network.ssid_len == 3 && !memcmp(result.bss.network.ssid, "a\0b", 3));
        assert(result.bss.capability == 0x11 && result.bss.beacon_interval == 100);
        assert(result.tsf == UINT64_C(0x123456789abcdef0) && result.ie_size == 14);
        assert(result.system_time == 0xfedcba98);
        assert(result.ies[8] == 48 && result.ies[13] == 0xbb);
        struct iwm_rx_mpdu_desc original;
        memcpy(&original, bytes + 1, sizeof(original));
        for (unsigned code = 1; code < 16; ++code) {
            struct iwm_rx_mpdu_desc with_trailer = original;
            with_trailer.mac_flags1 = (uint8_t)(code << 4);
            unsigned trailer = (code << 4) >> IWM_RX_MPDU_MFLG1_MIC_CRC_LEN_SHIFT;
            with_trailer.mpdu_len += trailer;
            memcpy(bytes + 1, &with_trailer, sizeof(with_trailer));
            memset(bytes + 1 + size, 0xff, trailer);
            event.size = size + trailer;
            assert(iwl9000_receive_bss(&profile, &event, &result) == 1);
            assert(result.ie_size == 14 && result.ies[13] == 0xbb);
        }
        memcpy(bytes + 1, &original, sizeof(original));
        for (unsigned length = 0; length < size; ++length) {
            event.size = length;
            assert(iwl9000_receive_bss(&profile, &event, &result) == -EBADMSG);
            assert(!memcmp(&result, &empty, sizeof(result)));
        }
        event.size = size;
        memcpy(saved, bytes + 1, size);
        for (unsigned variant = 0; variant < 13; ++variant) {
            memcpy(bytes + 1, saved, size);
            struct iwm_rx_mpdu_desc *desc = (struct iwm_rx_mpdu_desc *)(bytes + 1);
            uint8_t *frame = bytes + 1 + sizeof(*desc);
            uint8_t *body = frame + 24 + (padded ? 2 : 0);
            if (variant == 0) desc->status &= ~IWM_RX_MPDU_RES_STATUS_CRC_OK;
            if (variant == 1) desc->status &= ~IWM_RX_MPDU_RES_STATUS_OVERRUN_OK;
            if (variant == 2) desc->v1.channel = 36;
            if (variant == 3) frame[0] = 0x08;
            if (variant == 4) frame[1] = 0x40;
            if (variant == 5) frame[22] = 1;
            if (variant == 6) frame[16] |= 1;
            if (variant == 7) body[13] = 33;
            if (variant == 8) body[19] = 6;
            if (variant == 9) body[20] = 0; /* Duplicate SSID. */
            if (variant == 10) body[8] = 0;
            if (variant == 11) desc->mac_flags2 |= IWM_RX_MPDU_MFLG2_AMSDU;
            if (variant == 12) body[21] = 255;
            int rc = iwl9000_receive_bss(&profile, &event, &result);
            assert(rc == (variant < 4 ? 0 : -EBADMSG));
            assert(!memcmp(&result, &empty, sizeof(result)));
        }
    }
}

/** @brief Exercise Ethernet encapsulation and checked From-DS MPDU conversion. */
static void test_data_frames(void)
{
    static const uint8_t station[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    static const uint8_t bssid[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
    static const uint8_t destination[6] = {0x02, 0x71, 0x72, 0x73, 0x74, 0x75};
    uint8_t ethernet[128] = {0}, mpdu[IWL9000_TX_FRAME_MAX], output[128];
    memcpy(ethernet, destination, 6);
    memcpy(ethernet + 6, station, 6);
    ethernet[12] = 0x08;
    ethernet[13] = 0x00;
    memcpy(ethernet + 14, "payload", 7);
    uint16_t mpdu_size = 99;
    assert(!iwl9000_ethernet_encapsulate(station, bssid, ethernet, 21,
                                          mpdu, sizeof(mpdu), &mpdu_size));
    assert(mpdu_size == 24 + 8 + 7);
    assert(mpdu[0] == 0x08 && mpdu[1] == 0x01);
    assert(!memcmp(mpdu + 4, bssid, 6));
    assert(!memcmp(mpdu + 10, station, 6));
    assert(!memcmp(mpdu + 16, destination, 6));
    assert(!memcmp(mpdu + 24, "\xaa\xaa\x03\x00\x00\x00\x08\x00payload", 15));
    mpdu_size = 99;
    assert(iwl9000_ethernet_encapsulate(station, bssid, ethernet, 21,
                                         mpdu, 31, &mpdu_size) == -EMSGSIZE);
    assert(!mpdu_size);
    assert(iwl9000_ethernet_encapsulate(station, bssid, ethernet, 13,
                                         mpdu, sizeof(mpdu), &mpdu_size) == -EINVAL);

    uint8_t payload[128] = {0};
    struct iwm_rx_mpdu_desc descriptor = {
        .status = IWM_RX_MPDU_RES_STATUS_CRC_OK | IWM_RX_MPDU_RES_STATUS_OVERRUN_OK,
    };
    uint8_t *frame = payload + sizeof(descriptor);
    frame[0] = 0x08;
    frame[1] = 0x02;
    memcpy(frame + 4, station, 6);
    memcpy(frame + 10, bssid, 6);
    memcpy(frame + 16, station, 6);
    frame[24] = 0xaa; frame[25] = 0xaa; frame[26] = 3;
    frame[30] = 8; frame[31] = 0;
    memcpy(frame + 32, "payload", 7);
    descriptor.mpdu_len = 39;
    memcpy(payload, &descriptor, sizeof(descriptor));
    struct iwl9000_notification event = {
        .data = payload, .size = sizeof(descriptor) + descriptor.mpdu_len,
        .opcode = IWM_REPLY_RX_MPDU_CMD,
    };
    uint32_t output_size = 0;
    memcpy(ethernet, station, 6);
    assert(iwl9000_mpdu_decapsulate(station, bssid, &event, output, sizeof(output), &output_size) == 1);
    assert(output_size == 21 && !memcmp(output, ethernet, output_size));
    assert(iwl9000_mpdu_decapsulate(station, bssid, &event, output, 20, &output_size) == -EMSGSIZE);
    assert(!output_size);

    descriptor.status &= (uint16_t)~IWM_RX_MPDU_RES_STATUS_CRC_OK;
    memcpy(payload, &descriptor, sizeof(descriptor));
    assert(iwl9000_mpdu_decapsulate(station, bssid, &event, output, sizeof(output), &output_size) == 0);
    assert(!output_size);
    descriptor.status |= IWM_RX_MPDU_RES_STATUS_CRC_OK;
    memcpy(payload, &descriptor, sizeof(descriptor));
    frame[10] ^= 2;
    assert(iwl9000_mpdu_decapsulate(station, bssid, &event, output, sizeof(output), &output_size) == 0);
    assert(!output_size);
    frame[10] ^= 2;
    frame[22] = 1;
    assert(iwl9000_mpdu_decapsulate(station, bssid, &event, output, sizeof(output), &output_size) == -EOPNOTSUPP);

    memset(payload, 0, sizeof(payload));
    memset(&descriptor, 0, sizeof(descriptor));
    descriptor.status = IWM_RX_MPDU_RES_STATUS_CRC_OK | IWM_RX_MPDU_RES_STATUS_OVERRUN_OK;
    descriptor.mac_flags2 = IWM_RX_MPDU_MFLG2_PAD;
    frame = payload + sizeof(descriptor);
    frame[0] = 0x88;
    frame[1] = 0x02;
    memcpy(frame + 4, station, 6);
    memcpy(frame + 10, bssid, 6);
    memcpy(frame + 16, station, 6);
    frame[26] = frame[27] = 0;
    frame[28] = 0xaa; frame[29] = 0xaa; frame[30] = 3;
    frame[34] = 8; frame[35] = 0;
    memcpy(frame + 36, "payload", 7);
    descriptor.mpdu_len = 43;
    memcpy(payload, &descriptor, sizeof(descriptor));
    event.data = payload;
    event.size = sizeof(descriptor) + descriptor.mpdu_len;
    assert(iwl9000_mpdu_decapsulate(station, bssid, &event, output, sizeof(output), &output_size) == 1);
    assert(output_size == 21 && !memcmp(output, ethernet, output_size));

    descriptor.mac_flags2 |= IWM_RX_MPDU_MFLG2_AMSDU;
    memcpy(payload, &descriptor, sizeof(descriptor));
    assert(iwl9000_mpdu_decapsulate(station, bssid, &event, output, sizeof(output), &output_size) == -EOPNOTSUPP);
    descriptor.mac_flags2 &= (uint8_t)~IWM_RX_MPDU_MFLG2_AMSDU;
    frame[24] = 0x80;
    memcpy(payload, &descriptor, sizeof(descriptor));
    assert(iwl9000_mpdu_decapsulate(station, bssid, &event, output, sizeof(output), &output_size) == -EOPNOTSUPP);

    frame[24] = 0;
    frame[1] |= 0x40;
    descriptor.status |= IWM_RX_MPDU_RES_STATUS_SEC_CCM_ENC;
    memcpy(payload, &descriptor, sizeof(descriptor));
    assert(iwl9000_mpdu_decapsulate(station, bssid, &event, output, sizeof(output), &output_size) == -EACCES);
    descriptor.status |= IWM_RX_MPDU_RES_STATUS_DEC_DONE | IWM_RX_MPDU_RES_STATUS_MIC_OK;
    memcpy(payload, &descriptor, sizeof(descriptor));
    assert(iwl9000_mpdu_decapsulate(station, bssid, &event, output, sizeof(output), &output_size) == -EACCES);
}

/** @brief Check LLC/OUI rules, all RX extent truncations and padding/trailer combinations. */
static void test_data_boundaries(void)
{
    static const uint8_t station[6] = {2, 1, 2, 3, 4, 5};
    static const uint8_t bssid[6] = {2, 6, 7, 8, 9, 10};
    uint8_t ethernet[2400] = {0}, mpdu[2400], output[2400], untouched[2400];
    memcpy(ethernet, station, 6);
    memcpy(ethernet + 6, station, 6);
    memset(ethernet + 14, 0x5a, 2304);
    memset(untouched, 0xa5, sizeof(untouched));
    uint16_t mpdu_size;
    for (unsigned length = 0; length < 14; ++length) {
        memcpy(mpdu, untouched, sizeof(mpdu));
        mpdu_size = 99;
        assert(iwl9000_ethernet_encapsulate(station, bssid, ethernet, length,
                                           mpdu, sizeof(mpdu), &mpdu_size) == -EINVAL);
        assert(!mpdu_size && !memcmp(mpdu, untouched, sizeof(mpdu)));
    }
    ethernet[12] = 8;
    assert(!iwl9000_ethernet_encapsulate(station, bssid, ethernet, 14 + 2296,
                                       mpdu, sizeof(mpdu), &mpdu_size));
    assert(mpdu_size == 24 + 2304);
    assert(iwl9000_ethernet_encapsulate(station, bssid, ethernet, 14 + 2297,
                                       mpdu, sizeof(mpdu), &mpdu_size) == -EMSGSIZE);
    assert(!mpdu_size);
    const uint16_t protocols[] = {0x0800, 0x86dd, 0x80f3, 0x8137};
    for (unsigned i = 0; i < sizeof(protocols) / sizeof(protocols[0]); ++i) {
        ethernet[12] = protocols[i] >> 8;
        ethernet[13] = protocols[i];
        assert(!iwl9000_ethernet_encapsulate(station, bssid, ethernet, 60,
                                           mpdu, sizeof(mpdu), &mpdu_size));
        assert(mpdu[29] == (i < 2 ? 0 : 0xf8));
    }
    ethernet[12] = 0;
    ethernet[13] = 3;
    assert(!iwl9000_ethernet_encapsulate(station, bssid, ethernet, 60,
                                       mpdu, sizeof(mpdu), &mpdu_size));
    assert(mpdu_size == 27 && !memcmp(mpdu + 24, ethernet + 14, 3));
    ethernet[13] = 47;
    memcpy(mpdu, untouched, sizeof(mpdu));
    assert(iwl9000_ethernet_encapsulate(station, bssid, ethernet, 60,
                                       mpdu, sizeof(mpdu), &mpdu_size) == -EBADMSG);
    assert(!mpdu_size && !memcmp(mpdu, untouched, sizeof(mpdu)));
    ethernet[12] = 5;
    ethernet[13] = 0xdd;
    assert(iwl9000_ethernet_encapsulate(station, bssid, ethernet, 60,
                                       mpdu, sizeof(mpdu), &mpdu_size) == -EINVAL);

    uint8_t storage[256];
    uint8_t *bytes = storage + 1;
    uint8_t *frame = bytes + sizeof(struct iwm_rx_mpdu_desc);
    uint32_t output_size;
    for (unsigned mode = 0; mode < 3; ++mode) {
        for (unsigned pad = 0; pad < 2; ++pad) {
            for (unsigned code = 0; code < 16; ++code) {
                memset(storage, 0, sizeof(storage));
                struct iwm_rx_mpdu_desc descriptor = {
                    .status = IWM_RX_MPDU_RES_STATUS_CRC_OK | IWM_RX_MPDU_RES_STATUS_OVERRUN_OK,
                    .mac_flags1 = (uint8_t)(code << 4),
                    .mac_flags2 = pad ? IWM_RX_MPDU_MFLG2_PAD : 0,
                };
                unsigned header = 24 + (mode ? 2 : 0) + (mode == 2 ? 4 : 0);
                unsigned trailer = (code << 4) >> IWM_RX_MPDU_MFLG1_MIC_CRC_LEN_SHIFT;
                frame[0] = mode ? 0x88 : 8;
                frame[1] = mode == 2 ? 0x82 : 2;
                memcpy(frame + 4, station, 6);
                memcpy(frame + 10, bssid, 6);
                memcpy(frame + 16, station, 6);
                uint8_t *body = frame + header + pad * 2;
                memcpy(body, "\xaa\xaa\x03\x00\x00\x00\x08\x00payload", 15);
                memset(body + 15, 0xfe, trailer);
                descriptor.mpdu_len = header + pad * 2 + 15 + trailer;
                memcpy(bytes, &descriptor, sizeof(descriptor));
                struct iwl9000_notification event = {
                    .data = bytes, .size = sizeof(descriptor) + descriptor.mpdu_len,
                    .opcode = IWM_REPLY_RX_MPDU_CMD,
                };
                assert(iwl9000_mpdu_decapsulate(station, bssid, &event, output,
                                               sizeof(output), &output_size) == 1);
                assert(output_size == 21 && output[12] == 8 && !output[13]);
                assert(!memcmp(output + 14, "payload", 7));
                uint32_t complete = event.size;
                for (unsigned size = 0; size < complete; ++size) {
                    event.size = size;
                    memcpy(output, untouched, sizeof(output));
                    output_size = 99;
                    assert(iwl9000_mpdu_decapsulate(station, bssid, &event, output,
                                                   sizeof(output), &output_size) == -EBADMSG);
                    assert(!output_size && !memcmp(output, untouched, sizeof(output)));
                }
                event.size = complete;
                assert(iwl9000_mpdu_decapsulate(station, bssid, &event, output,
                                               20, &output_size) == -EMSGSIZE);
                assert(!output_size && !memcmp(output, untouched, sizeof(output)));
                body[6] = 0x80;
                body[7] = 0xf3;
                assert(iwl9000_mpdu_decapsulate(station, bssid, &event, output,
                                               sizeof(output), &output_size) == 1);
                assert(output_size == 29 && !output[12] && output[13] == 15);
                body[5] = 0xf8;
                assert(iwl9000_mpdu_decapsulate(station, bssid, &event, output,
                                               sizeof(output), &output_size) == 1);
                assert(output_size == 21 && output[12] == 0x80 && output[13] == 0xf3);
            }
        }
    }
}

/** @brief Exercise scan layouts, early completion, abort and fail-closed admission.
 * @param base Synthetic boot metadata retained through each fixture.
 */
static void test_scans(struct iwl9000_firmware base)
{
    const uint8_t versions[] = {1, 6, 7, 8};
    struct iwl9000_nvm nvm;
    struct iwl9000_regulatory profile;
    uint8_t bytes[IWL9000_PAGE_SIZE];
    for (unsigned v = 0; v < sizeof(versions); ++v) {
        for (unsigned ext = 0; ext < 2; ++ext) {
            struct iwl9000_firmware firmware = scan_firmware(base, versions[v], v != 0, ext);
            for (unsigned variant = 0; variant < 10; ++variant) {
                reset_fixture();
                memset(&scanner, 0, sizeof(scanner));
                expected_scan = &scanner;
                scan_profile(&nvm, &profile);
                scan_reply_variant = variant < 7 ? variant : 0;
                if (!v && variant > 0 && variant < 5) continue;
                scan_early_complete = variant == 7;
                assert(!boot(&firmware));
                assert(!iwl9000_transport_start_commands(&fixture.transport, &firmware));
                fixture.transport.image_type = IWL9000_IMAGE_RUNTIME;
                fixture.make_reply = scan_reply;
                int rc = iwl9000_scan_initialize(&scanner, &fixture.transport, &firmware, &nvm, &profile);
                if ((variant > 0 && variant < 4) || variant == 5 || variant == 6) {
                    assert(rc == (variant == 5 ? -EIO : -EBADMSG));
                    assert(!scanner.configured);
                    if (variant == 5 || variant == 6) {
                        assert(fixture.transport.station_trace.valid);
                        assert(fixture.transport.station_trace.opcode == IWM_ADD_STA);
                        assert(fixture.transport.station_trace.group == IWM_LONG_GROUP);
                        assert(fixture.transport.station_trace.version == scanner.station_version);
                        assert(fixture.transport.station_trace.station_version == scanner.station_version);
                        assert(fixture.transport.station_trace.sta_id == IWL9000_AUX_STA_ID);
                        assert(fixture.transport.station_trace.raw_status ==
                               (variant == 5 ? 2u : IWM_ADD_STA_SUCCESS));
                    }
                } else {
                    assert(!rc && scanner.configured && !scanner.active);
                    struct net_wlan_target target = {0};
                    assert(iwl9000_scan_start(&scanner, &target, 0) == -EINVAL);
                    if (variant == 8) {
                        target.ssid_len = 3;
                        memcpy(target.ssid, "a\0b", 3);
                    }
                    if (variant == 9) target.frequency = 2437;
                    assert(!iwl9000_scan_start(&scanner, &target, 77));
                    assert(scanner.token == 77 && scanner.done == scan_early_complete);
                    if (!scan_early_complete) {
                        assert(iwl9000_scan_start(&scanner, &target, 78) == -EBUSY);
                        uint32_t length = beacon_payload(bytes, true);
                        inject_event(&fixture, IWM_REPLY_RX_MPDU_CMD, 0, bytes, length);
                        assert(iwl9000_transport_receive(&fixture.transport, 32) > 0);
                        assert(scanner.count == (variant == 9 ? 0u : 1u));
                        bytes[sizeof(struct iwm_rx_mpdu_desc) + 24 + 2 + 13] = 255;
                        inject_event(&fixture, IWM_REPLY_RX_MPDU_CMD, 0, bytes, length);
                        assert(iwl9000_transport_receive(&fixture.transport, 32) > 0);
                        assert(scanner.dropped == 1 && fixture.transport.state == IWL9000_TRANSPORT_ALIVE);
                        assert(!iwl9000_scan_abort(&scanner) && scanner.aborting && scanner.active);
                        assert(!iwl9000_scan_abort(&scanner));
                        const struct iwm_umac_scan_complete complete = {.status = IWM_SCAN_OFFLOAD_ABORTED};
                        inject_event(&fixture, IWM_SCAN_COMPLETE_UMAC, 0, &complete, sizeof(complete));
                        assert(iwl9000_transport_receive(&fixture.transport, 32) > 0);
                        assert(!scanner.active && scanner.done && scanner.error == -ECANCELED);
                    }
                    assert(!iwl9000_scan_check_timeout(&scanner));
                    scan_early_complete = false;
                    assert(!iwl9000_scan_start(&scanner, &target, 78));
                    const struct iwm_mcc_chub_notif mcc = {.mcc = ('C' << 8) | 'N', .source_id = IWM_MCC_SOURCE_WIFI};
                    inject_event(&fixture, IWM_MCC_CHUB_UPDATE_CMD, 0, &mcc, sizeof(mcc));
                    assert(iwl9000_transport_receive(&fixture.transport, 32) > 0);
                    assert(!profile.ready && !scanner.configured && scanner.regulatory_pending);
                    assert(!scanner.count);
                    assert(iwl9000_scan_refresh_regulatory(&scanner) == -EINPROGRESS);
                    const struct iwm_umac_scan_complete aborted = {.status = IWM_SCAN_OFFLOAD_ABORTED};
                    inject_event(&fixture, IWM_SCAN_COMPLETE_UMAC, 0, &aborted, sizeof(aborted));
                    assert(iwl9000_transport_receive(&fixture.transport, 32) > 0);
                    assert(scanner.error == -EAGAIN);
                    scan_mcc_changes = 3;
                    assert(iwl9000_scan_refresh_regulatory(&scanner) == -EAGAIN);
                    assert(!profile.ready && !scanner.configured && scanner.regulatory_pending);
                    assert(!iwl9000_scan_refresh_regulatory(&scanner));
                    assert(profile.ready && scanner.configured && !scanner.regulatory_pending);
                    assert(!memcmp(profile.alpha2, "CN", 2));
                    assert(!iwl9000_scan_start(&scanner, &target, 79));
                    fixture.clock = scanner.deadline_us;
                    assert(iwl9000_scan_check_timeout(&scanner) == -ETIMEDOUT);
                    assert(!scanner.active && scanner.done && fixture.transport.state == IWL9000_TRANSPORT_FAILED);
                    assert(iwl9000_scan_start(&scanner, &target, 80) == -ETIMEDOUT);
                }
                assert(!iwl9000_transport_stop(&fixture.transport));
                assert(!fixture.transport.enabled_queues);
                iwl9000_scan_detach(&scanner, &fixture.transport);
                assert(!fixture.transport.notification);
                assert(!iwl9000_transport_release(&fixture.transport));
            }
        }
    }
    scan_reply_variant = 0;
    scan_early_complete = false;
}

/** @brief Check real API-46 metadata, both channel bands and legacy completion IDs.
 * @param firmware Unmodified metadata parsed from the packaged firmware image.
 */
static void test_packaged_scans(const struct iwl9000_firmware *firmware)
{
    const uint32_t frequencies[] = {0, 2412, 5180};
    struct iwl9000_nvm nvm;
    struct iwl9000_regulatory profile;
    uint8_t bytes[IWL9000_PAGE_SIZE];
    for (unsigned i = 0; i < sizeof(frequencies) / sizeof(frequencies[0]); ++i) {
        reset_fixture();
        memset(&scanner, 0, sizeof(scanner));
        expected_scan = &scanner;
        scan_reply_variant = 0;
        scan_early_complete = false;
        scan_profile(&nvm, &profile);
        profile.channels[3].enabled = true;
        assert(!boot(firmware));
        assert(!iwl9000_transport_start_commands(&fixture.transport, firmware));
        fixture.transport.image_type = IWL9000_IMAGE_RUNTIME;
        fixture.make_reply = scan_reply;
        assert(!iwl9000_scan_initialize(&scanner, &fixture.transport, firmware, &nvm, &profile));
        assert(scanner.extended_tail == iwl9000_firmware_api(firmware, IWM_UCODE_TLV_API_SCAN_EXT_CHAN_VER));
        struct net_wlan_target target = {.frequency = frequencies[i]};
        if (target.frequency) {
            target.ssid_len = 3;
            memcpy(target.ssid, "a\0b", 3);
        }
        assert(!iwl9000_scan_start(&scanner, &target, 1));
        assert(scanner.active && !scanner.done);
        struct iwm_umac_scan_complete complete = {.status = IWM_SCAN_OFFLOAD_COMPLETED};
        /* The request is group 1, but firmware completion is legacy group 0. */
        inject_event(&fixture, IWM_SCAN_COMPLETE_UMAC, IWM_LONG_GROUP, &complete, sizeof(complete));
        assert(iwl9000_transport_receive(&fixture.transport, 32) > 0);
        assert(scanner.active && !scanner.done);
        uint32_t size = beacon_payload(bytes, false);
        if (target.frequency == 5180) {
            struct iwm_rx_mpdu_desc *descriptor = (struct iwm_rx_mpdu_desc *)bytes;
            descriptor->v1.channel = 36;
            bytes[sizeof(*descriptor) + 24 + 12 + 7] = 36;
        }
        inject_event(&fixture, IWM_REPLY_RX_MPDU_CMD, 0, bytes, size);
        inject_event(&fixture, IWM_SCAN_COMPLETE_UMAC, 0, &complete, sizeof(complete));
        assert(iwl9000_transport_receive(&fixture.transport, 32) > 0);
        assert(!scanner.active && scanner.done && !scanner.error && scanner.count == 1);
        assert(scanner.results[0].bss.network.frequency == (target.frequency ? target.frequency : 2412));
        fixture.clock = scanner.deadline_us + 1;
        assert(!iwl9000_scan_check_timeout(&scanner));
        assert(fixture.transport.state == IWL9000_TRANSPORT_ALIVE);

        assert(!iwl9000_scan_start(&scanner, &target, 2));
        assert(!scanner.count && !scanner.done);
        assert(!iwl9000_scan_abort(&scanner));
        complete.status = IWM_SCAN_OFFLOAD_ABORTED;
        inject_event(&fixture, IWM_SCAN_COMPLETE_UMAC, 0, &complete, sizeof(complete));
        assert(iwl9000_transport_receive(&fixture.transport, 32) > 0);
        assert(scanner.done && !scanner.active && !scanner.aborting && scanner.error == -ECANCELED);
        scan_early_complete = true;
        assert(!iwl9000_scan_start(&scanner, &target, 3));
        assert(scanner.done && !scanner.active && !scanner.error && scanner.token == 3);
        assert(!iwl9000_scan_check_timeout(&scanner));
        scan_early_complete = false;

        assert(!iwl9000_scan_start(&scanner, &target, 4));
        inject_event(&fixture, IWM_SCAN_COMPLETE_UMAC, 0, &complete, sizeof(complete) - 1);
        assert(iwl9000_transport_receive(&fixture.transport, 32) == -EBADMSG);
        assert(fixture.transport.state == IWL9000_TRANSPORT_FAILED);
        assert(!iwl9000_transport_stop(&fixture.transport));
        iwl9000_scan_detach(&scanner, &fixture.transport);
        assert(!iwl9000_transport_release(&fixture.transport));
    }
    puts("API-46 fixture: packaged scan metadata, 2.4/5 GHz channel bytes, completion, abort and truncation passed");
}

/** @brief Check beacon negotiation, management builders and response boundaries. */
static void test_mlme(void)
{
    const uint8_t mac[6] = {2, 6, 7, 8, 9, 10};
    struct iwl9000_bss bss = {
        .bss = {.network = {.frequency = 2412, .bssid = {2, 1, 2, 3, 4, 5},
                             .ssid_len = 3, .ssid = {'a', 0, 'b'}},
                .beacon_interval = 100, .capability = 0x421},
        .tsf = 1234, .system_time = 5678,
    };
    const uint8_t ies[] = {1, 8, 0x82, 0x84, 11, 22, 12, 18, 24, 36,
                          50, 4, 48, 72, 96, 108, 5, 4, 1, 3, 0, 0, 42, 1, 2};
    memcpy(bss.ies, ies, sizeof(ies));
    bss.ie_size = sizeof(ies);
    struct iwl9000_peer peer, empty = {0};
    assert(!iwl9000_peer_parse(&bss, &peer));
    assert(peer.rates == 0xfff && peer.basic_rates == 3 && peer.dtim_period == 3 && peer.dtim_count == 1);
    assert(peer.short_preamble && peer.short_slot && peer.protection);
    assert(peer.tsf == 1234 && peer.system_time == 5678);
    for (unsigned size = 0; size < sizeof(ies); ++size) {
        bss.ie_size = size;
        int rc = iwl9000_peer_parse(&bss, &peer);
        if (size == 10 || size == 16 || size == 22) assert(!rc);
        else assert(rc == -EBADMSG && !memcmp(&peer, &empty, sizeof(peer)));
    }
    bss.ie_size = sizeof(ies);
    bss.ies[2] = 0xff;
    assert(iwl9000_peer_parse(&bss, &peer) == -EOPNOTSUPP);
    bss.ies[2] = 0x82;
    bss.bss.network.frequency = 5260;
    assert(iwl9000_peer_parse(&bss, &peer) == -EOPNOTSUPP);
    bss.bss.network.frequency = 2412;
    bss.ies[19] = 0;
    assert(iwl9000_peer_parse(&bss, &peer) == -EBADMSG);
    memcpy(bss.ies, ies, sizeof(ies));
    assert(!iwl9000_peer_parse(&bss, &peer));

    uint8_t output[128], untouched[128];
    memset(untouched, 0xa5, sizeof(untouched));
    uint16_t length;
    for (unsigned capacity = 0; capacity < 30; ++capacity) {
        memcpy(output, untouched, sizeof(output));
        assert(iwl9000_mlme_authenticate(mac, &peer, output, capacity, &length) == -EMSGSIZE);
        assert(!length && !memcmp(output, untouched, sizeof(output)));
    }
    assert(!iwl9000_mlme_authenticate(mac, &peer, output, sizeof(output), &length));
    assert(length == 30 && output[0] == 0xb0 && output[26] == 1);
    assert(!memcmp(output + 4, peer.bss.network.bssid, 6) && !memcmp(output + 10, mac, 6));
    assert(!iwl9000_mlme_associate(mac, &peer, output, sizeof(output), &length));
    assert(length == 49 && !output[0] && output[24] == 0x21 && output[25] == 4);
    assert(output[29] == 3 && !memcmp(output + 30, "a\0b", 3));
    assert(!memcmp(output + 33, ies, 16));
    memcpy(output, untouched, sizeof(output));
    assert(iwl9000_mlme_associate(mac, &peer, output, 48, &length) == -EMSGSIZE);
    assert(!length && !memcmp(output, untouched, sizeof(output)));
    peer.bss.capability |= 0x10;
    assert(iwl9000_mlme_associate(mac, &peer, output, sizeof(output), &length) == -EACCES);
    assert(!length && !memcmp(output, untouched, sizeof(output)));
    peer.bss.capability &= (uint16_t)~0x10u;
    assert(!iwl9000_mlme_disconnect(mac, &peer, 3, output, sizeof(output), &length));
    assert(length == 26 && output[0] == 0xc0 && output[24] == 3 && !output[25]);

    uint8_t storage[256];
    uint8_t *bytes = storage + 1;
    uint8_t *frame = bytes + sizeof(struct iwm_rx_mpdu_desc);
    struct iwl9000_mlme_response response, no_response = {0};
    for (unsigned mode = 0; mode < 4; ++mode) {
        for (unsigned pad = 0; pad < 2; ++pad) {
            for (unsigned trailer = 0; trailer < 16; ++trailer) {
                memset(storage, 0, sizeof(storage));
                struct iwm_rx_mpdu_desc descriptor = {
                    .status = IWM_RX_MPDU_RES_STATUS_CRC_OK | IWM_RX_MPDU_RES_STATUS_OVERRUN_OK,
                    .mac_flags2 = pad ? IWM_RX_MPDU_MFLG2_PAD : 0,
                    .mac_flags1 = trailer << 4, .v1 = {.channel = 1},
                };
                frame[0] = mode == 0 ? 0xb0 : mode == 1 ? 0x10 : mode == 2 ? 0xc0 : 0xa0;
                memcpy(frame + 4, mac, 6);
                memcpy(frame + 10, peer.bss.network.bssid, 6);
                memcpy(frame + 16, peer.bss.network.bssid, 6);
                uint8_t *body = frame + 24 + pad * 2;
                unsigned size = mode == 0 ? 6 : mode == 1 ? 22 : 2;
                if (!mode) body[2] = 2;
                else if (mode == 1) {
                    body[4] = 0xd7;
                    body[5] = 0xc7;
                    memcpy(body + 6, ies, 16);
                } else body[0] = 3;
                memset(body + size, 0xfe, trailer * 2);
                descriptor.mpdu_len = 24 + pad * 2 + size + trailer * 2;
                memcpy(bytes, &descriptor, sizeof(descriptor));
                struct iwl9000_notification event = {
                    .data = bytes, .size = sizeof(descriptor) + descriptor.mpdu_len,
                    .opcode = IWM_REPLY_RX_MPDU_CMD,
                };
                assert(iwl9000_mlme_receive(mac, &peer, &event, &response) == 1);
                assert(response.type == (!mode ? IWL9000_MLME_AUTHENTICATED : mode == 1 ?
                                         IWL9000_MLME_ASSOCIATED : IWL9000_MLME_DISCONNECTED));
                if (mode == 1) assert(response.aid == 2007 && response.rates == 0xfff);
                uint32_t complete = event.size;
                for (unsigned extent = 0; extent < complete; ++extent) {
                    event.size = extent;
                    assert(iwl9000_mlme_receive(mac, &peer, &event, &response) == -EBADMSG);
                    assert(!memcmp(&response, &no_response, sizeof(response)));
                }
                event.size = complete;
                frame[10] ^= 2;
                assert(!iwl9000_mlme_receive(mac, &peer, &event, &response));
                frame[10] ^= 2;
                frame[1] |= 0x40;
                assert(iwl9000_mlme_receive(mac, &peer, &event, &response) == -EBADMSG);
                frame[1] = 0;
                if (mode == 1) {
                    body[4] = body[5] = 0;
                    assert(iwl9000_mlme_receive(mac, &peer, &event, &response) == -EBADMSG);
                }
            }
        }
    }
}

static struct iwl9000_context station_context;
static struct iwl9000_context *expected_context = &station_context;
static unsigned context_failure, context_variant;
static bool context_early;
static struct iwm_lq_cmd last_rate_command;
static struct iwm_mac_ctx_cmd last_mac_command;
static unsigned rate_command_count;

/** @brief Emit one checked or deliberately malformed time-event notification.
 * @param f Live fixture. @param actions START/END bits. @param uid Firmware identity.
 * @param status Whether firmware scheduled the event.
 */
static void context_event(struct fixture *f, uint32_t actions, uint32_t uid, uint32_t status)
{
    const struct iwm_time_event_notif event = {
        .id_and_color = IWM_FW_CMD_ID_AND_COLOR(0u, expected_context->color),
        .unique_id = uid, .action = actions, .status = status,
    };
    inject_event(f, IWM_TIME_EVENT_NOTIFICATION, 0, &event, sizeof(event));
}

/** @brief Verify production station-context payloads before acknowledging them.
 * @param f Live PCI fixture with one serialized command.
 */
static void context_reply(struct fixture *f)
{
    const struct iwl9000_context *context = expected_context;
    const struct iwl9000_peer *peer = &context->peer;
    f->reply_size = 0;
    f->reply_variant = f->commands == context_failure ? 1 : 0;
    if (f->reply_variant) return;
    bool wide_station = f->request[0] == IWM_ADD_STA;
    if (wide_station) {
        assert(f->request[1] == IWM_LONG_GROUP);
        assert(f->request[7] == context->station_version);
    } else {
        assert(!f->request[1]);
    }
    uint32_t header_size = wide_station ? sizeof(struct iwm_cmd_header_wide) :
                                         sizeof(struct iwm_cmd_header);
    const uint8_t *data = f->request + header_size;
    uint32_t size = f->request_size - header_size;
    switch (f->request[0]) {
    case IWM_SCD_QUEUE_CFG: {
        struct iwm_scd_txq_cfg_cmd command;
        assert(size == sizeof(command));
        memcpy(&command, data, sizeof(command));
        assert(!command.sta_id && command.tid == IWM_MAX_TID_COUNT);
        assert(command.scd_queue == IWM_DQA_MIN_MGMT_QUEUE && command.enable);
        assert(command.tx_fifo == IWM_TX_FIFO_BE);
        memcpy(f->reply, data, 4);
        f->reply_size = 4;
        break;
    }
    case IWM_PHY_CONTEXT_CMD: {
        bool extended = iwl9000_firmware_capability(context->firmware, IWM_UCODE_TLV_CAPA_ULTRA_HB_CHANNELS);
        assert(size == (extended ? 40u : 36u));
        assert(iwl9000_get_le32(data) == IWM_FW_CMD_ID_AND_COLOR(0u, context->color));
        uint32_t channel = extended ? iwl9000_get_le32(data + 16) : data[17];
        uint8_t band = data[extended ? 20 : 16];
        if (peer->bss.network.frequency == 5180)
            assert(channel == 36 && band == IWM_PHY_BAND_5);
        else
            assert(channel == 1 && band == IWM_PHY_BAND_24);
        assert(!data[extended ? 21 : 18] && !data[extended ? 22 : 19]);
        if (extended) assert(!data[23]);
        unsigned tail = extended ? 24 : 20;
        assert(iwl9000_get_le32(data + tail) == 1);
        assert(iwl9000_get_le32(data + tail + 4) ==
               (1u << IWM_PHY_RX_CHAIN_VALID_POS | 1u << IWM_PHY_RX_CHAIN_CNT_POS |
                1u << IWM_PHY_RX_CHAIN_MIMO_CNT_POS));
        assert(!iwl9000_get_le32(data + tail + 8) && !iwl9000_get_le32(data + tail + 12));
        break;
    }
    case IWM_MAC_CONTEXT_CMD: {
        struct iwm_mac_ctx_cmd command;
        assert(size == sizeof(command));
        memcpy(&command, data, sizeof(command));
        assert(command.id_and_color == IWM_FW_CMD_ID_AND_COLOR(0u, context->color));
        assert(!memcmp(command.node_addr, context->nvm->mac, 6));
        assert(!memcmp(command.bssid_addr, peer->bss.network.bssid, 6));
        last_mac_command = command;
        if (context->mac_version == 4)
            assert(!command.sta.bi_reciprocal && !command.sta.dtim_reciprocal);
        else
            assert(command.sta.bi_reciprocal == iwm_reciprocal(peer->bss.beacon_interval));
        if (command.sta.is_assoc) {
            uint64_t offset = (uint64_t)peer->dtim_count * peer->bss.beacon_interval * 1024;
            assert(command.sta.assoc_id == peer->aid);
            assert(command.sta.dtim_time == peer->system_time + (uint32_t)offset);
            assert(command.sta.dtim_tsf == peer->tsf + offset);
        }
        break;
    }
    case IWM_BINDING_CONTEXT_CMD: {
        assert(size == (context->binding_version == 2 ? sizeof(struct iwm_binding_cmd) :
                                                       sizeof(struct iwm_binding_cmd_v1)));
        struct iwm_binding_cmd command = {0};
        memcpy(&command, data, size);
        assert(command.id_and_color == IWM_FW_CMD_ID_AND_COLOR(0u, context->color));
        assert(command.macs[0] == command.phy && command.macs[1] == IWM_FW_CTXT_INVALID);
        uint32_t status = context_variant == 4;
        memcpy(f->reply, &status, sizeof(status));
        f->reply_size = context_variant == 3 ? 3 : sizeof(status);
        break;
    }
    case IWM_ADD_STA: {
        struct iwm_add_sta_cmd command = {0};
        assert(size == (context->station_version == 10 ? sizeof(command) :
                                                      sizeof(struct iwm_add_sta_cmd_v7)));
        memcpy(&command, data, size);
        assert(!command.sta_id && command.tid_disable_tx == UINT16_MAX);
        assert(command.mac_id_n_color == IWM_FW_CMD_ID_AND_COLOR(0u, context->color));
        assert(command.tfd_queue_msk == (1u << context->queue));
        if (!command.add_modify) assert(!memcmp(command.addr, peer->bss.network.bssid, 6));
        uint32_t status = context_variant == 2 ? 2 : IWM_ADD_STA_SUCCESS;
        memcpy(f->reply, &status, sizeof(status));
        f->reply_size = context_variant == 1 ? 3 : sizeof(status);
        break;
    }
    case IWM_LQ_CMD: {
        struct iwm_lq_cmd command;
        assert(size == sizeof(command));
        memcpy(&command, data, size);
        assert(!command.sta_id && command.single_stream_ant_msk == 1);
        last_rate_command = command;
        ++rate_command_count;
        break;
    }
    case IWM_TIME_EVENT_CMD: {
        struct iwm_time_event_cmd command;
        assert(size == sizeof(command));
        memcpy(&command, data, size);
        bool add = command.action == IWM_FW_CTXT_ACTION_ADD;
        assert(command.id == (add ? IWM_TE_BSS_STA_AGGRESSIVE_ASSOC : 0x12345678));
        struct iwm_time_event_resp response = {
            .status = 1,
            .id_and_color = command.id_and_color, .id = IWM_TE_BSS_STA_AGGRESSIVE_ASSOC,
            .unique_id = 0x12345678,
        };
        if (context_variant == 5) ++response.id_and_color;
        if (context_variant == 6) ++response.id;
        if (context_variant == 7) response.status = 0;
        if (context_variant == 14) response.status = 2;
        if (context_variant == 15) response.status = 3;
        memcpy(f->reply, &response, sizeof(response));
        f->reply_size = sizeof(response);
        if (add && context_early) {
            context_event(f, IWM_TE_V2_NOTIF_HOST_EVENT_START,
                          context_variant == 8 ? 99 : response.unique_id, context_variant != 9);
            if (context_variant == 10)
                context_event(f, IWM_TE_V2_NOTIF_HOST_EVENT_END, response.unique_id, 1);
        }
        break;
    }
    case IWM_MCAST_FILTER_CMD: {
        struct iwm_mcast_filter_cmd command;
        assert(size == sizeof(command));
        memcpy(&command, data, size);
        assert(command.pass_all && !command.count && !memcmp(command.bssid, peer->bss.network.bssid, 6));
        break;
    }
    case IWM_POWER_TABLE_CMD:
        assert(size == sizeof(struct iwm_device_power_cmd));
        break;
    case IWM_MAC_PM_POWER_TABLE: {
        struct iwm_mac_power_cmd command;
        assert(size == sizeof(command));
        memcpy(&command, data, size);
        uint64_t seconds = ((uint64_t)peer->bss.beacon_interval * peer->dtim_period * 3072 + 999999) / 1000000;
        assert(command.keep_alive_seconds == (seconds < 25 ? 25 : seconds));
        break;
    }
    case IWM_TIME_QUOTA_CMD:
        assert(size == (context->quota_version == 2 ? sizeof(struct iwm_time_quota_cmd) :
                                                    sizeof(struct iwm_time_quota_cmd_v1)));
        assert(iwl9000_get_le32(data) == IWM_FW_CMD_ID_AND_COLOR(0u, context->color));
        break;
    case IWM_TXPATH_FLUSH: {
        struct iwm_tx_path_flush_cmd_v1 command;
        assert(size == sizeof(command));
        memcpy(&command, data, size);
        assert(command.queues_ctl == (1u << context->queue) && command.flush_ctl == IWM_DUMP_TX_FIFO_FLUSH);
        break;
    }
    case IWM_REMOVE_STA:
        assert(size == sizeof(struct iwm_rm_sta_cmd) && !data[0]);
        break;
    default:
        assert(!"unexpected station context command");
    }
}

/** @brief Exercise station resources, early notifications and every command error.
 * @param base Checked-shape boot firmware, copied for each negotiated layout.
 */
static void test_context(struct iwl9000_firmware base)
{
    for (unsigned layout = 0; layout < 4; ++layout) {
        bool modern = layout & 1u;
        struct iwl9000_firmware firmware = base;
        if (layout >= 2)
            firmware.capabilities[IWM_UCODE_TLV_CAPA_ULTRA_HB_CHANNELS / 32] |=
                1u << (IWM_UCODE_TLV_CAPA_ULTRA_HB_CHANNELS % 32);
        if (modern) {
            firmware.capabilities[IWM_UCODE_TLV_CAPA_DQA_SUPPORT / 32] |= 1u << (IWM_UCODE_TLV_CAPA_DQA_SUPPORT % 32);
            firmware.api[IWM_UCODE_TLV_API_STA_TYPE / 32] |= 1u << (IWM_UCODE_TLV_API_STA_TYPE % 32);
            firmware.api[IWM_UCODE_TLV_API_QUOTA_LOW_LATENCY / 32] |= 1u << (IWM_UCODE_TLV_API_QUOTA_LOW_LATENCY % 32);
        }
        unsigned index = firmware.command_count++;
        firmware.commands[index].group = IWM_LONG_GROUP;
        firmware.commands[index].opcode = IWM_MAC_CONTEXT_CMD;
        firmware.commands[index].command = modern ? 4 : 1;
        index = firmware.command_count++;
        firmware.commands[index].group = IWM_LONG_GROUP;
        firmware.commands[index].opcode = IWM_PHY_CONTEXT_CMD;
        firmware.commands[index].command = modern ? 2 : 1;
        unsigned total_commands = 0;
        for (unsigned variant = 0; variant <= total_commands + 15; ++variant) {
            reset_fixture();
            memset(&station_context, 0, sizeof(station_context));
            struct iwl9000_nvm nvm;
            struct iwl9000_regulatory profile;
            scan_profile(&nvm, &profile);
            struct iwl9000_peer peer = {
                .bss = {.network = {.frequency = 2412, .bssid = {2, 1, 2, 3, 4, 5},
                                     .ssid_len = 3, .ssid = {'a', 0, 'b'}},
                        .beacon_interval = UINT16_MAX},
                .tsf = UINT64_C(0x1234567800000000), .system_time = 0xfedcba98,
                .rates = 0xfff, .basic_rates = 0x151,
                .dtim_period = 255, .dtim_count = 254, .short_slot = true,
            };
            context_failure = variant <= total_commands ? variant : 0;
            context_variant = variant > total_commands ? variant - total_commands : 0;
            context_early = context_variant != 11;
            assert(!boot(&firmware));
            assert(!iwl9000_transport_start_commands(&fixture.transport, &firmware));
            fixture.transport.image_type = IWL9000_IMAGE_RUNTIME;
            fixture.make_reply = context_reply;
            int rc = iwl9000_context_initialize(&station_context, &fixture.transport, &firmware, &nvm, &profile);
            if (!rc) {
                assert(iwl9000_context_initialize(&station_context, &fixture.transport, &firmware, &nvm, &profile) == -EALREADY);
                assert(iwl9000_context_associate(&station_context, &peer) == -EINVAL);
            profile.ready = false;
                assert(iwl9000_context_open(&station_context, &peer) == -EACCES);
                profile.ready = true;
                rc = iwl9000_context_open(&station_context, &peer);
            }
            if (!rc && context_variant == 9) {
                assert(station_context.time_event_error == -EBUSY);
                assert(!station_context.time_event_started && !station_context.time_event_active);
                assert(fixture.transport.state == IWL9000_TRANSPORT_ALIVE);
                rc = iwl9000_context_close(&station_context);
            } else if (!rc) {
                assert(station_context.phy_active && station_context.mac_active && station_context.bound && station_context.station_active);
                assert(iwl9000_context_open(&station_context, &peer) == -EBUSY);
                if (!context_early) {
                    context_event(&fixture, IWM_TE_V2_NOTIF_HOST_EVENT_START, station_context.time_event_id + 1, 1);
                    assert(iwl9000_transport_receive(&fixture.transport, 32) > 0 && !station_context.time_event_started);
                    context_event(&fixture, IWM_TE_V2_NOTIF_HOST_EVENT_START, station_context.time_event_id, 1);
                    assert(iwl9000_transport_receive(&fixture.transport, 32) > 0 && station_context.time_event_started);
                }
                if (context_variant == 10) assert(station_context.time_event_ended && !station_context.time_event_active);
                peer.aid = 2007;
                rc = iwl9000_context_associate(&station_context, &peer);
            }
            if (!rc && context_variant != 9) {
                assert(station_context.associated && !station_context.time_event_active);
                assert(iwl9000_context_associate(&station_context, &peer) == -EALREADY);
                if (context_variant == 12 || context_variant == 13) {
                    uint8_t frame[24] = {0};
                    assert(!iwl9000_transport_transmit(&fixture.transport, station_context.queue, frame, sizeof(frame)));
                    if (context_variant == 12)
                        inject_tx_completion(station_context.queue, 0, 1, IWM_TX_STATUS_SUCCESS);
                }
                rc = iwl9000_context_close(&station_context);
            }
            int expected = 0;
            if (context_failure || context_variant == 2 || context_variant == 4)
                expected = -EIO;
            else if (context_variant == 1 || context_variant == 3 || context_variant == 5 ||
                     context_variant == 6 || context_variant == 8)
                expected = -EBADMSG;
            else if (context_variant == 13)
                expected = -ETIMEDOUT;
            assert(rc == expected);
            if (fixture.transport.station_trace.valid) {
                assert(fixture.transport.station_trace.opcode == IWM_ADD_STA);
                assert(fixture.transport.station_trace.group == IWM_LONG_GROUP);
                assert(fixture.transport.station_trace.version == station_context.station_version);
                assert(fixture.transport.station_trace.station_version == station_context.station_version);
                assert(fixture.transport.station_trace.sta_id == IWL9000_AP_STA_ID);
                assert(fixture.transport.station_trace.status_mask == IWM_ADD_STA_STATUS_MASK);
                assert(fixture.transport.station_trace.expected_status == IWM_ADD_STA_SUCCESS);
            }
            if (!variant) total_commands = fixture.commands;
            if (!rc) {
                assert(!station_context.phy_active && !station_context.mac_active && !station_context.bound &&
                       !station_context.station_active && !station_context.associated);
                unsigned commands = fixture.commands;
                assert(!iwl9000_context_close(&station_context) && fixture.commands == commands);
            } else if (station_context.ready) {
                assert(fixture.transport.state == IWL9000_TRANSPORT_FAILED);
            }
            assert(!iwl9000_transport_stop(&fixture.transport));
            iwl9000_context_detach(&station_context);
            assert(!station_context.ready && !fixture.transport.notification);
            assert(!iwl9000_transport_release(&fixture.transport));
        }
    }
    context_failure = context_variant = 0;
}

/** @brief Run unmodified packaged API-46 metadata through station setup.
 * @param firmware Actual parsed image retained through the emulated commands.
 * Covers both bands, complete association and teardown, and rejects unknown
 * PHY command versions before queue admission. Firmware replies are simulated.
 */
static void test_packaged_context(const struct iwl9000_firmware *firmware)
{
    context_failure = context_variant = 0;
    context_early = true;
    for (unsigned band = 0; band < 2; ++band) {
        reset_fixture();
        memset(&station_context, 0, sizeof(station_context));
        struct iwl9000_nvm nvm;
        struct iwl9000_regulatory profile;
        scan_profile(&nvm, &profile);
        profile.channels[3].enabled = true;
        const struct iwl9000_peer peer = {
            .bss = {.network = {.frequency = band ? 5180 : 2412,
                                 .bssid = {2, 1, 2, 3, 4, 5}, .ssid_len = 4, .ssid = {'t', 'e', 's', 't'}},
                    .beacon_interval = 100},
            .rates = band ? 0xff0 : 0xfff, .basic_rates = band ? 0x150 : 0x151,
            .dtim_period = 3, .short_slot = true,
        };
        assert(!boot(firmware));
        assert(!iwl9000_transport_start_commands(&fixture.transport, firmware));
        fixture.transport.image_type = IWL9000_IMAGE_RUNTIME;
        fixture.make_reply = context_reply;
        assert(!iwl9000_context_initialize(&station_context, &fixture.transport, firmware, &nvm, &profile));
        assert(!iwl9000_context_open(&station_context, &peer));
        struct iwl9000_peer associated = peer;
        associated.aid = 1;
        assert(!iwl9000_context_associate(&station_context, &associated));
        assert(station_context.associated);
        assert(!iwl9000_context_close(&station_context));
        assert(!iwl9000_transport_stop(&fixture.transport));
        iwl9000_context_detach(&station_context);
        assert(!iwl9000_transport_release(&fixture.transport));
    }
    struct iwl9000_firmware unsupported = *firmware;
    for (unsigned i = 0; i < unsupported.command_count; ++i)
        if (unsupported.commands[i].group == IWM_LONG_GROUP &&
            unsupported.commands[i].opcode == IWM_PHY_CONTEXT_CMD)
            unsupported.commands[i].command = 3;
    reset_fixture();
    memset(&station_context, 0, sizeof(station_context));
    struct iwl9000_nvm nvm;
    struct iwl9000_regulatory profile;
    scan_profile(&nvm, &profile);
    assert(!boot(&unsupported));
    assert(!iwl9000_transport_start_commands(&fixture.transport, &unsupported));
    unsigned commands = fixture.commands;
    assert(iwl9000_context_initialize(&station_context, &fixture.transport, &unsupported, &nvm, &profile) == -EOPNOTSUPP);
    assert(fixture.commands == commands && !station_context.ready);
    assert(!iwl9000_transport_stop(&fixture.transport));
    assert(!iwl9000_transport_release(&fixture.transport));
    puts("API-46 fixture: packaged station metadata, 2.4/5 GHz contexts and unsupported PHY version passed");
}

/** @brief Exercise negotiated retry rates and basic-rate management/group TX.
 * @param base Checked firmware copied for both scheduler layouts.
 * Detects a stale pre-association rate set, numeric CCK/OFDM ordering errors,
 * unreachable final fallbacks and management frames using the data rate table.
 */
static void test_context_rate_policy(struct iwl9000_firmware base)
{
    static const struct {
        uint32_t frequency;
        uint16_t rates, basic;
        uint32_t cck_ack, ofdm_ack, basic_rate;
        uint32_t retry[IWM_LQ_MAX_RETRY_NUM];
    } cases[] = {
        {2412, 0xfff, 0x151, 1, 0x15, 10 | IWM_RATE_MCS_CCK_MSK,
         {3, 1, 11, 9, 7, 5, 110 | IWM_RATE_MCS_CCK_MSK, 15, 13,
          55 | IWM_RATE_MCS_CCK_MSK, 20 | IWM_RATE_MCS_CCK_MSK,
          10 | IWM_RATE_MCS_CCK_MSK, 10 | IWM_RATE_MCS_CCK_MSK,
          10 | IWM_RATE_MCS_CCK_MSK, 10 | IWM_RATE_MCS_CCK_MSK,
          10 | IWM_RATE_MCS_CCK_MSK}},
        {5180, 0xff0, 0x150, 0, 0x15, 13,
         {3, 1, 11, 9, 7, 5, 15, 13, 13, 13, 13, 13, 13, 13, 13, 13}},
        {2412, 0x38, 0x18, 15, 1, 13,
         {110 | IWM_RATE_MCS_CCK_MSK, 15, 13, 13, 13, 13, 13, 13,
          13, 13, 13, 13, 13, 13, 13, 13}},
        {2412, 4, 0, 15, 0x15, 55 | IWM_RATE_MCS_CCK_MSK,
         {55 | IWM_RATE_MCS_CCK_MSK, 55 | IWM_RATE_MCS_CCK_MSK,
          55 | IWM_RATE_MCS_CCK_MSK, 55 | IWM_RATE_MCS_CCK_MSK,
          55 | IWM_RATE_MCS_CCK_MSK, 55 | IWM_RATE_MCS_CCK_MSK,
          55 | IWM_RATE_MCS_CCK_MSK, 55 | IWM_RATE_MCS_CCK_MSK,
          55 | IWM_RATE_MCS_CCK_MSK, 55 | IWM_RATE_MCS_CCK_MSK,
          55 | IWM_RATE_MCS_CCK_MSK, 55 | IWM_RATE_MCS_CCK_MSK,
          55 | IWM_RATE_MCS_CCK_MSK, 55 | IWM_RATE_MCS_CCK_MSK,
          55 | IWM_RATE_MCS_CCK_MSK, 55 | IWM_RATE_MCS_CCK_MSK}},
        {2412, 0x800, 0x800, 15, 0x95, 3,
         {3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3}},
    };
    for (unsigned modern = 0; modern < 2; ++modern) {
        struct iwl9000_firmware firmware = base;
        if (modern)
            firmware.capabilities[IWM_UCODE_TLV_CAPA_DQA_SUPPORT / 32] |=
                1u << (IWM_UCODE_TLV_CAPA_DQA_SUPPORT % 32);
        for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c) {
            reset_fixture();
            memset(&station_context, 0, sizeof(station_context));
            struct iwl9000_nvm nvm;
            struct iwl9000_regulatory profile;
            scan_profile(&nvm, &profile);
            profile.channels[3].enabled = true;
            struct iwl9000_peer peer = {
                .bss = {.network = {.frequency = cases[c].frequency, .bssid = {2, 1, 2, 3, 4, 5}},
                        .beacon_interval = 100},
                .rates = 0xfff, .basic_rates = 0x151, .dtim_period = 1,
            };
            bool band5 = cases[c].frequency == 5180;
            if (band5) {
                peer.rates = 0xff0;
                peer.basic_rates = 0x150;
            }
            context_early = true;
            rate_command_count = 0;
            assert(!boot(&firmware));
            assert(!iwl9000_transport_start_commands(&fixture.transport, &firmware));
            fixture.transport.image_type = IWL9000_IMAGE_RUNTIME;
            fixture.make_reply = context_reply;
            assert(!iwl9000_context_initialize(&station_context, &fixture.transport,
                                                &firmware, &nvm, &profile));
            assert(!iwl9000_context_open(&station_context, &peer));
            assert(rate_command_count == 1);
            assert(last_mac_command.cck_rates == (band5 ? 0u : 1u));
            assert(last_mac_command.ofdm_rates == 0x15);
            for (unsigned i = 0; i < IWM_LQ_MAX_RETRY_NUM; ++i)
                assert(last_rate_command.rs_table[i] ==
                       ((band5 ? 13u : 10u | IWM_RATE_MCS_CCK_MSK) | IWM_RATE_MCS_ANT_A_MSK));
            peer.aid = 1;
            peer.rates = cases[c].rates;
            peer.basic_rates = cases[c].basic;
            assert(!iwl9000_context_associate(&station_context, &peer));
            assert(rate_command_count == 2);
            assert(last_mac_command.cck_rates == cases[c].cck_ack);
            assert(last_mac_command.ofdm_rates == cases[c].ofdm_ack);
            for (unsigned i = 0; i < IWM_LQ_MAX_RETRY_NUM; ++i)
                assert(last_rate_command.rs_table[i] == (cases[c].retry[i] | IWM_RATE_MCS_ANT_A_MSK));
            for (unsigned kind = 0; kind < 3; ++kind) {
                uint8_t frame[24] = {8};
                frame[4] = kind == 2 ? 0xff : 2;
                if (kind == 1) frame[0] = 0xb0;
                assert(!iwl9000_transport_transmit(&fixture.transport, station_context.queue,
                                                    frame, sizeof(frame)));
                const struct iwm_tx_cmd *command = (const void *)(fixture.transport.tx_data[0].data +
                    kind * IWL9000_TX_SLOT_SIZE + sizeof(struct iwm_cmd_header));
                if (!kind) {
                    assert(command->tx_flags & IWM_TX_CMD_FLG_STA_RATE);
                    assert(command->data_retry_limit == IWM_DEFAULT_TX_RETRY);
                } else {
                    assert(!(command->tx_flags & IWM_TX_CMD_FLG_STA_RATE));
                    assert(command->rate_n_flags == (cases[c].basic_rate | IWM_RATE_MCS_ANT_A_MSK));
                    assert(command->data_retry_limit == IWM_MGMT_DFAULT_RETRY_LIMIT);
                }
                assert(!!(command->tx_flags & IWM_TX_CMD_FLG_ACK) == (kind != 2));
                inject_tx_completion(station_context.queue, kind, kind + 1, IWM_TX_STATUS_SUCCESS);
                assert(iwl9000_transport_receive(&fixture.transport, 1) == 1);
            }
            assert(!iwl9000_context_close(&station_context));
            assert(!fixture.transport.tx_basic_rate);
            assert(!iwl9000_transport_stop(&fixture.transport));
            assert(!fixture.transport.tx_basic_rate);
            iwl9000_context_detach(&station_context);
            assert(!iwl9000_transport_release(&fixture.transport));
        }
    }
}

static const struct net_wlan_key_request *expected_key;
static unsigned key_version, key_reply_variant;
static bool key_mfp;

/** @brief Check exact firmware PTK/GTK layouts and generate a key acknowledgement.
 * @param f PCI fixture with one pending ADD_STA_KEY command.
 */
static void key_reply(struct fixture *f)
{
    const struct net_wlan_key_request *request = expected_key;
    assert(request && f->request[0] == IWM_ADD_STA_KEY && f->request[1] == IWM_LONG_GROUP);
    assert(f->request[7] == key_version);
    assert(!held_locks);
    assert(f->request_size == 8 + (key_version == 1 ? sizeof(struct iwm_add_sta_key_cmd_v1) :
                                                                       sizeof(struct iwm_add_sta_key_cmd)));
    struct iwm_add_sta_key_cmd command = {0};
    memcpy(&command, f->request + 8, f->request_size - 8);
    assert(command.common.sta_id == IWL9000_AP_STA_ID);
    assert(command.common.key_offset == (request->pairwise ? 0 : request->index + 1));
    uint16_t flags = IWM_STA_KEY_FLG_WEP_KEY_MAP |
                     (uint16_t)request->index << IWM_STA_KEY_FLG_KEYID_POS;
    if (!request->pairwise) flags |= IWM_STA_KEY_MULTICAST;
    if (key_mfp) flags |= IWM_STA_KEY_MFP;
    if (request->operation == NET_WLAN_KEY_REMOVE) {
        flags |= IWM_STA_KEY_NOT_VALID;
        assert(!memcmp(command.common.key, (uint8_t[32]){0}, 32));
    } else {
        flags |= IWM_STA_KEY_FLG_CCM;
        assert(!memcmp(command.common.key, request->key, 16));
        assert(command.common.rx_secur_seq_cnt[0] == request->sequence[0]);
        assert(command.common.rx_secur_seq_cnt[1] == request->sequence[1]);
        assert(!command.common.rx_secur_seq_cnt[2] && !command.common.rx_secur_seq_cnt[3]);
        assert(!memcmp(command.common.rx_secur_seq_cnt + 4, request->sequence + 2, 4));
    }
    assert(command.common.key_flags == flags);
    uint32_t status = key_reply_variant == 1 ? 0 : IWM_ADD_STA_SUCCESS;
    memcpy(f->reply, &status, sizeof(status));
    f->reply_size = key_reply_variant == 2 ? 0 : key_reply_variant == 3 ? 8 : 4;
}

/** @brief Exercise both key ABIs, identical reinstall, removal and failed commands.
 * @param base Runtime-capable test firmware.
 */
static void test_keys(struct iwl9000_firmware base)
{
    for (unsigned variant = 0; variant < 7; ++variant) {
        reset_fixture();
        struct iwl9000_firmware firmware = base;
        key_version = variant == 0 ? 1 : 2;
        unsigned bit = IWM_UCODE_TLV_API_TKIP_MIC_KEYS;
        firmware.api[bit / 32] &= ~(1u << (bit % 32));
        if (key_version == 2) firmware.api[bit / 32] |= 1u << (bit % 32);
        if (variant == 6) {
            unsigned index = firmware.command_count++;
            firmware.commands[index].group = IWM_LONG_GROUP;
            firmware.commands[index].opcode = IWM_ADD_STA_KEY;
            firmware.commands[index].command = 3;
        }
        assert(!boot(&firmware));
        assert(!iwl9000_transport_start_commands(&fixture.transport, &firmware));
        fixture.transport.image_type = IWL9000_IMAGE_RUNTIME;
        assert(!iwl9000_transport_enable_queue(&fixture.transport, &firmware, 0, IWM_TX_FIFO_BE, 0, IWM_TID_NON_QOS));
        struct iwl9000_context context = {
            .transport = &fixture.transport, .firmware = &firmware, .associated = true,
        };
        struct iwl9000_keys keys = {0};
        struct net_wlan_key_request request = {
            .token = 1, .association = 77, .operation = NET_WLAN_KEY_INSTALL,
            .cipher = IWL9000_CIPHER_CCMP, .pairwise = 1, .key_length = 16,
            .sequence_length = 6, .sequence = {5}, .key = {1, 2, 3, 4},
        };
        expected_key = &request;
        fixture.make_reply = key_reply;
        key_reply_variant = variant >= 2 && variant <= 4 ? variant - 1 : 0;
        fixture.suppress_reply = variant == 5;
        int rc = iwl9000_key_update(&keys, &context, &request);
        if (variant >= 2) {
            int error = variant == 2 ? -EIO : variant == 5 ? -ETIMEDOUT :
                        variant == 6 ? -EOPNOTSUPP : -EBADMSG;
            assert(rc == error && !keys.slots[IWL9000_KEY_PAIRWISE_SLOT].installed);
        } else {
            assert(!rc);
            struct iwl9000_key *pair = &keys.slots[IWL9000_KEY_PAIRWISE_SLOT];
            assert(pair->installed && pair->known && pair->receive_pn[16] == 5);
            uint8_t frame[96] = {8, 1};
            frame[4] = frame[10] = frame[16] = 2;
            memcpy(frame + 24, "payload", 7);
            uint16_t size = 31;
            assert(!iwl9000_ccmp_encapsulate(pair, frame, &size, sizeof(frame)));
            assert(size == 39 && frame[1] == 0x41 && frame[24] == 1 && frame[27] == 0x20);
            assert(!memcmp(frame + 32, "payload", 7));
            assert(iwl9000_transport_transmit(&fixture.transport, 0, frame, size) == -EACCES);
            assert(!iwl9000_transport_transmit_ccmp(&fixture.transport, 0, frame, size, pair->bytes));
            const struct iwm_tx_cmd *command = (const void *)(fixture.transport.tx_data[0].data + 4);
            assert(command->len == size && command->sec_ctl == IWM_TX_CMD_SEC_CCM);
            assert(!memcmp(command->key, pair->bytes, 16) && !memcmp(command->payload, frame, size));
            const struct iwm_agn_scd_bc_tbl *table = (const void *)fixture.transport.scheduler.data;
            assert(table[0].tfd_offset[0] == size + 8 + IWM_TX_CRC_SIZE + IWM_TX_DELIMITER_SIZE);
            inject_tx_completion(0, 0, 1, IWM_TX_STATUS_SUCCESS);
            assert(iwl9000_transport_receive(&fixture.transport, 1) == 1);
            assert(!memcmp(fixture.transport.tx_data[0].data, (uint8_t[96]){0}, 96));
            pair->receive_pn[0] = 10;
            unsigned commands = fixture.commands;
            request.sequence[0] = 7;
            assert(!iwl9000_key_update(&keys, &context, &request));
            assert(pair->transmit_pn == 1 && pair->receive_pn[0] == 10 && pair->receive_pn[16] == 7);
            assert(fixture.commands == commands);
            request.operation = NET_WLAN_KEY_REMOVE;
            assert(!iwl9000_key_update(&keys, &context, &request));
            assert(!pair->installed && pair->known && pair->transmit_pn == 1);
            request.operation = NET_WLAN_KEY_INSTALL;
            request.sequence[0] = 1;
            assert(!iwl9000_key_update(&keys, &context, &request));
            assert(pair->installed && pair->transmit_pn == 1 && pair->receive_pn[0] == 10);
            for (unsigned index = 0; index < 4; ++index) {
                request.pairwise = 0;
                request.index = index;
                request.key[0] = index + 8;
                assert(!iwl9000_key_update(&keys, &context, &request));
                assert(keys.slots[index].installed && keys.slots[index].bytes[0] == index + 8);
                request.operation = NET_WLAN_KEY_DEFAULT;
                assert(!iwl9000_key_update(&keys, &context, &request));
                request.operation = NET_WLAN_KEY_INSTALL;
            }
            frame[1] &= ~0x40u;
            size = 31;
            pair->transmit_pn = IWL9000_CCMP_PN_MAX;
            uint8_t copy[sizeof(frame)];
            memcpy(copy, frame, sizeof(copy));
            assert(iwl9000_ccmp_encapsulate(pair, frame, &size, sizeof(frame)) == -EOVERFLOW);
            assert(size == 31 && !memcmp(frame, copy, sizeof(frame)));
            assert(iwl9000_ccmp_encapsulate(pair, frame, &size, 31) == -EMSGSIZE);
            request.pairwise = 1;
            request.index = 0;
            request.key[0] = 22;
            assert(!iwl9000_key_update(&keys, &context, &request));
            assert(!pair->transmit_pn && pair->receive_pn[0] == 1);
        }
        assert(!iwl9000_transport_stop(&fixture.transport));
        assert(!iwl9000_transport_release(&fixture.transport));
        iwl9000_key_erase(&keys, sizeof(keys));
        assert(!memcmp(&keys, &(struct iwl9000_keys){0}, sizeof(keys)));
    }
    expected_key = NULL;
    key_reply_variant = 0;
}

/** @brief Check CCMP key selection, QoS replay queues, padding and error atomicity. */
static void test_ccmp_receive(void)
{
    const uint8_t mac[6] = {2, 1, 2, 3, 4, 5}, bssid[6] = {2, 6, 7, 8, 9, 10};
    for (unsigned group = 0; group < 2; ++group) {
        for (unsigned index = 0; index < (group ? 4u : 1u); ++index) {
            for (unsigned tid = 0; tid < 17; ++tid) {
                struct iwl9000_keys keys = {0};
                struct iwl9000_key *key = &keys.slots[group ? index : IWL9000_KEY_PAIRWISE_SLOT];
                key->installed = true;
                uint8_t packet[160] = {0}, output[64], sentinel[64];
                memset(output, 0xa5, sizeof(output));
                memcpy(sentinel, output, sizeof(output));
                uint8_t *frame = packet + sizeof(struct iwm_rx_mpdu_desc);
                frame[0] = tid < 16 ? 0x88 : 8;
                frame[1] = 0x42;
                memcpy(frame + 4, group ? (uint8_t[6]){255,255,255,255,255,255} : mac, 6);
                memcpy(frame + 10, bssid, 6);
                memcpy(frame + 16, mac, 6);
                unsigned header = tid < 16 ? 26 : 24;
                if (tid < 16) frame[24] = tid;
                uint8_t *iv = frame + header;
                iv[0] = 1;
                iv[3] = 0x20 | (index << 6);
                memcpy(iv + 10, "\xaa\xaa\x03\x00\x00\x00\x08\x00payload", 15);
                struct iwm_rx_mpdu_desc descriptor = {
                    .mpdu_len = header + 8 + 2 + 15 + 8, .mac_flags1 = 0x40,
                    .mac_flags2 = IWM_RX_MPDU_MFLG2_PAD,
                    .status = IWM_RX_MPDU_RES_STATUS_CRC_OK | IWM_RX_MPDU_RES_STATUS_OVERRUN_OK |
                              IWM_RX_MPDU_RES_STATUS_SEC_CCM_ENC | IWM_RX_MPDU_RES_STATUS_DEC_DONE,
                };
                memcpy(packet, &descriptor, sizeof(descriptor));
                struct iwl9000_notification event = {
                    .opcode = IWM_REPLY_RX_MPDU_CMD, .data = packet,
                    .size = sizeof(descriptor) + descriptor.mpdu_len,
                };
                uint32_t size = 99;
                assert(iwl9000_mpdu_decapsulate_secure(mac, bssid, &event, &keys, output, 64, &size) == -EACCES);
                assert(!size && !key->receive_pn[tid] && !memcmp(output, sentinel, sizeof(output)));
                descriptor.status |= IWM_RX_MPDU_RES_STATUS_MIC_OK;
                memcpy(packet, &descriptor, sizeof(descriptor));
                assert(iwl9000_mpdu_decapsulate(mac, bssid, &event, output, 64, &size) == -EACCES);
                iv[2] = 1;
                assert(iwl9000_mpdu_decapsulate_secure(mac, bssid, &event, &keys, output, 64, &size) == -EBADMSG);
                iv[2] = 0;
                assert(iwl9000_mpdu_decapsulate_secure(mac, bssid, &event, &keys, output, 20, &size) == -EMSGSIZE);
                assert(!size && !key->receive_pn[tid] && !memcmp(output, sentinel, sizeof(output)));
                assert(iwl9000_mpdu_decapsulate_secure(mac, bssid, &event, &keys, output, 64, &size) == 1);
                assert(size == 21 && key->receive_pn[tid] == 1 && !memcmp(output + 14, "payload", 7));
                assert(iwl9000_mpdu_decapsulate_secure(mac, bssid, &event, &keys, output, 64, &size) == -EACCES);
                iv[0] = 2;
                assert(iwl9000_mpdu_decapsulate_secure(mac, bssid, &event, &keys, output, 64, &size) == 1);
                assert(key->receive_pn[tid] == 2);
                key->installed = false;
                iv[0] = 3;
                assert(iwl9000_mpdu_decapsulate_secure(mac, bssid, &event, &keys, output, 64, &size) == -EACCES);
            }
        }
    }
}

/** @brief Exercise both software IGTK slots and preserve IPN through rotation/removal. */
static void test_management_keys(void)
{
    struct iwl9000_context context = {.associated = true};
    struct iwl9000_keys keys = {0};
    struct net_wlan_key_request request = {
        .operation = NET_WLAN_KEY_INSTALL, .index = 4, .key_length = 16,
        .cipher = IWL9000_CIPHER_AES_CMAC, .sequence_length = 6,
        .key = {1, 2, 3}, .sequence = {5},
    };
    assert(iwl9000_key_update(&keys, &context, &request) == -EOPNOTSUPP);
    context.peer.mfp = true;
    for (unsigned index = 4; index <= 5; ++index) {
        request.index = index;
        request.operation = NET_WLAN_KEY_INSTALL;
        request.sequence[0] = 5;
        assert(!iwl9000_key_update(&keys, &context, &request));
        struct iwl9000_key *key = &keys.management[index - 4];
        assert(key->known && key->installed && key->receive_pn[0] == 5);
        key->receive_pn[0] = 19;
        assert(!iwl9000_key_update(&keys, &context, &request));
        assert(key->receive_pn[0] == 19);
        request.operation = NET_WLAN_KEY_DEFAULT_MGMT;
        assert(!iwl9000_key_update(&keys, &context, &request));
        request.operation = NET_WLAN_KEY_REMOVE;
        assert(!iwl9000_key_update(&keys, &context, &request));
        assert(!key->installed && key->known && key->receive_pn[0] == 19);
        assert(iwl9000_key_update(&keys, &context, &request) == -ENOENT);
        request.operation = NET_WLAN_KEY_DEFAULT_MGMT;
        assert(iwl9000_key_update(&keys, &context, &request) == -ENOENT);
        request.operation = NET_WLAN_KEY_INSTALL;
        assert(!iwl9000_key_update(&keys, &context, &request));
        assert(key->installed && key->receive_pn[0] == 19);
        request.sequence[0] = 20;
        assert(!iwl9000_key_update(&keys, &context, &request));
        assert(key->receive_pn[0] == 20);
        request.key[0]++;
        request.sequence[0] = 1;
        assert(!iwl9000_key_update(&keys, &context, &request));
        assert(key->receive_pn[0] == 1);
    }
    for (unsigned variant = 0; variant < 7; ++variant) {
        struct net_wlan_key_request bad = request;
        switch (variant) {
        case 0: bad.index = 6; break;
        case 1: bad.pairwise = 1; break;
        case 2: bad.key_length = 15; break;
        case 3: bad.sequence_length = 5; break;
        case 4: bad.cipher = IWL9000_CIPHER_CCMP; break;
        case 5: bad.operation = NET_WLAN_KEY_DEFAULT; break;
        case 6: bad.mode = 1; break;
        }
        struct iwl9000_keys before = keys;
        assert(iwl9000_key_update(&keys, &context, &bad) < 0);
        assert(!memcmp(&before, &keys, sizeof(keys)));
    }
    iwl9000_key_erase(&keys, sizeof(keys));
}

/** @brief Assemble a checked MQ management notification for production PMF receive.
 * @param packet At least 256 writable bytes. @param peer Current PMF AP.
 * @param mac Station address. @param opcode Management subtype.
 * @param protection Zero for plain, one for CCMP, two for BIP.
 * @param pn Candidate packet number. @param body Borrowed management body.
 * @param size Body bytes. @param pad Whether the DMA payload contains two-byte padding.
 * @param trailer Hardware-reported trailing bytes in two-byte units.
 * @param key Optional signing IGTK. @param index IGTK identifier for BIP.
 * @return Borrowed notification spanning exactly the initialized bytes.
 */
static struct iwl9000_notification pmf_packet(uint8_t packet[256],
    const struct iwl9000_peer *peer, const uint8_t mac[6], uint8_t opcode,
    unsigned protection, uint64_t pn, const void *body, unsigned size,
    bool pad, unsigned trailer, const uint8_t key[16], unsigned index)
{
    memset(packet, 0, 256);
    struct iwm_rx_mpdu_desc descriptor = {
        .status = IWM_RX_MPDU_RES_STATUS_CRC_OK | IWM_RX_MPDU_RES_STATUS_OVERRUN_OK,
        .mac_flags2 = pad ? IWM_RX_MPDU_MFLG2_PAD : 0,
        .mac_flags1 = trailer << 4, .v1 = {.channel = 1},
    };
    uint8_t *frame = packet + sizeof(descriptor);
    frame[0] = opcode;
    if (protection == 2) memset(frame + 4, 255, 6);
    else memcpy(frame + 4, mac, 6);
    memcpy(frame + 10, peer->bss.network.bssid, 6);
    memcpy(frame + 16, peer->bss.network.bssid, 6);
    unsigned offset = 24;
    if (protection == 1) {
        frame[1] = 0x40;
        descriptor.status |= IWM_RX_MPDU_RES_STATUS_SEC_CCM_ENC |
                             IWM_RX_MPDU_RES_STATUS_DEC_DONE | IWM_RX_MPDU_RES_STATUS_MIC_OK;
        uint8_t *iv = frame + offset;
        iv[0] = pn;
        iv[1] = pn >> 8;
        iv[3] = 0x20;
        for (unsigned i = 2; i < 6; ++i) iv[i + 2] = pn >> (i * 8);
        offset += 8;
    }
    if (pad) offset += 2;
    memcpy(frame + offset, body, size);
    if (protection == 2) {
        uint8_t *mmie = frame + offset + size;
        mmie[0] = 76;
        mmie[1] = 16;
        mmie[2] = index;
        for (unsigned i = 0; i < 6; ++i) mmie[4 + i] = pn >> (i * 8);
        size += 18;
        uint8_t aad[20] = {opcode, 0}, mic[16];
        memcpy(aad + 2, frame + 4, 18);
        const struct iwl9000_cmac_segment parts[] = {{aad, 20}, {frame + offset, size}};
        assert(!iwl9000_aes_cmac(key, parts, 2, mic));
        memcpy(mmie + 10, mic, 8);
    }
    descriptor.mpdu_len = offset + size + trailer * 2;
    assert(sizeof(descriptor) + descriptor.mpdu_len <= 256);
    memcpy(packet, &descriptor, sizeof(descriptor));
    return (struct iwl9000_notification){
        .opcode = IWM_REPLY_RX_MPDU_CMD, .data = packet,
        .size = sizeof(descriptor) + descriptor.mpdu_len,
    };
}

/** @brief Check PMF identities, padding/trailers, CCM status, BIP MIC and replay. */
static void test_pmf_receive(void)
{
    const uint8_t mac[6] = {2, 6, 7, 8, 9, 10}, reason[2] = {3, 0};
    const struct iwl9000_peer peer = {
        .bss = {.network = {.frequency = 2412, .bssid = {2, 1, 2, 3, 4, 5}}},
        .rates = 0xfff, .mfp = true,
    };
    for (unsigned protection = 1; protection <= 2; ++protection) {
        for (unsigned pad = 0; pad < 2; ++pad) {
            for (unsigned trailer = 0; trailer < 16; ++trailer) {
                struct iwl9000_pmf pmf = {0};
                struct iwl9000_keys keys = {0};
                struct iwl9000_key *key = protection == 1 ?
                    &keys.slots[IWL9000_KEY_PAIRWISE_SLOT] : &keys.management[1];
                key->installed = true;
                memcpy(key->bytes, "0123456789abcdef", 16);
                uint8_t packet[256];
                struct iwl9000_notification event = pmf_packet(packet, &peer, mac,
                    trailer & 1 ? 0xc0 : 0xa0, protection, 1, reason, 2,
                    pad, trailer, key->bytes, 5);
                struct iwl9000_mlme_response response;
                unsigned queue = protection == 1 ? 17 : 0;
                assert(iwl9000_pmf_receive(&pmf, &keys, mac, &peer, &event, &response) == 1);
                assert(response.type == IWL9000_MLME_DISCONNECTED && response.reason == 3);
                assert(key->receive_pn[queue] == 1);
                assert(iwl9000_pmf_receive(&pmf, &keys, mac, &peer, &event, &response) == -EACCES);
                assert(!response.type && key->receive_pn[queue] == 1);
                for (unsigned size = 0; size < event.size; ++size) {
                    struct iwl9000_notification short_event = event;
                    short_event.size = size;
                    assert(iwl9000_pmf_receive(&pmf, &keys, mac, &peer, &short_event, &response) < 0);
                    assert(key->receive_pn[queue] == 1);
                }
            }
        }
        for (unsigned variant = 0; variant < 14; ++variant) {
            struct iwl9000_pmf pmf = {0};
            struct iwl9000_keys keys = {0};
            struct iwl9000_key *key = protection == 1 ?
                &keys.slots[IWL9000_KEY_PAIRWISE_SLOT] : &keys.management[1];
            key->installed = true;
            uint8_t packet[256];
            struct iwl9000_notification event = pmf_packet(packet, &peer, mac,
                0xc0, protection, 7, reason, 2, false, 4, key->bytes, 5);
            struct iwm_rx_mpdu_desc descriptor;
            memcpy(&descriptor, packet, sizeof(descriptor));
            uint8_t *frame = packet + sizeof(descriptor);
            switch (variant) {
            case 0: frame[4] ^= 2; break;
            case 1: frame[10] ^= 2; break;
            case 2: frame[16] ^= 2; break;
            case 3: descriptor.v1.channel = 2; break;
            case 4: frame[1] |= 4; break;
            case 5: frame[22] = 1; break;
            case 6: descriptor.status &= ~IWM_RX_MPDU_RES_STATUS_CRC_OK; break;
            case 7: key->installed = false; break;
            case 8: descriptor.mac_flags2 |= IWM_RX_MPDU_MFLG2_AMSDU; break;
            case 9:
                if (protection == 1) descriptor.status &= ~IWM_RX_MPDU_RES_STATUS_MIC_OK;
                else frame[43] ^= 1;
                break;
            case 10:
                if (protection == 1) descriptor.status &= ~IWM_RX_MPDU_RES_STATUS_DEC_DONE;
                else frame[28] = 6;
                break;
            case 11:
                if (protection == 1) frame[27] = 0x60;
                else frame[27] = 15;
                break;
            case 12:
                if (protection == 1) frame[26] = 1;
                else frame[26] = 75;
                break;
            case 13: descriptor.mpdu_len = 25; break;
            }
            memcpy(packet, &descriptor, sizeof(descriptor));
            struct iwl9000_mlme_response response;
            assert(iwl9000_pmf_receive(&pmf, &keys, mac, &peer, &event, &response) <= 0);
            assert(!response.type && !key->receive_pn[protection == 1 ? 17 : 0]);
        }
    }
    for (unsigned code = 1; code <= 9; ++code) {
        struct iwl9000_pmf pmf = {0};
        struct iwl9000_keys keys = {0};
        uint8_t packet[256], body[2] = {code, 0};
        struct iwl9000_notification event = pmf_packet(packet, &peer, mac,
            0xc0, 0, 0, body, 2, false, 0, NULL, 0);
        struct iwl9000_mlme_response response;
        assert(iwl9000_pmf_receive(&pmf, &keys, mac, &peer, &event, &response) == -EACCES);
        assert(!response.type && pmf.requested == (code == 6 || code == 7));
    }
}

/** @brief Verify bounded SA Query retries, protected responses, congestion and entropy.
 * @param firmware Runtime-capable transport fixture firmware.
 */
static void test_sa_query(struct iwl9000_firmware firmware)
{
    reset_fixture();
    assert(!boot(&firmware));
    assert(!iwl9000_transport_start_commands(&fixture.transport, &firmware));
    fixture.transport.image_type = IWL9000_IMAGE_RUNTIME;
    assert(!iwl9000_transport_enable_queue(&fixture.transport, &firmware, 0,
                                             IWM_TX_FIFO_BE, 0, IWM_TID_NON_QOS));
    const struct iwl9000_nvm nvm = {.mac = {2, 6, 7, 8, 9, 10}};
    struct iwl9000_context context = {
        .transport = &fixture.transport, .nvm = &nvm, .associated = true,
        .peer = {.bss = {.network = {.frequency = 2412, .bssid = {2, 1, 2, 3, 4, 5}}},
                 .rates = 0xfff, .mfp = true},
    };
    struct iwl9000_keys keys = {0};
    struct iwl9000_key *key = &keys.slots[IWL9000_KEY_PAIRWISE_SLOT];
    key->installed = true;
    struct iwl9000_pmf pmf = {.requested = true};
    assert(!iwl9000_pmf_service(&pmf, &keys, &context, 100, true));
    assert(pmf.active && !pmf.requested && pmf.count == 1 && pmf.started_us == 100);
    const struct iwm_tx_cmd *tx = (const void *)(fixture.transport.tx_data[0].data + 4);
    const uint8_t *sent = (const uint8_t *)tx + offsetof(struct iwm_tx_cmd, payload);
    assert(tx->len == 36 && tx->sec_ctl == IWM_TX_CMD_SEC_CCM);
    assert(sent[0] == 0xd0 && sent[1] == 0x40 && sent[32] == 8);
    assert(!memcmp(sent + 34, &pmf.transactions[0], 2));
    assert(!iwl9000_pmf_service(&pmf, &keys, &context, pmf.next_us - 1, true));
    assert(pmf.count == 1 && key->transmit_pn == 1);
    for (unsigned i = 1; i < IWL9000_SA_QUERY_IDS; ++i) {
        assert(!iwl9000_pmf_service(&pmf, &keys, &context, pmf.next_us, true));
        assert(pmf.count == i + 1 && key->transmit_pn == i + 1);
    }
    uint8_t packet[256], action[4] = {8, 1};
    uint16_t transaction = pmf.transactions[0] ^ 0x8000u;
    memcpy(action + 2, &transaction, 2);
    struct iwl9000_notification event = pmf_packet(packet, &context.peer, nvm.mac,
        0xd0, 1, 1, action, 4, false, 0, NULL, 0);
    struct iwl9000_mlme_response response;
    assert(!iwl9000_pmf_receive(&pmf, &keys, nvm.mac, &context.peer, &event, &response));
    assert(pmf.active);
    memcpy(action + 2, &pmf.transactions[0], 2);
    event = pmf_packet(packet, &context.peer, nvm.mac, 0xd0, 1, 2, action, 4, false, 4, NULL, 0);
    assert(!iwl9000_pmf_receive(&pmf, &keys, nvm.mac, &context.peer, &event, &response));
    assert(!pmf.active && !pmf.count);
    action[1] = 0;
    event = pmf_packet(packet, &context.peer, nvm.mac, 0xd0, 1, 3, action, 4, true, 4, NULL, 0);
    assert(!iwl9000_pmf_receive(&pmf, &keys, nvm.mac, &context.peer, &event, &response));
    assert(pmf.response_pending && pmf.response == (transaction ^ 0x8000u));
    unsigned slot = fixture.transport.tx_producer[0];
    assert(!iwl9000_pmf_service(&pmf, &keys, &context, 1000000, true));
    tx = (const void *)(fixture.transport.tx_data[0].data + slot * IWL9000_TX_SLOT_SIZE + 4);
    sent = (const uint8_t *)tx + offsetof(struct iwm_tx_cmd, payload);
    assert(!pmf.response_pending && sent[33] == 1 && !memcmp(sent + 34, action + 2, 2));

    for (unsigned variant = 0; variant < 3; ++variant) {
        pmf = (struct iwl9000_pmf){.requested = true, .response_pending = true};
        unsigned queued = fixture.transport.tx_queued[0];
        if (variant == 0) fixture.transport.tx_queued[0] = IWL9000_TX_COUNT - 1;
        if (variant == 1) pmf_entropy_ready = false;
        assert(!iwl9000_pmf_service(&pmf, &keys, &context, 2000000, variant != 2));
        assert(pmf.active && !pmf.count && pmf.started_us == 2000000);
        pmf.requested = true;
        assert(!iwl9000_pmf_service(&pmf, &keys, &context,
                                      2000000 + IWL9000_SA_QUERY_TIMEOUT_US - 1, variant != 2));
        assert(pmf.started_us == 2000000);
        assert(iwl9000_pmf_service(&pmf, &keys, &context,
            2000000 + IWL9000_SA_QUERY_TIMEOUT_US, variant != 2) == -ETIMEDOUT);
        if (variant == 0) fixture.transport.tx_queued[0] = queued;
        pmf_entropy_ready = true;
    }
    assert(!iwl9000_transport_stop(&fixture.transport));
    assert(!iwl9000_transport_release(&fixture.transport));
}

static struct iwl9000_station client;
static struct iwl9000_radio client_radio;
static struct net_wlan_ies client_ies;
static bool station_secure_air, station_sae_air;
static uint8_t station_pmf_capabilities;
static unsigned station_protected_disconnects;
static bool station_check_disconnect;
static const uint8_t station_rsn[] = {
    48, 20, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 2, 0, 0,
};

/** @brief Supply a WPA2-PSK/CCMP CONNECT policy matching the AP fixture.
 * @param out Required policy output.
 */
static void station_security(struct net_wlan_connect_security *out)
{
    *out = (struct net_wlan_connect_security){
        .wpa_versions = IWL9000_WPA_VERSION_2, .pairwise_cipher = IWL9000_CIPHER_CCMP,
        .group_cipher = IWL9000_CIPHER_CCMP, .akm_suite = IWL9000_AKM_PSK,
        .flags = NET_WLAN_CONNECT_PRIVACY, .ie_length = sizeof(station_rsn),
    };
    memcpy(out->ies, station_rsn, sizeof(station_rsn));
}

/** @brief Verify RSN lengths, duplicate elements, suite agreement and AP policy. */
static void test_security(void)
{
    struct net_wlan_connect_security security = {0};
    struct iwl9000_bss bss = {0};
    assert(!iwl9000_security_validate(&security));
    assert(!iwl9000_security_match(&security, &bss));
    bss.bss.capability = 0x10;
    assert(iwl9000_security_match(&security, &bss) == -EACCES);
    memcpy(bss.ies, station_rsn, sizeof(station_rsn));
    bss.ie_size = sizeof(station_rsn);
    assert(iwl9000_security_match(&security, &bss) == -EACCES);
    station_security(&security);
    assert(!iwl9000_security_validate(&security));
    assert(!iwl9000_security_match(&security, &bss));
    for (unsigned size = 0; size < sizeof(station_rsn); ++size) {
        security.ie_length = size;
        assert(iwl9000_security_validate(&security) < 0);
    }
    security.ie_length = sizeof(station_rsn);
    for (unsigned field = 0; field < 7; ++field) {
        struct net_wlan_connect_security bad = security;
        switch (field) {
        case 0: bad.wpa_versions = 1; break;
        case 1: bad.pairwise_cipher = 0x000fac02; break;
        case 2: bad.group_cipher = 0x000fac02; break;
        case 3: bad.akm_suite = 0x000fac08; break;
        case 4: bad.mfp = 1; break;
        case 5: bad.auth_type = 4; break;
        case 6: bad.ies[19] = 1; break;
        }
        assert(iwl9000_security_validate(&bad) < 0);
    }
    security.ies[8] = 255;
    security.ies[9] = 255;
    assert(iwl9000_security_validate(&security) == -EBADMSG);
    station_security(&security);
    memcpy(security.ies + security.ie_length, station_rsn, sizeof(station_rsn));
    security.ie_length += sizeof(station_rsn);
    assert(iwl9000_security_validate(&security) == -EBADMSG);
    station_security(&security);
    security.ies[security.ie_length++] = 0;
    security.ies[security.ie_length++] = 0;
    assert(iwl9000_security_validate(&security) == -EOPNOTSUPP);
    station_security(&security);
    security.ies[security.ie_length++] = 127;
    security.ies[security.ie_length++] = 1;
    security.ies[security.ie_length++] = 0;
    assert(!iwl9000_security_validate(&security));
    bss.ies[20] = 0x80;
    assert(!iwl9000_security_match(&security, &bss));
    bss.ies[20] = 0xc0;
    assert(iwl9000_security_match(&security, &bss) == -EACCES);
    bss.ies[20] = 0x40;
    assert(iwl9000_security_match(&security, &bss) == -EBADMSG);
    bss.ies[20] = 0;
    bss.ies[19] = 8;
    assert(iwl9000_security_match(&security, &bss) == -EACCES);
    bss.ies[19] = 2;
    bss.bss.capability = 0;
    assert(iwl9000_security_match(&security, &bss) == -EACCES);

    for (unsigned mfp = 0; mfp <= 2; ++mfp) {
        for (unsigned required = 0; required < 2; ++required) {
            for (unsigned capable = 0; capable < 2; ++capable) {
                station_security(&security);
                security.mfp = mfp;
                security.ies[20] = mfp == 1 ? 0xc0 : mfp == 2 ? 0x80 : 0;
                assert(!iwl9000_security_validate(&security));
                memcpy(bss.ies, station_rsn, sizeof(station_rsn));
                bss.ie_size = sizeof(station_rsn);
                bss.bss.capability = 0x11;
                bss.ies[20] = (required ? 0x40 : 0) | (capable ? 0x80 : 0);
                int expected = required && !capable ? -EBADMSG :
                    (mfp == 1 && !capable) || (!mfp && required) ? -EACCES : 0;
                assert(iwl9000_security_match(&security, &bss) == expected);
                assert(iwl9000_security_mfp(&security, &bss) ==
                       (!expected && mfp && capable));
            }
        }
    }
    station_security(&security);
    security.mfp = 2;
    security.ies[20] = 0xc0;
    assert(iwl9000_security_validate(&security) == -EINVAL);
    security.mfp = 1;
    security.ies[1] = 26;
    memset(security.ies + sizeof(station_rsn), 0, 2);
    memcpy(security.ies + sizeof(station_rsn) + 2, "\x00\x0f\xac\x06", 4);
    security.ie_length = 28;
    assert(!iwl9000_security_validate(&security));
    security.ies[27] = 11;
    assert(iwl9000_security_validate(&security) == -EOPNOTSUPP);

    station_security(&security);
    security.auth_type = 4;
    security.akm_suite = IWL9000_AKM_SAE;
    security.mfp = 1;
    security.flags |= NET_WLAN_CONNECT_EXTERNAL_AUTH;
    security.ies[19] = 8;
    security.ies[20] = 0xc0;
    assert(!iwl9000_security_validate(&security));
    memcpy(bss.ies, security.ies, security.ie_length);
    bss.ie_size = security.ie_length;
    bss.bss.capability = 0x11;
    assert(!iwl9000_security_match(&security, &bss));
    bss.ies[20] = 0;
    assert(iwl9000_security_match(&security, &bss) == -EACCES);
    bss.ies[20] = 0xc0;
    const uint8_t pmkid[16] = {1,2,3,4,5,6};
    for (unsigned management = 0; management < 2; ++management) {
        struct net_wlan_connect_security copy = security;
        if (management) {
            copy.ies[1] += 6;
            memset(copy.ies + copy.ie_length, 0, 2);
            memcpy(copy.ies + copy.ie_length + 2, "\x00\x0f\xac\x06", 4);
            copy.ie_length += 6;
        }
        memcpy(copy.ies + copy.ie_length, "\xf4\x01\x20", 3);
        copy.ie_length += 3;
        assert(!iwl9000_security_pmkid(&copy, pmkid));
        assert(!iwl9000_security_validate(&copy));
        assert(copy.ies[22] == 1 && !copy.ies[23] && !memcmp(copy.ies + 24, pmkid, 16));
        assert(!memcmp(copy.ies + copy.ie_length - 3, "\xf4\x01\x20", 3));
        if (management) assert(!memcmp(copy.ies + 40, "\x00\x0f\xac\x06", 4));
        struct net_wlan_connect_security once = copy;
        assert(!iwl9000_security_pmkid(&copy, pmkid));
        assert(!memcmp(&copy, &once, sizeof(copy)));
    }
    security.flags &= ~NET_WLAN_CONNECT_EXTERNAL_AUTH;
    assert(iwl9000_security_validate(&security) == -EOPNOTSUPP);
}

/** @brief Check SAE frame identities and MQ normalization for every padding/trailer case. */
static void test_sae_frames(void)
{
    const uint8_t mac[6] = {2,1,2,3,4,5};
    struct iwl9000_peer peer = {.bss = {.network = {.frequency = 2412, .bssid = {2,6,7,8,9,10}}}};
    uint8_t frame[40] = {0xb0};
    memcpy(frame + 4, mac, 6);
    memcpy(frame + 10, peer.bss.network.bssid, 6);
    memcpy(frame + 16, peer.bss.network.bssid, 6);
    frame[24] = 3;
    frame[26] = 1;
    assert(!iwl9000_auth_validate(mac, &peer, frame, sizeof(frame), true));
    assert(iwl9000_auth_validate(mac, &peer, frame, sizeof(frame), false) == -EACCES);
    for (unsigned offset = 0; offset < 30; ++offset) {
        uint8_t before = frame[offset];
        if (offset == 2 || offset == 3 || offset == 23 || offset >= 28) continue;
        if (offset == 1) frame[offset] |= 0x40;
        else if (offset == 22) frame[offset] |= 1;
        else frame[offset] ^= 0x80;
        assert(iwl9000_auth_validate(mac, &peer, frame, sizeof(frame), true) < 0);
        frame[offset] = before;
    }
    for (unsigned pad = 0; pad <= 2; pad += 2) {
        for (unsigned trailer = 0; trailer <= 12; trailer += 4) {
            uint8_t packet[256] = {0}, output[64] = {0};
            struct iwm_rx_mpdu_desc descriptor = {
                .mpdu_len = sizeof(frame) + pad + trailer,
                .mac_flags1 = trailer << IWM_RX_MPDU_MFLG1_MIC_CRC_LEN_SHIFT,
                .mac_flags2 = pad ? IWM_RX_MPDU_MFLG2_PAD : 0,
                .status = IWM_RX_MPDU_RES_STATUS_CRC_OK | IWM_RX_MPDU_RES_STATUS_OVERRUN_OK,
                .v1.channel = 1,
            };
            memcpy(packet, &descriptor, sizeof(descriptor));
            memcpy(packet + sizeof(descriptor), frame, 24);
            memcpy(packet + sizeof(descriptor) + 24 + pad, frame + 24, sizeof(frame) - 24);
            struct iwl9000_notification event = {
                .opcode = IWM_REPLY_RX_MPDU_CMD, .data = packet,
                .size = sizeof(descriptor) + descriptor.mpdu_len,
            };
            uint32_t size = 99;
            assert(iwl9000_auth_receive(mac, &peer, &event, output, sizeof(output), &size) == 1);
            assert(size == sizeof(frame) && !memcmp(frame, output, size));
            assert(iwl9000_auth_receive(mac, &peer, &event, output, 29, &size) == -EMSGSIZE && !size);
            --event.size;
            assert(iwl9000_auth_receive(mac, &peer, &event, output, sizeof(output), &size) == -EBADMSG);
            ++event.size;
            descriptor.v1.channel = 2;
            memcpy(packet, &descriptor, sizeof(descriptor));
            assert(!iwl9000_auth_receive(mac, &peer, &event, output, sizeof(output), &size) && !size);
        }
    }
}

/** @brief Acknowledge the scan and AP-context commands for one real station.
 * @param f Live fixture with a complete command.
 */
static void station_reply(struct fixture *f)
{
    if (f->request[0] == IWM_ADD_STA_KEY && f->request[1] == IWM_LONG_GROUP) {
        key_reply(f);
        return;
    }
    bool auxiliary = f->request[0] == IWM_ADD_STA && f->request[1] == IWM_LONG_GROUP &&
                     f->request[8 + offsetof(struct iwm_add_sta_cmd, sta_id)] == IWL9000_AUX_STA_ID;
    bool aux_queue = f->request[0] == IWM_SCD_QUEUE_CFG && !f->request[1] &&
                     f->request[5] == IWL9000_AUX_STA_ID;
    if (auxiliary || aux_queue || f->request[1] == IWM_LONG_GROUP ||
        f->request[0] == IWM_MCC_UPDATE_CMD) {
        if (f->request[0] == IWM_ADD_STA && !auxiliary) context_reply(f);
        else scan_reply(f);
    }
    else context_reply(f);
}

/** @brief Complete pending client TX when a synchronous flush yields.
 * @param f Live fixture with a single nonaggregated client queue.
 */
static void station_idle(struct fixture *f)
{
    if (!client.context.ready || !f->transport.tx_queued[0]) return;
    uint8_t next = f->transport.tx_producer[0];
    if (station_check_disconnect) {
        const struct iwm_tx_cmd *tx = (const void *)(f->transport.tx_data[0].data +
            (uint32_t)(uint8_t)(next - 1) * IWL9000_TX_SLOT_SIZE + 4);
        const uint8_t *frame = (const uint8_t *)tx + offsetof(struct iwm_tx_cmd, payload);
        assert(frame[0] == 0xc0 && frame[1] == 0x40 && tx->sec_ctl == IWM_TX_CMD_SEC_CCM);
        assert(tx->len == 34 && frame[32] == 3 && !frame[33]);
        ++station_protected_disconnects;
        station_check_disconnect = false;
    }
    inject_tx_completion(client.context.queue, (uint8_t)(next - 1), next, IWM_TX_STATUS_SUCCESS);
}

/** @brief Inject a current AP authentication/association response or beacon.
 * @param opcode Management frame subtype. @param status IEEE response status.
 */
static void station_air_frame(uint8_t opcode, uint16_t status)
{
    uint8_t bytes[IWL9000_PAGE_SIZE];
    uint32_t size = beacon_payload(bytes, false);
    struct iwm_rx_mpdu_desc descriptor;
    memcpy(&descriptor, bytes, sizeof(descriptor));
    uint8_t *frame = bytes + sizeof(descriptor);
    frame[0] = opcode;
    uint8_t *body = frame + 24;
    const uint8_t rates[] = {1, 8, 0x82, 4, 11, 22, 0x8c, 18, 0x98, 36,
                             50, 4, 0xb0, 72, 96, 108, 5, 4, 1, 3, 0, 0};
    if (opcode == 0x80) {
        body[10] = 1;
        memcpy(body + 17, rates, sizeof(rates));
        size = sizeof(descriptor) + 24 + 17 + sizeof(rates);
    } else {
        memcpy(frame + 4, client_radio.nvm.mac, 6);
        memset(body, 0, 6);
        if (opcode == 0xc0 || opcode == 0xa0) {
            body[0] = status;
            body[1] = status >> 8;
            size = sizeof(descriptor) + 26;
        } else if (opcode == 0xb0) {
            body[2] = 2;
            body[4] = status;
            body[5] = status >> 8;
            size = sizeof(descriptor) + 30;
        } else {
            body[0] = 1;
            body[2] = status;
            body[3] = status >> 8;
            body[4] = 7;
            body[5] = 0xc0;
            memcpy(body + 6, rates, 16);
            size = sizeof(descriptor) + 30 + 16;
        }
    }
    if (station_secure_air && (opcode == 0x80 || opcode == 0x10)) {
        body[opcode == 0x80 ? 10 : 0] |= 0x10;
        memcpy(bytes + size, station_rsn, sizeof(station_rsn));
        if (station_sae_air) bytes[size + 19] = 8;
        bytes[size + 20] = station_pmf_capabilities;
        size += sizeof(station_rsn);
    }
    descriptor.mpdu_len = size - sizeof(descriptor);
    memcpy(bytes, &descriptor, sizeof(descriptor));
    inject_event(&fixture, IWM_REPLY_RX_MPDU_CMD, 0, bytes, size);
}

/** @brief Inject an SAE authentication MPDU through the real MQ RX ring.
 * @param transaction Authentication transaction one or two.
 */
static void station_air_sae(uint8_t transaction)
{
    uint8_t bytes[256] = {0};
    struct iwm_rx_mpdu_desc descriptor = {
        .mpdu_len = 40, .v1.channel = 1,
        .status = IWM_RX_MPDU_RES_STATUS_CRC_OK | IWM_RX_MPDU_RES_STATUS_OVERRUN_OK,
    };
    memcpy(bytes, &descriptor, sizeof(descriptor));
    uint8_t *frame = bytes + sizeof(descriptor);
    frame[0] = 0xb0;
    memcpy(frame + 4, client.mac, 6);
    memcpy(frame + 10, client.peer.bss.network.bssid, 6);
    memcpy(frame + 16, client.peer.bss.network.bssid, 6);
    frame[24] = 3;
    frame[26] = transaction;
    inject_event(&fixture, IWM_REPLY_RX_MPDU_CMD, 0, bytes, sizeof(descriptor) + descriptor.mpdu_len);
}

/** @brief Exercise real provider admission, deferred completion and key erasure. */
static void test_station_keys(void)
{
    struct net_wlan_key_request request = {
        .token = 90, .association = 76, .operation = NET_WLAN_KEY_INSTALL,
        .cipher = IWL9000_CIPHER_CCMP, .pairwise = 1, .key_length = 16, .key = {1, 2, 3},
    };
    memcpy(request.peer, client.peer.bss.network.bssid, 6);
    assert(iwl9000_station_key(&client, &request) == -ENOTCONN);
    request.association = 77;
    request.peer[5] ^= 1;
    assert(iwl9000_station_key(&client, &request) == -ENOENT);
    request.peer[5] ^= 1;
    key_version = iwl9000_firmware_api(client.firmware, IWM_UCODE_TLV_API_TKIP_MIC_KEYS) ? 2 : 1;
    expected_key = &request;
    unsigned commands = fixture.commands;
    assert(!iwl9000_station_key(&client, &request));
    assert(fixture.commands == commands && client.key_mailbox.token == request.token);
    assert(iwl9000_station_key(&client, &request) == -EBUSY);
    assert(!iwl9000_station_service(&client));
    assert(!memcmp(&client.key_mailbox, &(struct net_wlan_key_request){0}, sizeof(client.key_mailbox)));
    struct net_wlan_event event;
    assert(iwl9000_station_poll(&client, &event) == 1 && event.type == NET_WLAN_KEY_RESULT &&
           event.token == request.token && !event.error);
    assert(client.keys.slots[IWL9000_KEY_PAIRWISE_SLOT].installed);
    request.operation = NET_WLAN_KEY_REMOVE;
    ++request.token;
    assert(!iwl9000_station_key(&client, &request));
    assert(!iwl9000_station_service(&client));
    assert(iwl9000_station_poll(&client, &event) == 1 && event.type == NET_WLAN_KEY_RESULT && !event.error);
    assert(!client.keys.slots[IWL9000_KEY_PAIRWISE_SLOT].installed);
    expected_key = NULL;
}

/** @brief Inject AP Ethernet data in the real MQ descriptor format.
 * @param protocol Host-order EtherType. @param protected Whether hardware verified CCMP.
 * @param peer_source Whether the Ethernet source is the authenticator.
 * @param channel RX descriptor channel used to test association isolation.
 */
static void station_air_data(uint16_t protocol, bool protected, bool peer_source, uint8_t channel)
{
    uint8_t packet[160] = {0};
    uint8_t *frame = packet + sizeof(struct iwm_rx_mpdu_desc);
    frame[0] = 8;
    frame[1] = protected ? 0x42 : 2;
    memcpy(frame + 4, client.mac, 6);
    memcpy(frame + 10, client.peer.bss.network.bssid, 6);
    memcpy(frame + 16, peer_source ? client.peer.bss.network.bssid : client.mac, 6);
    unsigned body_offset = 24;
    if (protected) {
        frame[24] = 1;
        frame[27] = 0x20;
        body_offset += 8;
    }
    memcpy(frame + body_offset, "\xaa\xaa\x03\0\0\0", 6);
    frame[body_offset + 6] = protocol >> 8;
    frame[body_offset + 7] = protocol;
    memcpy(frame + body_offset + 8, "payload", 7);
    const struct iwm_rx_mpdu_desc descriptor = {
        .mpdu_len = body_offset + 15,
        .v1.channel = channel,
        .status = IWM_RX_MPDU_RES_STATUS_CRC_OK | IWM_RX_MPDU_RES_STATUS_OVERRUN_OK |
                  (protected ? IWM_RX_MPDU_RES_STATUS_SEC_CCM_ENC |
                   IWM_RX_MPDU_RES_STATUS_DEC_DONE | IWM_RX_MPDU_RES_STATUS_MIC_OK : 0),
    };
    memcpy(packet, &descriptor, sizeof(descriptor));
    inject_event(&fixture, IWM_REPLY_RX_MPDU_CMD, 0, packet, sizeof(descriptor) + descriptor.mpdu_len);
}

/** @brief Verify WPA2/SAE discovery, external-auth ordering, PMF and key teardown.
 * @param base Parsed fixture firmware copied for the station.
 */
static void test_station_secure(struct iwl9000_firmware base)
{
    for (unsigned scenario = 0; scenario < 11; ++scenario) {
        bool sae = scenario >= 6;
        unsigned no_encrypt = scenario & 1u, mfp = sae ? 1 : scenario / 2;
        reset_fixture();
        memset(&client, 0, sizeof(client));
        memset(&client_radio, 0, sizeof(client_radio));
        struct iwl9000_firmware firmware = scan_firmware(base, 6, true, false);
        if (mfp) firmware.flags |= IWM_UCODE_TLV_FLAGS_MFP;
        scan_profile(&client_radio.nvm, &client_radio.regulatory);
        expected_scan = &client_radio.scan;
        expected_context = &client.context;
        context_variant = context_failure = scan_reply_variant = 0;
        context_early = true;
        scan_early_complete = false;
        assert(!boot(&firmware));
        assert(!iwl9000_transport_start_commands(&fixture.transport, &firmware));
        fixture.transport.image_type = IWL9000_IMAGE_RUNTIME;
        fixture.make_reply = station_reply;
        fixture.idle_events = station_idle;
        assert(!iwl9000_scan_initialize(&client_radio.scan, &fixture.transport, &firmware,
                                          &client_radio.nvm, &client_radio.regulatory));
        client_radio.phase = IWL9000_RADIO_FIRMWARE_READY;
        assert(!iwl9000_station_initialize(&client, &client_radio, &fixture.transport, &firmware));
        struct net_wlan_request connect = {
            .token = 77, .command = NET_WLAN_CONNECT,
            .target = {.ssid_len = 3, .ssid = {'a', 0, 'b'}},
        };
        station_security(&connect.security);
        connect.security.mfp = mfp;
        connect.security.ies[20] = mfp == 1 ? 0xc0 : mfp == 2 ? 0x80 : 0;
        if (sae) {
            connect.security.auth_type = 4;
            connect.security.akm_suite = IWL9000_AKM_SAE;
            connect.security.flags |= NET_WLAN_CONNECT_EXTERNAL_AUTH;
            connect.security.ies[19] = 8;
        }
        station_sae_air = sae;
        station_pmf_capabilities = mfp ? 0xc0 : 0;
        key_mfp = mfp != 0;
        if (no_encrypt) connect.security.flags |= NET_WLAN_CONNECT_CONTROL_PORT_NO_ENCRYPT;
        assert(!iwl9000_station_submit(&client, &connect));
        assert(!iwl9000_station_service(&client));
        station_secure_air = true;
        station_air_frame(0x80, 0);
        const struct iwm_umac_scan_complete complete = {.status = IWM_SCAN_OFFLOAD_COMPLETED};
        inject_event(&fixture, IWM_SCAN_COMPLETE_UMAC, 0, &complete, sizeof(complete));
        assert(!iwl9000_station_service(&client));
        assert(client.phase == IWL9000_STATION_AUTH && client.auth_sent);
        if (sae) {
            struct net_wlan_event event;
            assert(iwl9000_station_poll(&client, &event) == 1 &&
                   event.type == NET_WLAN_EXTERNAL_AUTH_START && event.token == connect.token);
            assert(client.auth_token == connect.token && !fixture.transport.tx_queued[0]);
            station_air_frame(0xb0, 0);
            station_air_sae(1);
            assert(!iwl9000_station_service(&client) && client.phase == IWL9000_STATION_AUTH);
            assert(iwl9000_station_poll_info(&client, &event, &client_ies) == 1 &&
                   event.type == NET_WLAN_MGMT_RECEIVED && client_ies.length == 40 &&
                   client_ies.bytes[24] == 3 && client_ies.bytes[26] == 1);
            uint8_t frame[40] = {0xb0};
            memcpy(frame + 4, client.peer.bss.network.bssid, 6);
            memcpy(frame + 10, client.mac, 6);
            memcpy(frame + 16, client.peer.bss.network.bssid, 6);
            frame[24] = 3;
            frame[26] = 2;
            struct net_wlan_auth_request auth = {
                .token = connect.token + 1, .operation = NET_WLAN_AUTH_TRANSMIT,
                .no_ack = true, .frame = frame, .length = sizeof(frame),
            };
            assert(iwl9000_station_auth(&client, &auth) == -ENOTCONN);
            auth.token = connect.token;
            auth.no_ack = false;
            assert(iwl9000_station_auth(&client, &auth) == -EOPNOTSUPP);
            auth.no_ack = true;
            auth.frequency = 2437;
            assert(iwl9000_station_auth(&client, &auth) == -EINVAL);
            auth.frequency = client.peer.bss.network.frequency;
            frame[4] ^= 2;
            assert(iwl9000_station_auth(&client, &auth) == -EACCES);
            frame[4] ^= 2;
            for (unsigned i = 0; i < IWL9000_AUTH_TX_SLOTS; ++i)
                assert(!iwl9000_station_auth(&client, &auth));
            assert(iwl9000_station_auth(&client, &auth) == -ENOBUFS);
            assert(client.auth_count == IWL9000_AUTH_TX_SLOTS);
            if (scenario >= 9) {
                if (scenario == 9) fixture.clock = client.deadline_us;
                else {
                    const struct net_wlan_request cancel = {
                        .token = 123, .command = NET_WLAN_DISCONNECT, .reason = 3,
                    };
                    assert(!iwl9000_station_submit(&client, &cancel));
                }
                assert(!iwl9000_station_service(&client));
                assert(!client.auth_token && !client.auth_count && !iwl9000_station_ready(&client));
                assert(iwl9000_station_auth(&client, &auth) == -ENOTCONN);
                assert(iwl9000_station_poll(&client, &event) == 1 &&
                    event.type == (scenario == 9 ? NET_WLAN_CONNECT_RESULT : NET_WLAN_LINK_LOST));
                goto secure_cleanup;
            }
            struct net_wlan_auth_request status = {
                .token = connect.token, .operation = NET_WLAN_AUTH_STATUS,
                .status = scenario == 8 ? 77 : 0, .has_pmkid = scenario == 7,
                .pmkid = {1,2,3,4},
            };
            assert(!iwl9000_station_auth(&client, &status));
            assert(iwl9000_station_auth(&client, &auth) == -ENOTCONN);
            assert(iwl9000_station_auth(&client, &status) == -ENOTCONN);
            assert(!iwl9000_station_service(&client));
            assert(client.phase == IWL9000_STATION_AUTH && !client.auth_count);
            unsigned last = (fixture.transport.tx_producer[0] - 1u) & 255u;
            const struct iwm_tx_cmd *confirm = (const void *)(fixture.transport.tx_data[0].data +
                last * IWL9000_TX_SLOT_SIZE + 4);
            assert(confirm->len == sizeof(frame));
            assert(!memcmp((const uint8_t *)confirm + offsetof(struct iwm_tx_cmd, payload), frame, sizeof(frame)));
            assert(!iwl9000_station_service(&client));
            if (scenario == 8) {
                assert(iwl9000_station_poll(&client, &event) == 1 &&
                       event.type == NET_WLAN_CONNECT_RESULT && event.status == 77);
                assert(!client.auth_token && !client.auth_count && !iwl9000_station_ready(&client));
                goto secure_cleanup;
            }
            if (status.has_pmkid) {
                assert(!iwl9000_security_pmkid(&connect.security, status.pmkid));
                assert(client.security.ie_length == connect.security.ie_length);
            }
        } else station_air_frame(0xb0, 0);
        assert(!iwl9000_station_service(&client));
        assert(client.phase == IWL9000_STATION_ASSOC);
        unsigned slot = (fixture.transport.tx_producer[0] - 1u) & 255u;
        const struct iwm_tx_cmd *tx = (const void *)(fixture.transport.tx_data[0].data + slot * IWL9000_TX_SLOT_SIZE + 4);
        const uint8_t *sent = (const uint8_t *)tx + offsetof(struct iwm_tx_cmd, payload);
        assert(sent[24] & 0x10);
        assert(!memcmp(sent + tx->len - connect.security.ie_length,
                       connect.security.ies, connect.security.ie_length));
        station_air_frame(0x10, 0);
        station_air_frame(0x80, 0);
        assert(!iwl9000_station_service(&client));
        struct net_wlan_event event;
        assert(iwl9000_station_poll_info(&client, &event, &client_ies) == 1);
        assert(event.type == NET_WLAN_SCAN_BSS && client_ies.length && !client_ies.request_length);
        assert(iwl9000_station_poll_info(&client, &event, &client_ies) == 1);
        assert(event.type == NET_WLAN_CONNECT_RESULT && !event.status && client_ies.request_length);
        assert(client.security.wpa_versions && !client.current.command && iwl9000_station_ready(&client));
        uint8_t ethernet[64] = {0}, received[64];
        memcpy(ethernet, client.peer.bss.network.bssid, 6);
        memcpy(ethernet + 6, client.mac, 6);
        ethernet[12] = 8;
        unsigned queued = fixture.transport.tx_queued[0];
        assert(!iwl9000_station_send(&client, ethernet, sizeof(ethernet)));
        assert(!iwl9000_station_service(&client) && !client.tx_count);
        assert(fixture.transport.tx_queued[0] == queued);
        ethernet[12] = 0x88;
        ethernet[13] = 0x8e;
        assert(!iwl9000_station_send(&client, ethernet, sizeof(ethernet)));
        assert(!iwl9000_station_service(&client));
        slot = (fixture.transport.tx_producer[0] - 1u) & 255u;
        tx = (const void *)(fixture.transport.tx_data[0].data + slot * IWL9000_TX_SLOT_SIZE + 4);
        sent = (const uint8_t *)tx + offsetof(struct iwm_tx_cmd, payload);
        assert(!tx->sec_ctl && !(sent[1] & 0x40));
        station_air_data(0x800, false, true, 1);
        station_air_data(0x888e, false, false, 1);
        station_air_data(0x888e, false, true, 1);
        assert(!iwl9000_station_service(&client));
        uint32_t size;
        assert(iwl9000_station_receive(&client, received, sizeof(received), &size) == 1);
        assert(received[12] == 0x88 && received[13] == 0x8e);
        assert(!iwl9000_station_receive(&client, received, sizeof(received), &size));
        struct net_wlan_key_request key = {
            .token = 100, .association = 77, .operation = NET_WLAN_KEY_INSTALL,
            .cipher = IWL9000_CIPHER_CCMP, .pairwise = 1, .key_length = 16, .key = {1,2,3},
        };
        memcpy(key.peer, client.peer.bss.network.bssid, 6);
        key_version = iwl9000_firmware_api(&firmware, IWM_UCODE_TLV_API_TKIP_MIC_KEYS) ? 2 : 1;
        expected_key = &key;
        assert(!iwl9000_station_key(&client, &key));
        assert(!iwl9000_station_service(&client));
        assert(iwl9000_station_poll(&client, &event) == 1 && event.type == NET_WLAN_KEY_RESULT && !event.error);
        assert(!iwl9000_station_send(&client, ethernet, sizeof(ethernet)));
        assert(!iwl9000_station_service(&client));
        slot = (fixture.transport.tx_producer[0] - 1u) & 255u;
        tx = (const void *)(fixture.transport.tx_data[0].data + slot * IWL9000_TX_SLOT_SIZE + 4);
        assert(tx->sec_ctl == (no_encrypt ? 0 : IWM_TX_CMD_SEC_CCM));
        ethernet[12] = 8;
        ethernet[13] = 0;
        assert(!iwl9000_station_send(&client, ethernet, sizeof(ethernet)));
        assert(!iwl9000_station_service(&client));
        slot = (fixture.transport.tx_producer[0] - 1u) & 255u;
        tx = (const void *)(fixture.transport.tx_data[0].data + slot * IWL9000_TX_SLOT_SIZE + 4);
        sent = (const uint8_t *)tx + offsetof(struct iwm_tx_cmd, payload);
        assert(tx->sec_ctl == IWM_TX_CMD_SEC_CCM && (sent[1] & 0x40));
        station_air_data(0x800, true, true, 6);
        assert(!iwl9000_station_service(&client));
        assert(!client.keys.slots[IWL9000_KEY_PAIRWISE_SLOT].receive_pn[16]);
        assert(!iwl9000_station_receive(&client, received, sizeof(received), &size));
        station_air_data(0x800, false, true, 1);
        station_air_data(0x800, true, true, 1);
        station_air_data(0x800, true, true, 1);
        assert(!iwl9000_station_service(&client));
        assert(iwl9000_station_receive(&client, received, sizeof(received), &size) == 1);
        assert(received[12] == 8 && !received[13]);
        assert(!iwl9000_station_receive(&client, received, sizeof(received), &size));
        if (mfp) {
            station_air_frame(0xc0, 3);
            assert(!iwl9000_station_service(&client));
            assert(iwl9000_station_ready(&client) && !client.pmf.active);
            station_air_frame(0xa0, 6);
            assert(!iwl9000_station_service(&client));
            assert(client.pmf.active && client.pmf.count && iwl9000_station_ready(&client));
            struct net_wlan_request scan = {.token = 120, .command = NET_WLAN_SCAN};
            assert(!iwl9000_station_submit(&client, &scan));
            assert(!iwl9000_station_service(&client));
            assert(iwl9000_station_poll(&client, &event) == 1 &&
                   event.type == NET_WLAN_SCAN_DONE && event.status);
            assert(!client_radio.scan.active && client.pmf.active);
            uint8_t packet[256], action[4] = {8, 1};
            memcpy(action + 2, &client.pmf.transactions[0], 2);
            struct iwl9000_notification query = pmf_packet(packet, &client.peer, client.mac,
                0xd0, 1, 1, action, 4, false, 0, NULL, 0);
            inject_event(&fixture, IWM_REPLY_RX_MPDU_CMD, 0, query.data, query.size);
            assert(!iwl9000_station_service(&client));
            assert(!client.pmf.active && iwl9000_station_ready(&client));
        }
        const struct net_wlan_request disconnect = {
            .token = 101, .command = NET_WLAN_DISCONNECT, .reason = 3,
        };
        unsigned protected_before = station_protected_disconnects;
        station_check_disconnect = mfp != 0;
        assert(!iwl9000_station_submit(&client, &disconnect));
        assert(!iwl9000_station_service(&client));
        assert(iwl9000_station_poll(&client, &event) == 1 && event.type == NET_WLAN_LINK_LOST);
        assert(!memcmp(&client.keys, &(struct iwl9000_keys){0}, sizeof(client.keys)));
        assert(!client.security.wpa_versions);
        assert(station_protected_disconnects == protected_before + (mfp != 0));
secure_cleanup:
        iwl9000_station_cancel(&client);
        assert(!iwl9000_transport_stop(&fixture.transport));
        iwl9000_station_detach(&client);
        assert(!iwl9000_transport_release(&fixture.transport));
        expected_key = NULL;
        station_secure_air = false;
        station_sae_air = false;
        station_pmf_capabilities = 0;
        key_mfp = false;
    }
}

/** @brief Exercise channel admission and per-TID Retry duplicate suppression.
 * The real connected station must deliver new unicast sequence numbers, retain
 * non-Retry and multicast traffic, and keep rejected-channel packets out of
 * its sequence history. Expected deliveries are independent wire fixtures.
 */
static void test_station_rx_admission(void)
{
    static const struct {
        uint16_t sequence;
        uint8_t subtype, tid, channel;
        bool retry, group, deliver;
    } cases[] = {
        {0xfff0, 8,    0, 1, true,  false, true},
        {0xfff0, 8,    0, 1, true,  false, false},
        {0x0000, 8,    0, 1, false, false, true},
        {0x0000, 8,    0, 1, true,  false, false},
        {0x0000, 8,    0, 1, false, false, true},
        {0x0010, 8,    0, 6, true,  false, false},
        {0x0010, 8,    0, 1, true,  false, true},
        {0x0010, 8,    0, 1, true,  false, false},
        {0x0010, 0x88, 0, 1, true,  false, true},
        {0x0010, 0x88, 5, 1, true,  false, true},
        {0x0010, 0x88, 0, 1, true,  false, false},
        {0x0020, 8,    0, 1, true,  false, true},
        {0x0020, 0x88, 0, 1, true,  false, true},
        {0x0020, 0x88, 5, 6, true,  false, false},
        {0x0020, 0x88, 5, 1, true,  false, true},
        {0x0020, 0x88, 5, 1, true,  false, false},
        {0x0030, 8,    0, 1, true,  true,  true},
        {0x0030, 8,    0, 1, true,  true,  true},
        {0x0020, 8,    0, 1, true,  false, false},
        {0x0040, 0x88, 15, 1, true, false, true},
        {0x0040, 0x88, 15, 1, true, false, false},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        uint8_t packet[128] = {0}, received[64];
        uint8_t *frame = packet + sizeof(struct iwm_rx_mpdu_desc);
        frame[0] = cases[i].subtype;
        frame[1] = 2 | (cases[i].retry ? 8 : 0);
        memcpy(frame + 4, cases[i].group ? (uint8_t[6]){255,255,255,255,255,255} : client.mac, 6);
        memcpy(frame + 10, client.peer.bss.network.bssid, 6);
        memcpy(frame + 16, client.mac, 6);
        memcpy(frame + 22, &cases[i].sequence, 2);
        unsigned header_size = cases[i].subtype == 0x88 ? 26 : 24;
        if (header_size == 26) frame[24] = cases[i].tid;
        memcpy(frame + header_size, "\xaa\xaa\x03\x00\x00\x00\x08\x00payload", 15);
        const struct iwm_rx_mpdu_desc descriptor = {
            .mpdu_len = header_size + 15,
            .v1.channel = cases[i].channel,
            .status = IWM_RX_MPDU_RES_STATUS_CRC_OK | IWM_RX_MPDU_RES_STATUS_OVERRUN_OK,
        };
        memcpy(packet, &descriptor, sizeof(descriptor));
        inject_event(&fixture, IWM_REPLY_RX_MPDU_CMD, 0, packet, sizeof(descriptor) + descriptor.mpdu_len);
        assert(!iwl9000_station_service(&client));
        uint32_t size = 99;
        assert(iwl9000_station_receive(&client, received, sizeof(received), &size) == cases[i].deliver);
        if (cases[i].deliver) assert(size == 21 && !memcmp(received + 14, "payload", 7));
        else assert(!size);
    }
}

/** @brief Exercise open-network station association and data lifecycle.
 * @param base Parsed fixture firmware copied for each failure scenario.
 */
static void test_station(struct iwl9000_firmware base)
{
    for (unsigned variant = 0; variant < 14; ++variant) {
        reset_fixture();
        memset(&client, 0, sizeof(client));
        memset(&client_radio, 0, sizeof(client_radio));
        struct iwl9000_firmware firmware = scan_firmware(base, 6, true, false);
        scan_profile(&client_radio.nvm, &client_radio.regulatory);
        expected_scan = &client_radio.scan;
        expected_context = &client.context;
        context_variant = context_failure = scan_reply_variant = 0;
        if (variant == 9 || variant == 10 || variant == 13) context_variant = 7;
        if (variant == 11 || variant == 12) context_variant = 9;
        context_early = variant != 10 && variant != 12 && variant != 13;
        scan_early_complete = false;
        assert(!boot(&firmware));
        assert(!iwl9000_transport_start_commands(&fixture.transport, &firmware));
        fixture.transport.image_type = IWL9000_IMAGE_RUNTIME;
        fixture.make_reply = station_reply;
        fixture.idle_events = station_idle;
        assert(!iwl9000_scan_initialize(&client_radio.scan, &fixture.transport, &firmware,
                                          &client_radio.nvm, &client_radio.regulatory));
        client_radio.phase = IWL9000_RADIO_FIRMWARE_READY;
        assert(!iwl9000_station_initialize(&client, &client_radio, &fixture.transport, &firmware));
        struct net_wlan_request request = {
            .token = 77, .command = NET_WLAN_CONNECT,
            .target = {.ssid_len = 3, .ssid = {'a', 0, 'b'}},
        };
        assert(!iwl9000_station_submit(&client, &request));
        assert(iwl9000_station_submit(&client, &request) == -EBUSY);
        assert(!iwl9000_station_service(&client));
        assert(client.phase == IWL9000_STATION_SCAN && !iwl9000_station_ready(&client));
        station_air_frame(0x80, 0);
        const struct iwm_umac_scan_complete complete = {.status = IWM_SCAN_OFFLOAD_COMPLETED};
        inject_event(&fixture, IWM_SCAN_COMPLETE_UMAC, 0, &complete, sizeof(complete));
        assert(!iwl9000_station_service(&client));
        struct net_wlan_event event;
        if (variant == 10 || variant == 12 || variant == 13) {
            assert(client.phase == IWL9000_STATION_AUTH && !client.auth_sent);
            assert(!client.context.time_event_started && !iwl9000_station_ready(&client));
            assert(client.context.time_event_response_received);
            assert(!iwl9000_station_poll(&client, &event));
            context_event(&fixture, IWM_TE_V2_NOTIF_HOST_EVENT_START,
                          client.context.time_event_id + 1, 1);
            assert(!iwl9000_station_service(&client) && !client.auth_sent);
            if (variant == 13) fixture.clock = client.deadline_us;
            else context_event(&fixture, IWM_TE_V2_NOTIF_HOST_EVENT_START,
                               client.context.time_event_id, variant != 12);
            assert(!iwl9000_station_service(&client));
        }
        if (variant >= 11) {
            assert(client.phase == IWL9000_STATION_IDLE && client.online && !client.auth_sent);
            assert(!client.context.phy_active && !client.context.mac_active &&
                   !client.context.bound && !client.context.station_active);
            assert(fixture.transport.state == IWL9000_TRANSPORT_ALIVE &&
                   !iwl9000_transport_error(&fixture.transport));
            assert(iwl9000_station_poll(&client, &event) == 1);
            assert(event.type == NET_WLAN_CONNECT_RESULT && event.status == 1 && event.token == 77);
            assert(event.timed_out == (variant == 13));
            assert(!iwl9000_station_poll(&client, &event));
            context_variant = 0;
            context_early = true;
            request.token = 87;
            assert(!iwl9000_station_submit(&client, &request));
            assert(!iwl9000_station_service(&client) && client.phase == IWL9000_STATION_SCAN);
            station_air_frame(0x80, 0);
            inject_event(&fixture, IWM_SCAN_COMPLETE_UMAC, 0, &complete, sizeof(complete));
            assert(!iwl9000_station_service(&client));
        }
        assert(client.phase == IWL9000_STATION_AUTH && client.auth_sent);
        if (variant == 9 || variant == 10)
            assert(client.context.time_event_response_received && !client.context.time_event_response.status);
        assert(!iwl9000_station_poll(&client, &event));
        if (variant == 1) {
            fixture.clock = client.deadline_us;
            assert(!iwl9000_station_service(&client));
            assert(iwl9000_station_poll(&client, &event) == 1 && event.status && event.timed_out);
        } else if (variant == 2) {
            request.command = NET_WLAN_DISCONNECT;
            request.token = 78;
            request.reason = 3;
            assert(!iwl9000_station_submit(&client, &request));
            assert(!iwl9000_station_service(&client));
            assert(iwl9000_station_poll(&client, &event) == 1 && event.token == 78 && event.type == NET_WLAN_LINK_LOST);
        } else {
            station_air_frame(0xb0, variant == 3 ? 13 : 0);
            assert(!iwl9000_station_service(&client));
            if (variant == 3) {
                assert(iwl9000_station_poll(&client, &event) == 1 && event.status == 13);
            } else {
                assert(client.phase == IWL9000_STATION_ASSOC);
                station_air_frame(0x10, variant == 4 ? 17 : 0);
                station_air_frame(0x80, 0);
                assert(!iwl9000_station_service(&client));
                if (variant != 4) {
                    assert(iwl9000_station_poll_info(&client, &event, &client_ies) == 1);
                    assert(event.type == NET_WLAN_SCAN_BSS && event.token == request.token);
                    assert(client_ies.length && !client_ies.request_length);
                }
                assert(iwl9000_station_poll_info(&client, &event, &client_ies) == 1);
                assert(client_ies.length && client_ies.request_length);
                assert(!memcmp(client_ies.bytes + client_ies.length, client.association_ies,
                               client_ies.request_length));
                assert(event.token == request.token && event.type == NET_WLAN_CONNECT_RESULT);
                if (variant == 4) assert(event.status == 17);
                else {
                    assert(!event.status && iwl9000_station_ready(&client));
                    assert(iwl9000_station_submit(&client, &request) == -EALREADY);
                    assert(iwl9000_station_ready(&client) && client.context.associated);
                    if (!variant) test_station_keys();
                    uint8_t ethernet[64] = {0}, received[64];
                    memcpy(ethernet, "\xff\xff\xff\xff\xff\xff", 6);
                    memcpy(ethernet + 6, client_radio.nvm.mac, 6);
                    ethernet[12] = 8;
                    for (unsigned i = 0; i < IWL9000_STATION_SLOTS; ++i)
                        assert(!iwl9000_station_send(&client, ethernet, sizeof(ethernet)));
                    assert(iwl9000_station_send(&client, ethernet, sizeof(ethernet)) == -ENOBUFS);
                    if (variant == 8) {
                        uint16_t queued = fixture.transport.tx_queued[0];
                        client.transmit[client.tx_read].association = 76;
                        assert(!iwl9000_station_service(&client) && client.tx_count == 16);
                        assert(fixture.transport.tx_queued[0] == queued + 15);
                    } else {
                        assert(!iwl9000_station_service(&client) && client.tx_count == 16);
                    }
                    assert(!iwl9000_station_service(&client) && !client.tx_count);
                    uint8_t bytes[128] = {0};
                    struct iwm_rx_mpdu_desc descriptor = {
                        .mpdu_len = 24 + 8 + 7,
                        .v1.channel = 1,
                        .status = IWM_RX_MPDU_RES_STATUS_CRC_OK | IWM_RX_MPDU_RES_STATUS_OVERRUN_OK,
                    };
                    memcpy(bytes, &descriptor, sizeof(descriptor));
                    uint8_t *frame = bytes + sizeof(descriptor);
                    frame[0] = 8;
                    frame[1] = 2;
                    memcpy(frame + 4, client_radio.nvm.mac, 6);
                    memcpy(frame + 10, client.peer.bss.network.bssid, 6);
                    memcpy(frame + 16, client_radio.nvm.mac, 6);
                    memcpy(frame + 24, "\xaa\xaa\x03\x00\x00\x00\x08\x00payload", 15);
                    inject_event(&fixture, IWM_REPLY_RX_MPDU_CMD, 0, bytes, sizeof(descriptor) + descriptor.mpdu_len);
                    assert(!iwl9000_station_service(&client));
                    uint32_t size;
                    assert(iwl9000_station_receive(&client, received, 20, &size) == -EMSGSIZE && !size);
                    assert(iwl9000_station_receive(&client, received, sizeof(received), &size) == 1);
                    assert(size == 21 && !memcmp(received + 14, "payload", 7));
                    test_station_rx_admission();
                    if (!variant) {
                        request.command = NET_WLAN_SCAN;
                        request.token = 82;
                        assert(!iwl9000_station_submit(&client, &request));
                        assert(!iwl9000_station_service(&client));
                        station_air_frame(0x80, 0);
                        inject_event(&fixture, IWM_SCAN_COMPLETE_UMAC, 0,
                                      &complete, sizeof(complete));
                        assert(!iwl9000_station_service(&client));
                        assert(iwl9000_station_poll_info(&client, &event, &client_ies) == 1);
                        assert(event.type == NET_WLAN_SCAN_BSS && client_ies.length);
                        assert(client_ies.length == client_radio.scan.results[0].ie_size);
                        assert(!memcmp(client_ies.bytes, client_radio.scan.results[0].ies, client_ies.length));
                        assert(iwl9000_station_poll_info(&client, &event, &client_ies) == 1);
                        assert(event.type == NET_WLAN_SCAN_DONE && !client_ies.length);
                        client_ies.length = 99;
                        assert(!iwl9000_station_poll_info(&client, &event, &client_ies) && !client_ies.length);
                    }
                    if (variant == 6 || variant == 7) {
                        request.command = NET_WLAN_SCAN;
                        request.token = 80;
                        assert(!iwl9000_station_submit(&client, &request));
                        assert(!iwl9000_station_service(&client));
                        assert(client_radio.scan.active && client.context.associated);
                        if (variant == 6) station_air_frame(0xc0, 8);
                        else {
                            request.command = NET_WLAN_DISCONNECT;
                            request.token = 81;
                            assert(!iwl9000_station_submit(&client, &request));
                        }
                        assert(!iwl9000_station_service(&client));
                        assert(!iwl9000_station_ready(&client) && client_radio.scan.aborting);
                        inject_event(&fixture, IWM_SCAN_COMPLETE_UMAC, 0,
                                      &complete, sizeof(complete));
                        assert(!iwl9000_station_service(&client));
                        if (variant == 6) {
                            assert(iwl9000_station_poll(&client, &event) == 1 &&
                                   event.type == NET_WLAN_SCAN_DONE && event.token == 80 && event.status);
                        }
                        assert(iwl9000_station_poll(&client, &event) == 1 && event.type == NET_WLAN_LINK_LOST);
                        assert(event.token == (variant == 6 ? 77 : 81));
                        if (variant == 6) assert(event.reason == 8);
                        assert(!client.current.command && !client.response_pending);
                    } else if (variant == 5) {
                        fixture.clock = client.last_beacon_us + UINT64_C(100000000);
                        assert(!iwl9000_station_service(&client));
                        assert(!iwl9000_station_ready(&client));
                        assert(iwl9000_station_poll(&client, &event) == 1 && event.reason == 4 && event.token == 77);
                    } else {
                        request.command = NET_WLAN_DISCONNECT;
                        request.token = 79;
                        assert(!iwl9000_station_submit(&client, &request));
                        assert(!iwl9000_station_ready(&client));
                        assert(iwl9000_station_send(&client, ethernet, sizeof(ethernet)) == -ENETDOWN);
                        assert(!iwl9000_station_service(&client));
                        assert(iwl9000_station_poll(&client, &event) == 1 && event.token == 79);
                    }
                }
            }
        }
        assert(!iwl9000_station_ready(&client) && !client.context.phy_active);
        iwl9000_station_cancel(&client);
        assert(iwl9000_station_submit(&client, &request) == -ENETDOWN);
        assert(!iwl9000_transport_stop(&fixture.transport));
        iwl9000_station_detach(&client);
        iwl9000_scan_detach(&client_radio.scan, &fixture.transport);
        assert(!fixture.transport.notification);
        assert(!iwl9000_transport_release(&fixture.transport));
    }
    expected_context = &station_context;
}

static struct iwl9000_radio radio;
static unsigned rejected_command;
static bool reject_init_stop;

/** @brief Validate the full INIT/runtime sequence using the same command rings.
 * @param f Fixture containing a serialized command from the production radio.
 */
static void radio_reply(struct fixture *f)
{
    f->reply_variant = f->commands == rejected_command ? 1 : 0;
    f->reply_size = 0;
    if (f->reply_variant) return;
    if (radio.phase == IWL9000_RADIO_FIRMWARE_READY) {
        context_reply(f);
        return;
    }
    if (f->request[0] == IWM_NVM_ACCESS_CMD && !f->request[1]) {
        assert(f->transport.image_type == IWL9000_IMAGE_INIT && radio.phase == IWL9000_RADIO_NVM);
        nvm_reply(f);
    } else if (!f->request[1] && (f->request[0] == IWM_REPLY_SF_CFG_CMD ||
               f->request[0] == IWM_TX_ANT_CONFIGURATION_CMD ||
               f->request[0] == IWM_PHY_CONFIGURATION_CMD || f->request[0] == IWM_PHY_DB_CMD)) {
        if (f->request[0] == IWM_PHY_DB_CMD) {
            assert(f->transport.image_type == IWL9000_IMAGE_RUNTIME && radio.phase == IWL9000_RADIO_RUNTIME_PHY);
            assert(replayed < 4);
        }
        if (f->request[0] == IWM_PHY_CONFIGURATION_CMD && f->transport.image_type == IWL9000_IMAGE_RUNTIME)
            assert(replayed == 4);
        calibration_reply(f);
        if (reject_init_stop && f->request[0] == IWM_PHY_CONFIGURATION_CMD)
            f->stop_stuck = true;
    } else if (f->request[0] == IWM_FW_PAGING_BLOCK_CMD && f->request[1] == IWM_LONG_GROUP) {
        assert(f->transport.image_type == IWL9000_IMAGE_RUNTIME);
        paging_reply(f);
    } else if (f->request[0] == IWM_BT_CONFIG && !f->request[1]) {
        assert(radio.phase == IWL9000_RADIO_RUNTIME_CONFIG);
        assert(f->request_size == 4 + sizeof(struct iwm_bt_coex_cmd));
        assert(iwl9000_get_le32(f->request + 4) == IWM_BT_COEX_WIFI);
        assert(iwl9000_get_le32(f->request + 8) == IWM_BT_COEX_HIGH_BAND_RET);
    } else if (f->request[0] == IWM_SOC_CONFIGURATION_CMD && f->request[1] == IWM_SYSTEM_GROUP) {
        assert(f->request_size == 8 + sizeof(struct iwm_soc_configuration_cmd));
        assert(!iwl9000_get_le32(f->request + 8) && iwl9000_get_le32(f->request + 12) == 650);
    } else if (f->request[0] == IWM_DQA_ENABLE_CMD && f->request[1] == IWM_DATA_PATH_GROUP) {
        assert(f->request_size == 8 + sizeof(struct iwm_dqa_enable_cmd));
        assert(iwl9000_get_le32(f->request + 8) == f->transport.command_queue);
    } else if (f->request[0] == IWM_MCC_UPDATE_CMD && !f->request[1]) {
        assert(radio.phase == IWL9000_RADIO_REGULATORY);
        regulatory_reply(f);
    } else if (radio.phase == IWL9000_RADIO_SCAN_SETUP) {
        expected_scan = &radio.scan;
        scan_reply(f);
    } else {
        assert(f->request[0] == IWM_TEMP_REPORTING_THRESHOLDS_CMD && f->request[1] == IWM_PHY_OPS_GROUP);
        assert(f->request_size == 8 + sizeof(struct iwm_temp_report_ths_cmd));
        for (unsigned i = 8; i < f->request_size; ++i) assert(!f->request[i]);
    }
}

/** @brief Exercise complete firmware initialization and every command failure.
 * @param firmware Borrowed INIT metadata extended with a paged runtime image.
 */
static void test_radio(struct iwl9000_firmware firmware)
{
    uint8_t sw[10] = {0}, phy[8] = {0}, regulatory[0xa10] = {0}, override[8] = {0};
    static uint8_t scratch[IWL9000_NVM_SECTION_MAX];
    const uint8_t mac[6] = {0x50, 0x3e, 0xaa, 0x0b, 0x12, 0x34};
    uint32_t value = 0xe39;
    memcpy(sw, &value, sizeof(value));
    sw[6] = 1;
    value = 0x11000000;
    memcpy(phy, &value, sizeof(value));
    phy[4] = 3;
    regulatory[0] = IWM_NVM_CHANNEL_VALID;
    regulatory[IWM_NVM_LAR_OFFSET_8000 * 2] = 1;
    memcpy(override + 2, mac, sizeof(mac));
    firmware.images[IWL9000_IMAGE_RUNTIME] = firmware.images[IWL9000_IMAGE_INIT];
    struct iwl9000_fw_image *runtime = &firmware.images[IWL9000_IMAGE_RUNTIME];
    runtime->count = 4;
    runtime->paging_index = 2;
    runtime->sections[2] = (struct iwl9000_fw_section){paging_css, 0, sizeof(paging_css)};
    runtime->sections[3] = (struct iwl9000_fw_section){paging_bytes, 0, 241664};
    firmware.paging_size = runtime->sections[3].size;
    const unsigned features[] = {IWM_UCODE_TLV_CAPA_DQA_SUPPORT,
        IWM_UCODE_TLV_CAPA_SOC_LATENCY_SUPPORT, IWM_UCODE_TLV_CAPA_CT_KILL_BY_FW,
        IWM_UCODE_TLV_CAPA_LAR_SUPPORT, IWM_UCODE_TLV_CAPA_LAR_SUPPORT_V3,
        IWM_UCODE_TLV_CAPA_LAR_MULTI_MCC, IWM_UCODE_TLV_CAPA_UMAC_SCAN};
    for (unsigned i = 0; i < sizeof(features) / sizeof(features[0]); ++i)
        firmware.capabilities[features[i] / 32] |= 1u << (features[i] % 32);
    firmware.scan_channels = 52;
    firmware.probe_limit = 512;
    expected_database = &radio.database;
    unsigned command_count = 0;
    for (unsigned variant = 0; variant <= command_count + 1; ++variant) {
        reset_fixture();
        fixture.registers[0x388 / 4] = 0x503eaa0b;
        fixture.registers[0x38c / 4] = 0x1234;
        memset(nvm_sections, 0, sizeof(nvm_sections));
        nvm_sections[IWM_NVM_SECTION_TYPE_SW] = (struct iwl9000_nvm_section){sw, sizeof(sw)};
        nvm_sections[IWM_NVM_SECTION_TYPE_PHY_SKU] = (struct iwl9000_nvm_section){phy, sizeof(phy)};
        nvm_sections[IWM_NVM_SECTION_TYPE_REGULATORY] = (struct iwl9000_nvm_section){regulatory, sizeof(regulatory)};
        nvm_sections[IWM_NVM_SECTION_TYPE_MAC_OVERRIDE] = (struct iwl9000_nvm_section){override, sizeof(override)};
        calibration_phase = calibration_variant = replayed = 0;
        calibration_started = false;
        rejected_command = variant <= command_count ? variant : 0;
        reject_init_stop = command_count && variant == command_count + 1;
        fixture.make_reply = radio_reply;
        fixture.idle_events = calibration_events;
        assert(!iwl9000_transport_allocate(&fixture.transport, &operations, &fixture));
        int rc = iwl9000_radio_initialize(&radio, &fixture.transport, &firmware, scratch, sizeof(scratch), true);
        assert(rc == (reject_init_stop ? -ETIMEDOUT : rejected_command ? -EIO : 0));
        assert(radio.error == rc);
        assert(fixture.trace_count && !strcmp(fixture.traces[0].stage, "init-boot"));
        assert(fixture.traces[0].result == -EINPROGRESS);
        assert(!strcmp(fixture.traces[fixture.trace_count - 1].stage, "radio-initialize"));
        assert(fixture.traces[fixture.trace_count - 1].result == rc);
        if (rejected_command) assert(fixture.commands == rejected_command);
        if (reject_init_stop) {
            assert(radio.phase == IWL9000_RADIO_RESTART);
            assert(fixture.chunks == 5 && fixture.master && fixture.transport.dma_started);
        }
        if (!rc) {
            const char *phases[] = {"init-boot", "nvm", "calibration", "init-stop",
                "runtime-boot", "runtime-phy", "runtime-config", "regulatory", "scan-setup"};
            unsigned next = 0;
            for (unsigned event = 0; event < fixture.trace_count && next < 9; ++event)
                if (!strcmp(fixture.traces[event].stage, phases[next]) &&
                    fixture.traces[event].result == -EINPROGRESS)
                    ++next;
            assert(next == 9);
            command_count = fixture.commands;
            assert(radio.phase == IWL9000_RADIO_FIRMWARE_READY && replayed == 4);
            assert(fixture.transport.image_type == IWL9000_IMAGE_RUNTIME);
            assert(fixture.transport.paging_published && fixture.allocated < 100);
            assert(!memcmp(radio.nvm.mac, mac, sizeof(mac)));
            assert(radio.regulatory.ready && !memcmp(radio.regulatory.alpha2, "US", 2));
            memset(&client, 0, sizeof(client));
            expected_context = &client.context;
            context_failure = context_variant = 0;
            assert(!iwl9000_station_initialize(&client, &radio, &fixture.transport, &firmware));
            const struct net_wlan_request request = {
                .command = NET_WLAN_CONNECT, .token = 101,
                .target = {.ssid_len = 4, .ssid = {'T', 'e', 's', 't'}},
            };
            assert(!iwl9000_station_submit(&client, &request));
            assert(iwl9000_transport_fail(&fixture.transport, -EIO) == -EIO);
            assert(iwl9000_station_service(&client) == -EIO);
            assert(!client.online && !iwl9000_station_ready(&client));
            assert(iwl9000_station_submit(&client, &request) == -ENETDOWN);
            unsigned allocated = fixture.allocated;
            fixture.stop_stuck = true;
            assert(iwl9000_station_restart(&client, scratch, sizeof(scratch), true) == -ETIMEDOUT);
            assert(fixture.master && fixture.transport.dma_started && !fixture.freed);
            fixture.stop_stuck = false;
            for (unsigned reset = 0; reset < 3; ++reset) {
                calibration_phase = replayed = 0;
                calibration_started = false;
                assert(!iwl9000_station_restart(&client, scratch, sizeof(scratch), true));
                assert(client.online && client.attached && client.context.ready);
                assert(!iwl9000_station_ready(&client) && !client.current.command);
                assert(fixture.allocated == allocated && !fixture.freed && replayed == 4);
            }
            struct net_wlan_event event;
            assert(iwl9000_station_poll(&client, &event) == 1);
            assert(event.type == NET_WLAN_CONNECT_RESULT && event.token == 101 && event.status);
            assert(!iwl9000_station_poll(&client, &event));
            for (unsigned identity = 0; identity < 2; ++identity) {
                if (!identity) fixture.registers[0x38c / 4] ^= 1;
                else regulatory[2] = IWM_NVM_CHANNEL_VALID;
                calibration_phase = replayed = 0;
                calibration_started = false;
                assert(iwl9000_station_restart(&client, scratch, sizeof(scratch), true) == -ENODEV);
                assert(!client.online && !client.attached && !iwl9000_station_ready(&client));
                if (!identity) fixture.registers[0x38c / 4] ^= 1;
                else regulatory[2] = 0;
                calibration_phase = replayed = 0;
                calibration_started = false;
                assert(!iwl9000_station_restart(&client, scratch, sizeof(scratch), true));
            }
            iwl9000_station_cancel(&client);
            assert(iwl9000_station_restart(&client, scratch, sizeof(scratch), true) == -ECANCELED);
        }
        assert(!fixture.freed);
        assert(iwl9000_transport_release(&fixture.transport) == -EBUSY);
        fixture.stop_stuck = false;
        assert(!iwl9000_transport_stop(&fixture.transport));
        if (!rc) {
            iwl9000_station_detach(&client);
            iwl9000_scan_detach(&radio.scan, &fixture.transport);
            assert(!fixture.transport.notification);
        }
        assert(!iwl9000_transport_release(&fixture.transport));
    }
    rejected_command = 0;
    reject_init_stop = false;
    expected_database = &phy_database;
    expected_context = &station_context;
    memset(nvm_sections, 0, sizeof(nvm_sections));
}

/** @brief Assert real transport behavior across failures, wrap and STOP retry.
 * @return Zero after all production-code assertions pass under sanitizers.
 */
int main(void)
{
    test_cmac();
    struct iwl9000_firmware firmware = test_firmware();
    test_late_upload_completion(&firmware);
    test_boot_timeouts(&firmware);
    const char *path = getenv("IWL9000_FIRMWARE_TEST_IMAGE");
    if (path && *path) test_packaged_upload(path);
    reset_fixture();
    assert(!boot(&firmware));
    assert(fixture.allocated < 100); /* Leave room in the shared driver resource ledger. */
    assert(fixture.transport.state == IWL9000_TRANSPORT_ALIVE && fixture.chunks == 5);
    assert(fixture.transport.scheduler_base == 0x80000 && fixture.transport.rx_next == 1);
    assert(iwl9000_transport_release(&fixture.transport) == -EBUSY);
    assert(iwl9000_transport_prepare(&fixture.transport, true) == -EBUSY);
    fixture.transport.notification = notification;
    fixture.transport.notification_context = &fixture;
    for (unsigned i = 1; i < 17; ++i) {
        unsigned id = i == 7 ? 30 : i;
        generic_packet(id);
        ((uint32_t *)fixture.transport.rx_used.data)[i] = id;
    }
    *(uint16_t *)fixture.transport.rx_status.data = 17;
    assert(iwl9000_transport_receive(&fixture.transport, 0) == 0);
    assert(iwl9000_transport_receive(&fixture.transport, 8) == 8);
    assert(fixture.transport.rx_next == 9 && fixture.transport.rx_published == 0);
    assert(iwl9000_transport_receive(&fixture.transport, 32) == 8);
    assert(fixture.notifications == 16 && fixture.transport.rx_published == 8);
    fixture.stop_stuck = true;
    assert(iwl9000_transport_stop(&fixture.transport) == -ETIMEDOUT);
    assert(fixture.master && fixture.transport.dma_started && !fixture.freed);
    assert(iwl9000_transport_release(&fixture.transport) == -EBUSY);
    fixture.stop_stuck = false;
    iwl9000_transport_cancel(&fixture.transport);
    assert(!iwl9000_transport_stop(&fixture.transport));
    assert(!iwl9000_transport_prepare(&fixture.transport, false));
    fixture.transport.notification = NULL;
    firmware.images[IWL9000_IMAGE_INIT].cpu_count[0] = 2;
    firmware.images[IWL9000_IMAGE_INIT].cpu_start[1] = 2;
    firmware.images[IWL9000_IMAGE_INIT].cpu_count[1] = 0;
    assert(!iwl9000_transport_boot(&fixture.transport, &firmware, IWL9000_IMAGE_INIT));
    assert(!iwl9000_transport_stop(&fixture.transport));
    assert(!iwl9000_transport_release(&fixture.transport));
    assert(!iwl9000_transport_release(&fixture.transport));

    unsigned allocation_count = fixture.allocated;
    for (unsigned fail = 1; fail <= allocation_count; ++fail) {
        reset_fixture();
        fixture.fail_allocation = fail;
        assert(iwl9000_transport_allocate(&fixture.transport, &operations, &fixture) == -ENOMEM);
        assert(!fixture.transport.ops && fixture.allocated == fixture.freed && !fixture.master);
    }
    for (unsigned variant = 0; variant < 8; ++variant) {
        reset_fixture();
        if (variant < 3) fixture.alive_variant = variant + 1;
        if (variant == 3) fixture.deliver_alive = false;
        if (variant == 4) fixture.no_chunk = 2;
        if (variant == 5) fixture.fail_chunk = 3;
        if (variant == 6) fixture.cancel_at = 10000;
        if (variant == 7) fixture.asynchronous_irq = false;
        int rc = boot(&firmware);
        if (variant == 7) assert(!rc);
        else assert(rc == (variant == 0 || variant == 5 ? -EIO :
                           variant == 1 || variant == 2 ? -EBADMSG :
                           variant == 6 ? -ECANCELED : -ETIMEDOUT));
        assert(!iwl9000_transport_stop(&fixture.transport));
        assert(!iwl9000_transport_release(&fixture.transport));
    }
    reset_fixture();
    assert(!boot(&firmware));
    ((uint32_t *)fixture.transport.rx_used.data)[1] = 7;
    *(uint16_t *)fixture.transport.rx_status.data = 2;
    assert(iwl9000_transport_receive(&fixture.transport, 32) == -EBADMSG);
    assert(!iwl9000_transport_stop(&fixture.transport));
    assert(!iwl9000_transport_release(&fixture.transport));
    reset_fixture();
    fixture.ownership_blocked = true;
    assert(!iwl9000_transport_allocate(&fixture.transport, &operations, &fixture));
    assert(iwl9000_transport_prepare(&fixture.transport, true) == -ETIMEDOUT);
    assert(!iwl9000_transport_stop(&fixture.transport));
    assert(!iwl9000_transport_release(&fixture.transport));
    reset_fixture();
    fixture.clock_blocked = true;
    assert(!iwl9000_transport_allocate(&fixture.transport, &operations, &fixture));
    assert(iwl9000_transport_prepare(&fixture.transport, true) == -ETIMEDOUT);
    assert(!iwl9000_transport_stop(&fixture.transport));
    assert(!iwl9000_transport_release(&fixture.transport));
    test_commands(firmware);
    test_transmit(firmware);
    test_dqa_transmit(firmware);
    test_nvm_reads(&firmware);
    test_nvm_parse();
    test_nvm_load(&firmware);
    test_paging(firmware);
    test_calibration(&firmware);
    test_regulatory(firmware);
    test_receive_bss();
    test_data_frames();
    test_data_boundaries();
    test_keys(firmware);
    test_ccmp_receive();
    test_management_keys();
    test_pmf_receive();
    test_sa_query(firmware);
    test_scans(firmware);
    test_context(firmware);
    test_context_rate_policy(firmware);
    test_mlme();
    test_security();
    test_sae_frames();
    test_station(firmware);
    test_station_secure(firmware);
    test_radio(firmware);
    reset_fixture();
    puts("iwl9000 transport: allocation failures, DMA upload, MQ RX, commands, TX ring completion, NVM, paging, calibration, cancellation and STOP retry passed");
    return 0;
}
