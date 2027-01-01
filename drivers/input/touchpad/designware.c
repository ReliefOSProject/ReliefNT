/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/errno.h>
#include <reliefnt/console.h>
#include <reliefnt/time.h>
#include "internal.h"

/* Intel Cannon Lake LPSS, with a Synopsys DesignWare I2C master at BAR0. */
enum dw_register {
    DW_CON = 0x00, DW_TAR = 0x04, DW_DATA_CMD = 0x10,
    DW_SS_SCL_HCNT = 0x14, DW_SS_SCL_LCNT = 0x18,
    DW_FS_SCL_HCNT = 0x1c, DW_FS_SCL_LCNT = 0x20,
    DW_INTR_MASK = 0x30, DW_RAW_INTR_STAT = 0x34, DW_CLR_INTR = 0x40,
    DW_CLR_TX_ABRT = 0x54, DW_ENABLE = 0x6c, DW_STATUS = 0x70,
    DW_TXFLR = 0x74, DW_RXFLR = 0x78, DW_SDA_HOLD = 0x7c,
    DW_TX_ABRT_SOURCE = 0x80, DW_DMA_CR = 0x88, DW_ENABLE_STATUS = 0x9c,
    DW_COMP_PARAM_1 = 0xf4, DW_COMP_VERSION = 0xf8, DW_COMP_TYPE = 0xfc,
    LPSS_RESETS = 0x204, LPSS_REMAP_LOW = 0x240, LPSS_REMAP_HIGH = 0x244,
    LPSS_CAPS = 0x2fc,
};

#define DW_CON_MASTER            (1u << 0)
#define DW_CON_SPEED_STANDARD    (1u << 1)
#define DW_CON_SPEED_FAST        (2u << 1)
#define DW_CON_RESTART           (1u << 5)
#define DW_CON_SLAVE_DISABLE     (1u << 6)
#define DW_CON_TX_EMPTY_CTRL     (1u << 8)
#define DW_CMD_READ              (1u << 8)
#define DW_CMD_STOP              (1u << 9)
#define DW_CMD_RESTART           (1u << 10)
#define DW_INTR_TX_ABRT          (1u << 6)
#define DW_INTR_STOP             (1u << 9)
#define DW_INTR_FIFO_ERROR       ((1u << 0) | (1u << 1) | (1u << 3))
#define DW_STATUS_TX_NOT_FULL    (1u << 1)
#define DW_STATUS_RX_NOT_EMPTY   (1u << 3)
#define DW_STATUS_MASTER_ACTIVE  (1u << 5)
#define DW_ENABLE_ABORT          (1u << 1)
#define DW_COMPONENT_TYPE        0x44570140u
#define DW_SDA_HOLD_MIN_VERSION  0x3131312au
#define LPSS_I2C_CLOCK_MHZ        216u
#define LPSS_RESET_RELEASE       7u

static uint32_t dw_read(const struct dw_i2c *bus, enum dw_register reg)
{
    return bus->regs[reg / sizeof(uint32_t)];
}

static void dw_write(struct dw_i2c *bus, enum dw_register reg, uint32_t value)
{
    bus->regs[reg / sizeof(uint32_t)] = value;
}

struct dw_i2c_snapshot {
    uint32_t status, enable, enable_status, interrupts, abort_source;
    uint32_t tx_level, rx_level;
};

/* Read only status registers. Clearing interrupts or aborting the controller
 * before this snapshot would discard the original transfer failure. */
static struct dw_i2c_snapshot dw_snapshot(const struct dw_i2c *bus)
{
    return (struct dw_i2c_snapshot){
        .status = dw_read(bus, DW_STATUS),
        .enable = dw_read(bus, DW_ENABLE),
        .enable_status = dw_read(bus, DW_ENABLE_STATUS),
        .interrupts = dw_read(bus, DW_RAW_INTR_STAT),
        .abort_source = dw_read(bus, DW_TX_ABRT_SOURCE),
        .tx_level = dw_read(bus, DW_TXFLR),
        .rx_level = dw_read(bus, DW_RXFLR),
    };
}

static void dw_log_snapshot(const struct dw_i2c *bus, const struct dw_i2c_snapshot *state)
{
    console_warn("[i2c-hid] I2C addr=0x%02x status=0x%08x enable=0x%08x enabled=0x%08x\n",
                 (unsigned)bus->address, state->status, state->enable, state->enable_status);
    console_warn("[i2c-hid] I2C addr=0x%02x raw_intr=0x%08x abort_source=0x%08x txflr=%u rxflr=%u\n",
                 (unsigned)bus->address, state->interrupts, state->abort_source,
                 state->tx_level, state->rx_level);
}

static bool dw_wait(const struct dw_i2c *bus, enum dw_register reg,
                    uint32_t mask, uint32_t value, uint64_t timeout_us)
{
    uint64_t start = time_uptime_us();
    do {
        if ((dw_read(bus, reg) & mask) == value) return true;
        __asm__ volatile("pause");
    } while (time_uptime_us() - start < timeout_us);
    return false;
}

static bool dw_disable(struct dw_i2c *bus, bool abort, const char *phase)
{
    uint64_t started = time_uptime_us();
    if (abort && (dw_read(bus, DW_ENABLE_STATUS) & 1u)) {
        dw_write(bus, DW_ENABLE, 1u | DW_ENABLE_ABORT);
        (void)dw_wait(bus, DW_ENABLE, DW_ENABLE_ABORT, 0, 2000);
    }
    dw_write(bus, DW_ENABLE, 0);
    bool stopped = dw_wait(bus, DW_ENABLE_STATUS, 1u, 0, 2000);
    if (!stopped) {
        struct dw_i2c_snapshot state = dw_snapshot(bus);
        uint64_t elapsed = time_uptime_us() - started;
        console_warn("[i2c-hid] I2C addr=0x%02x phase=%s rc=%d elapsed_us=%llu\n",
                     (unsigned)bus->address, phase, -ETIMEDOUT, (unsigned long long)elapsed);
        dw_log_snapshot(bus, &state);
    }
    (void)dw_read(bus, DW_CLR_INTR);
    return stopped;
}

static uint32_t dw_scl_ticks(uint32_t ns)
{
    return (ns * LPSS_I2C_CLOCK_MHZ + 999u) / 1000u;
}

int dw_i2c_init(struct dw_i2c *bus, void *registers, uint64_t base,
                 uint16_t address, uint32_t speed)
{
    if (!registers || address < 0x08 || address > 0x77 ||
        (speed != 100000 && speed != 400000))
        return -EINVAL;
    *bus = (struct dw_i2c){.regs = registers, .address = address, .speed = speed};
    if ((dw_read(bus, LPSS_CAPS) & 0xf0u) != 0) {
        bus->regs = NULL;
        return -ENODEV;
    }
    dw_write(bus, LPSS_RESETS, 0);
    dw_write(bus, LPSS_RESETS, LPSS_RESET_RELEASE);
    dw_write(bus, LPSS_REMAP_LOW, (uint32_t)base);
    dw_write(bus, LPSS_REMAP_HIGH, (uint32_t)(base >> 32));
    if (dw_read(bus, DW_COMP_TYPE) != DW_COMPONENT_TYPE) {
        dw_write(bus, LPSS_RESETS, 0);
        bus->regs = NULL;
        return -ENODEV;
    }

    dw_write(bus, DW_INTR_MASK, 0);
    dw_write(bus, DW_DMA_CR, 0);
    if (!dw_disable(bus, false, "init-disable")) return -ETIMEDOUT;
    uint32_t fifo = dw_read(bus, DW_COMP_PARAM_1);
    bus->tx_depth = ((fifo >> 16) & 255u) + 1u;
    bus->rx_depth = ((fifo >> 8) & 255u) + 1u;
    bool fast = speed == 400000;
    /* Include the nominal board fall time and round counters up, so the
     * programmed period meets the Standard-mode and Fast-mode limits. */
    dw_write(bus, DW_SS_SCL_HCNT, dw_scl_ticks(5000) - 3u);
    dw_write(bus, DW_SS_SCL_LCNT, dw_scl_ticks(5000) - 1u);
    dw_write(bus, DW_FS_SCL_HCNT, dw_scl_ticks(900) - 3u);
    dw_write(bus, DW_FS_SCL_LCNT, dw_scl_ticks(1600) - 1u);
    if (dw_read(bus, DW_COMP_VERSION) >= DW_SDA_HOLD_MIN_VERSION)
        dw_write(bus, DW_SDA_HOLD, dw_scl_ticks(230));
    dw_write(bus, DW_CON, DW_CON_MASTER | DW_CON_RESTART | DW_CON_SLAVE_DISABLE |
             DW_CON_TX_EMPTY_CTRL | (fast ? DW_CON_SPEED_FAST : DW_CON_SPEED_STANDARD));
    console_debug("[i2c-hid] I2C addr=0x%02x speed=%u tx_depth=%u rx_depth=%u con=0x%08x hcnt=%u lcnt=%u sda_hold=0x%08x version=0x%08x\n",
                  (unsigned)bus->address, bus->speed, (unsigned)bus->tx_depth, (unsigned)bus->rx_depth,
                  dw_read(bus, DW_CON), dw_read(bus, fast ? DW_FS_SCL_HCNT : DW_SS_SCL_HCNT),
                  dw_read(bus, fast ? DW_FS_SCL_LCNT : DW_SS_SCL_LCNT),
                  dw_read(bus, DW_SDA_HOLD), dw_read(bus, DW_COMP_VERSION));
    return 0;
}

void dw_i2c_stop(struct dw_i2c *bus)
{
    if (!bus->regs) return;
    (void)dw_disable(bus, true, "stop-disable");
    dw_write(bus, LPSS_RESETS, 0);
    bus->regs = NULL;
}

/* The owning BSP thread serializes transfers. The controller interrupt and
 * DMA are disabled. Only the client IRQ initiates unsolicited input reads. */
int dw_i2c_transfer(struct dw_i2c *bus, const uint8_t *write, size_t write_len,
                     uint8_t *read, size_t read_len)
{
    if (!bus->regs || (!write_len && !read_len) || (write_len && !write) ||
        (read_len && !read) || write_len > HID_I2C_PACKET_MAX + 9u ||
        read_len > HID_I2C_REPORT_DESCRIPTOR_MAX)
        return -EINVAL;
    uint64_t started = time_uptime_us();
    if (!dw_disable(bus, false, "prepare-disable")) {
        console_warn("[i2c-hid] I2C addr=0x%02x phase=prepare rc=%d tx_len=%u rx_len=%u\n",
                     (unsigned)bus->address, -EBUSY, (unsigned)write_len, (unsigned)read_len);
        return -EBUSY;
    }
    if (!dw_wait(bus, DW_STATUS, DW_STATUS_MASTER_ACTIVE, 0, 25000)) {
        struct dw_i2c_snapshot state = dw_snapshot(bus);
        uint64_t elapsed = time_uptime_us() - started;
        console_warn("[i2c-hid] I2C addr=0x%02x phase=wait-idle rc=%d elapsed_us=%llu tx_len=%u rx_len=%u\n",
                     (unsigned)bus->address, -EBUSY, (unsigned long long)elapsed,
                     (unsigned)write_len, (unsigned)read_len);
        dw_log_snapshot(bus, &state);
        return -EBUSY;
    }

    dw_write(bus, DW_TAR, bus->address);
    dw_write(bus, DW_ENABLE, 1);
    int error = -ETIMEDOUT;
    const char *phase = "enable";
    size_t sent = 0, requested = 0, received = 0;
    struct dw_i2c_snapshot state;
    bool captured = false;
    if (!dw_wait(bus, DW_ENABLE_STATUS, 1u, 1u, 2000))
        goto done;

    phase = "transfer";
    uint64_t start = time_uptime_us();
    uint64_t budget = 35000u + 9000000ull * (write_len + read_len + 2u) / bus->speed;
    do {
        uint32_t interrupts = dw_read(bus, DW_RAW_INTR_STAT);
        if (interrupts & (DW_INTR_TX_ABRT | DW_INTR_FIFO_ERROR)) {
            state = dw_snapshot(bus);
            captured = true;
            (void)dw_read(bus, DW_CLR_TX_ABRT);
            error = -EIO;
            phase = interrupts & DW_INTR_TX_ABRT ? "tx-abort" : "fifo-error";
            break;
        }
        while (received < requested && (dw_read(bus, DW_STATUS) & DW_STATUS_RX_NOT_EMPTY))
            read[received++] = dw_read(bus, DW_DATA_CMD);
        if (interrupts & DW_INTR_STOP) {
            if (sent == write_len && received == read_len)
                error = 0;
            else if (sent != write_len || requested != read_len) {
                error = -EIO;
                phase = "early-stop";
            } else
                continue; /* STOP and the last RX byte may become visible separately. */
            break;
        }

        for (unsigned i = 0; i < bus->tx_depth &&
             (dw_read(bus, DW_STATUS) & DW_STATUS_TX_NOT_FULL); ++i) {
            uint32_t command;
            if (sent < write_len) {
                command = write[sent++];
                if (sent == write_len && !read_len) command |= DW_CMD_STOP;
            } else if (requested < read_len && requested - received < bus->rx_depth) {
                command = DW_CMD_READ;
                if (requested == 0 && write_len) command |= DW_CMD_RESTART;
                if (++requested == read_len) command |= DW_CMD_STOP;
            } else {
                break;
            }
            dw_write(bus, DW_DATA_CMD, command);
        }
        __asm__ volatile("pause");
    } while (time_uptime_us() - start < budget);
    if (error == -ETIMEDOUT) {
        if (sent < write_len || requested < read_len)
            phase = "queue-commands";
        else if (received < read_len)
            phase = "receive-data";
        else
            phase = "wait-stop";
    }

done:
    if (error) {
        if (!captured) state = dw_snapshot(bus);
        uint64_t elapsed = time_uptime_us() - started;
        console_warn("[i2c-hid] I2C addr=0x%02x phase=%s rc=%d elapsed_us=%llu queued_tx=%u/%u read_cmds=%u/%u received=%u/%u\n",
                     (unsigned)bus->address, phase, error, (unsigned long long)elapsed,
                     (unsigned)sent, (unsigned)write_len, (unsigned)requested, (unsigned)read_len,
                     (unsigned)received, (unsigned)read_len);
        dw_log_snapshot(bus, &state);
    }
    if (!dw_disable(bus, error != 0, "transfer-disable")) {
        if (!error) error = -ETIMEDOUT;
        console_warn("[i2c-hid] I2C addr=0x%02x transfer completion rc=%d queued_tx=%u/%u read_cmds=%u/%u received=%u/%u\n",
                     (unsigned)bus->address, error, (unsigned)sent, (unsigned)write_len,
                     (unsigned)requested, (unsigned)read_len, (unsigned)received, (unsigned)read_len);
    }
    return error;
}
