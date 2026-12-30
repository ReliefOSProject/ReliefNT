/* SPDX-License-Identifier: Apache-2.0 */
#ifndef __LINUX_SPI_H
#define __LINUX_SPI_H
#include <linux/bits.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/percpu.h>
#include <linux/scatterlist.h>
#include <linux/string.h>
#include <linux/u64_stats_sync.h>
#include <uapi/linux/spi/spi.h>
#ifndef __KERNEL__
typedef unsigned long kernel_ulong_t;
#endif
#include <linux/mod_devicetable.h>

struct spi_controller;
struct spi_message;
struct spi_transfer;
struct gpio_desc;
struct software_node;
struct acpi_device;
struct spi_device;
#ifdef CONFIG_ACPI
struct spi_controller *acpi_spi_find_controller_by_adev(struct acpi_device *adev);
struct spi_device *acpi_spi_device_alloc(struct spi_controller *ctlr, struct acpi_device *adev, int index);
int acpi_spi_count_resources(struct acpi_device *adev);
#else
static inline struct spi_controller *acpi_spi_find_controller_by_adev(struct acpi_device *adev)
{ (void)adev; return NULL; }
static inline struct spi_device *acpi_spi_device_alloc(struct spi_controller *ctlr, struct acpi_device *adev, int index)
{ (void)ctlr; (void)adev; (void)index; return ERR_PTR(-ENODEV); }
static inline int acpi_spi_count_resources(struct acpi_device *adev) { (void)adev; return 0; }
#endif
extern const struct bus_type spi_bus_type;
#define SPI_CS_CNT_MAX 16
#define SPI_NO_TX BIT(31)
#define SPI_NO_RX BIT(30)
#define SPI_TPM_HW_FLOW BIT(29)
#define SPI_MODE_KERNEL_MASK (~(BIT(29) - 1))
#define SPI_STATISTICS_HISTO_SIZE 17

struct spi_statistics {
    struct u64_stats_sync syncp;
    u64_stats_t messages, transfers, errors, timedout;
    u64_stats_t spi_sync, spi_sync_immediate, spi_async;
    u64_stats_t bytes, bytes_rx, bytes_tx;
    u64_stats_t transfer_bytes_histo[SPI_STATISTICS_HISTO_SIZE];
    u64_stats_t transfers_split_maxsize;
};
#define SPI_STATISTICS_ADD_TO_FIELD(stats, member, n) do { \
    struct spi_statistics *__stats = get_cpu_ptr(stats); \
    u64_stats_update_begin(&__stats->syncp); \
    u64_stats_add(&__stats->member, (n)); \
    u64_stats_update_end(&__stats->syncp); \
    put_cpu_ptr(stats); \
} while (0)
#define SPI_STATISTICS_INCREMENT_FIELD(stats, member) SPI_STATISTICS_ADD_TO_FIELD(stats, member, 1)

#define SPI_DELAY_UNIT_USECS 0
#define SPI_DELAY_UNIT_NSECS 1
#define SPI_DELAY_UNIT_SCK   2
struct spi_delay { u16 value; u8 unit; };
int spi_delay_to_ns(struct spi_delay *delay, struct spi_transfer *xfer);
int spi_delay_exec(struct spi_delay *delay, struct spi_transfer *xfer);
void spi_transfer_cs_change_delay_exec(struct spi_message *msg, struct spi_transfer *xfer);

/** @brief One SPI peripheral, with logical chip selects mapped to controller lines. */
struct spi_device {
    struct device dev;
    struct spi_controller *controller;
    u32 max_speed_hz;
    u8 chip_select[SPI_CS_CNT_MAX], bits_per_word;
    bool rt;
    u32 mode;
    int irq;
    void *controller_state, *controller_data;
    char modalias[SPI_NAME_SIZE];
    const char *driver_override;
    struct gpio_desc *cs_gpiod[SPI_CS_CNT_MAX];
    struct spi_delay word_delay, cs_setup, cs_hold, cs_inactive;
    struct spi_statistics __percpu *pcpu_statistics;
    u32 cs_index_mask : SPI_CS_CNT_MAX;
};

static inline struct spi_device *to_spi_device(const struct device *dev)
{ return dev ? container_of(dev, struct spi_device, dev) : NULL; }
static inline struct spi_device *spi_dev_get(struct spi_device *spi)
{ return spi && get_device(&spi->dev) ? spi : NULL; }
static inline void spi_dev_put(struct spi_device *spi) { if (spi) put_device(&spi->dev); }
static inline void *spi_get_ctldata(const struct spi_device *spi) { return spi->controller_state; }
static inline void spi_set_ctldata(struct spi_device *spi, void *data) { spi->controller_state = data; }
static inline void spi_set_drvdata(struct spi_device *spi, void *data) { dev_set_drvdata(&spi->dev, data); }
static inline void *spi_get_drvdata(const struct spi_device *spi) { return dev_get_drvdata(&spi->dev); }
static inline u8 spi_get_chipselect(const struct spi_device *spi, u8 i) { return spi->chip_select[i]; }
static inline void spi_set_chipselect(struct spi_device *spi, u8 i, u8 cs) { spi->chip_select[i] = cs; }
static inline struct gpio_desc *spi_get_csgpiod(const struct spi_device *spi, u8 i)
{ return spi->cs_gpiod[i]; }
static inline void spi_set_csgpiod(struct spi_device *spi, u8 i, struct gpio_desc *gpio)
{ spi->cs_gpiod[i] = gpio; }
static inline bool spi_is_csgpiod(struct spi_device *spi)
{
    for (unsigned int i = 0; i < SPI_CS_CNT_MAX; ++i) if (spi->cs_gpiod[i]) return true;
    return false;
}

struct spi_driver {
    const struct spi_device_id *id_table;
    int (*probe)(struct spi_device *);
    void (*remove)(struct spi_device *);
    void (*shutdown)(struct spi_device *);
    struct device_driver driver;
};
#define to_spi_driver(d) container_of(d, struct spi_driver, driver)
int __spi_register_driver(struct module *owner, struct spi_driver *drv);
#define spi_register_driver(drv) __spi_register_driver(THIS_MODULE, drv)
static inline void spi_unregister_driver(struct spi_driver *drv) { driver_unregister(&drv->driver); }
#define module_spi_driver(drv) module_driver(drv, spi_register_driver, spi_unregister_driver)

#define SPI_BPW_MASK(bits) BIT((bits) - 1)
#define SPI_BPW_RANGE_MASK(min, max) GENMASK((max) - 1, (min) - 1)
#define SPI_CONTROLLER_HALF_DUPLEX BIT(0)
#define SPI_CONTROLLER_NO_RX BIT(1)
#define SPI_CONTROLLER_NO_TX BIT(2)
#define SPI_CONTROLLER_MUST_RX BIT(3)
#define SPI_CONTROLLER_MUST_TX BIT(4)
#define SPI_CONTROLLER_GPIO_SS BIT(5)
#define SPI_CONTROLLER_SUSPENDED BIT(6)
#define SPI_CONTROLLER_MULTI_CS BIT(7)

/** @brief SPI controller operations and the queues serialized by the bus core. */
struct spi_controller {
    struct device dev;
    struct list_head list;
    s16 bus_num;
    u16 num_chipselect, dma_alignment;
    u32 mode_bits, buswidth_override_bits, bits_per_word_mask;
    u32 min_speed_hz, max_speed_hz;
    u16 flags;
    bool devm_allocated;
    union { bool slave; bool target; };
    size_t (*max_transfer_size)(struct spi_device *);
    size_t (*max_message_size)(struct spi_device *);
    struct mutex io_mutex, add_lock;
    spinlock_t bus_lock_spinlock;
    struct mutex bus_lock_mutex;
    bool bus_lock_flag;
    int (*setup)(struct spi_device *);
    int (*set_cs_timing)(struct spi_device *);
    int (*transfer)(struct spi_device *, struct spi_message *);
    void (*cleanup)(struct spi_device *);
    bool (*can_dma)(struct spi_controller *, struct spi_device *, struct spi_transfer *);
    struct device *dma_map_dev, *cur_rx_dma_dev, *cur_tx_dma_dev;
    bool queued;
    struct kthread_worker *kworker;
    struct kthread_work pump_messages;
    spinlock_t queue_lock;
    struct list_head queue;
    struct spi_message *cur_msg;
    struct completion cur_msg_completion;
    bool cur_msg_incomplete, cur_msg_need_completion;
    bool busy, running, rt, auto_runtime_pm, fallback, last_cs_mode_high;
    s8 last_cs[SPI_CS_CNT_MAX];
    u32 last_cs_index_mask : SPI_CS_CNT_MAX;
    struct completion xfer_completion;
    size_t max_dma_len;
    int (*optimize_message)(struct spi_message *);
    int (*unoptimize_message)(struct spi_message *);
    int (*prepare_transfer_hardware)(struct spi_controller *);
    int (*transfer_one_message)(struct spi_controller *, struct spi_message *);
    int (*unprepare_transfer_hardware)(struct spi_controller *);
    int (*prepare_message)(struct spi_controller *, struct spi_message *);
    int (*unprepare_message)(struct spi_controller *, struct spi_message *);
    union { int (*slave_abort)(struct spi_controller *); int (*target_abort)(struct spi_controller *); };
    void (*set_cs)(struct spi_device *, bool);
    int (*transfer_one)(struct spi_controller *, struct spi_device *, struct spi_transfer *);
    void (*handle_err)(struct spi_controller *, struct spi_message *);
    const struct spi_controller_mem_ops *mem_ops;
    const struct spi_controller_mem_caps *mem_caps;
    struct gpio_desc **cs_gpiods;
    bool use_gpio_descriptors;
    s8 unused_native_cs, max_native_cs;
    struct spi_statistics __percpu *pcpu_statistics;
    struct dma_chan *dma_tx, *dma_rx;
    void *dummy_rx, *dummy_tx;
    int (*fw_translate_cs)(struct spi_controller *, unsigned int);
    bool ptp_sts_supported;
    unsigned long irq_flags;
    bool queue_empty, must_async, defer_optimize_message;
};

static inline void *spi_controller_get_devdata(struct spi_controller *ctlr)
{ return dev_get_drvdata(&ctlr->dev); }
static inline void spi_controller_set_devdata(struct spi_controller *ctlr, void *data)
{ dev_set_drvdata(&ctlr->dev, data); }
static inline struct spi_controller *spi_controller_get(struct spi_controller *ctlr)
{ return ctlr && get_device(&ctlr->dev) ? ctlr : NULL; }
static inline void spi_controller_put(struct spi_controller *ctlr)
{ if (ctlr) put_device(&ctlr->dev); }
static inline bool spi_controller_is_target(struct spi_controller *ctlr) { return ctlr->target; }
static inline bool spi_controller_is_slave(struct spi_controller *ctlr) { return ctlr->target; }
struct spi_controller *__spi_alloc_controller(struct device *dev, unsigned int size, bool target);
struct spi_controller *__devm_spi_alloc_controller(struct device *dev, unsigned int size, bool target);
static inline struct spi_controller *spi_alloc_host(struct device *dev, unsigned int size)
{ return __spi_alloc_controller(dev, size, false); }
static inline struct spi_controller *devm_spi_alloc_host(struct device *dev, unsigned int size)
{ return __devm_spi_alloc_controller(dev, size, false); }
static inline struct spi_controller *spi_alloc_target(struct device *dev, unsigned int size)
{ return __spi_alloc_controller(dev, size, true); }
static inline struct spi_controller *devm_spi_alloc_target(struct device *dev, unsigned int size)
{ return __devm_spi_alloc_controller(dev, size, true); }
#define spi_alloc_master spi_alloc_host
#define devm_spi_alloc_master devm_spi_alloc_host
#define spi_alloc_slave spi_alloc_target
#define devm_spi_alloc_slave devm_spi_alloc_target
int spi_register_controller(struct spi_controller *ctlr);
int devm_spi_register_controller(struct device *dev, struct spi_controller *ctlr);
void spi_unregister_controller(struct spi_controller *ctlr);
int spi_controller_suspend(struct spi_controller *ctlr);
int spi_controller_resume(struct spi_controller *ctlr);
void spi_finalize_current_message(struct spi_controller *ctlr);
void spi_finalize_current_transfer(struct spi_controller *ctlr);
int spi_target_abort(struct spi_device *spi);

#define SPI_TRANS_FAIL_NO_START BIT(0)
#define SPI_TRANS_FAIL_IO BIT(1)
#define SPI_NBITS_SINGLE 1
#define SPI_NBITS_DUAL   2
#define SPI_NBITS_QUAD   4
#define SPI_NBITS_OCTAL  8

struct spi_transfer {
    const void *tx_buf;
    void *rx_buf;
    unsigned int len;
    u16 error;
    bool tx_sg_mapped, rx_sg_mapped;
    struct sg_table tx_sg, rx_sg;
    dma_addr_t tx_dma, rx_dma;
    unsigned int dummy_data:1, cs_off:1, cs_change:1, tx_nbits:4, rx_nbits:4, timestamped:1;
    u8 bits_per_word;
    struct spi_delay delay, cs_change_delay, word_delay;
    u32 speed_hz, effective_speed_hz;
    unsigned int ptp_sts_word_pre, ptp_sts_word_post;
    struct ptp_system_timestamp *ptp_sts;
    struct list_head transfer_list;
};

typedef void (*spi_res_release_t)(struct spi_controller *, struct spi_message *, void *);
struct spi_res {
    struct list_head entry;
    spi_res_release_t release;
    unsigned long long data[];
};

struct spi_message {
    struct list_head transfers;
    struct spi_device *spi;
    bool pre_optimized, optimized, prepared;
    int status;
    void (*complete)(void *);
    void *context;
    unsigned int frame_length, actual_length;
    struct list_head queue;
    void *state, *opt_state;
    struct list_head resources;
};

static inline void spi_message_init_no_memset(struct spi_message *msg)
{
    INIT_LIST_HEAD(&msg->transfers);
    INIT_LIST_HEAD(&msg->resources);
}
static inline void spi_message_init(struct spi_message *msg)
{
    memset(msg, 0, sizeof(*msg));
    spi_message_init_no_memset(msg);
}
static inline void spi_message_add_tail(struct spi_transfer *t, struct spi_message *msg)
{ list_add_tail(&t->transfer_list, &msg->transfers); }
static inline int spi_transfer_delay_exec(struct spi_transfer *xfer)
{ return spi_delay_exec(&xfer->delay, xfer); }
static inline void spi_transfer_del(struct spi_transfer *t) { list_del(&t->transfer_list); }
static inline void spi_message_init_with_transfers(struct spi_message *msg,
                                                    struct spi_transfer *xfers, unsigned int n)
{
    spi_message_init(msg);
    for (unsigned int i = 0; i < n; ++i) spi_message_add_tail(&xfers[i], msg);
}
static inline struct spi_message *spi_message_alloc(unsigned int n, gfp_t gfp)
{
    size_t size = sizeof(struct spi_message) + n * sizeof(struct spi_transfer);
    struct spi_message *msg = kzalloc(size, gfp);
    if (msg) spi_message_init_with_transfers(msg, (struct spi_transfer *)(msg + 1), n);
    return msg;
}
static inline void spi_message_free(struct spi_message *msg) { kfree(msg); }
static inline bool spi_transfer_is_last(struct spi_controller *ctlr, struct spi_transfer *t)
{ return t->transfer_list.next == &ctlr->cur_msg->transfers; }
static inline size_t spi_max_message_size(struct spi_device *spi)
{ return spi->controller->max_message_size ? spi->controller->max_message_size(spi) : SIZE_MAX; }
static inline size_t spi_max_transfer_size(struct spi_device *spi)
{
    size_t m = spi_max_message_size(spi);
    size_t t = spi->controller->max_transfer_size ? spi->controller->max_transfer_size(spi) : SIZE_MAX;
    return t < m ? t : m;
}
static inline bool spi_is_bpw_supported(struct spi_device *spi, u32 bpw)
{
    u32 mask = spi->controller->bits_per_word_mask;
    return bpw == 8 || (bpw && bpw <= 32 && (mask & SPI_BPW_MASK(bpw)));
}
static inline unsigned int spi_controller_xfer_timeout(struct spi_controller *ctlr,
                                                        struct spi_transfer *t)
{
    (void)ctlr;
    u64 ms = t->speed_hz ? (u64)t->len * 16000 / t->speed_hz : 0;
    return ms < 500 ? 500 : ms > ~0U ? ~0U : ms;
}
struct spi_replaced_transfers;
typedef void (*spi_replaced_release_t)(struct spi_controller *, struct spi_message *,
                                        struct spi_replaced_transfers *);
struct spi_replaced_transfers {
    spi_replaced_release_t release;
    void *extradata;
    struct list_head replaced_transfers;
    struct list_head *replaced_after;
    size_t inserted;
    struct spi_transfer inserted_transfers[];
};
int spi_split_transfers_maxsize(struct spi_controller *ctlr, struct spi_message *msg, size_t maxsize);
int spi_split_transfers_maxwords(struct spi_controller *ctlr, struct spi_message *msg, size_t maxwords);
int spi_setup(struct spi_device *spi);
int spi_optimize_message(struct spi_device *spi, struct spi_message *msg);
void spi_unoptimize_message(struct spi_message *msg);
int devm_spi_optimize_message(struct device *dev, struct spi_device *spi, struct spi_message *msg);
int spi_async(struct spi_device *spi, struct spi_message *msg);
int spi_sync(struct spi_device *spi, struct spi_message *msg);
int spi_sync_locked(struct spi_device *spi, struct spi_message *msg);
struct spi_message *spi_get_next_queued_message(struct spi_controller *ctlr);
int spi_bus_lock(struct spi_controller *ctlr);
int spi_bus_unlock(struct spi_controller *ctlr);
int spi_write_then_read(struct spi_device *spi, const void *tx, unsigned int nt,
                        void *rx, unsigned int nr);
static inline int spi_sync_transfer(struct spi_device *spi, struct spi_transfer *xfers, unsigned int n)
{
    struct spi_message msg;
    spi_message_init_with_transfers(&msg, xfers, n);
    return spi_sync(spi, &msg);
}
static inline int spi_write(struct spi_device *spi, const void *data, size_t count)
{
    struct spi_transfer t = { .tx_buf = data, .len = count };
    return spi_sync_transfer(spi, &t, 1);
}
static inline int spi_read(struct spi_device *spi, void *data, size_t count)
{
    struct spi_transfer t = { .rx_buf = data, .len = count };
    return spi_sync_transfer(spi, &t, 1);
}
static inline ssize_t spi_w8r8(struct spi_device *spi, u8 cmd)
{
    u8 result;
    int rc = spi_write_then_read(spi, &cmd, 1, &result, 1);
    return rc < 0 ? rc : result;
}
static inline ssize_t spi_w8r16(struct spi_device *spi, u8 cmd)
{
    u16 result;
    int rc = spi_write_then_read(spi, &cmd, 1, &result, 2);
    return rc < 0 ? rc : result;
}
static inline ssize_t spi_w8r16be(struct spi_device *spi, u8 cmd)
{
    u8 bytes[2];
    int rc = spi_write_then_read(spi, &cmd, 1, bytes, 2);
    return rc < 0 ? rc : (bytes[0] << 8) | bytes[1];
}
struct spi_board_info {
    char modalias[SPI_NAME_SIZE];
    const void *platform_data;
    const struct software_node *swnode;
    void *controller_data;
    int irq;
    u32 max_speed_hz;
    u16 bus_num, chip_select;
    u32 mode;
};
int spi_register_board_info(struct spi_board_info const *info, unsigned int n);
struct spi_device *spi_alloc_device(struct spi_controller *ctlr);
int spi_add_device(struct spi_device *spi);
struct spi_device *spi_new_device(struct spi_controller *ctlr, struct spi_board_info *info);
struct spi_device *spi_new_ancillary_device(struct spi_device *spi, u8 cs);
void spi_unregister_device(struct spi_device *spi);
const struct spi_device_id *spi_get_device_id(const struct spi_device *spi);
const void *spi_get_device_match_data(const struct spi_device *spi);
#endif
