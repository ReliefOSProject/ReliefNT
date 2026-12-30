/* SPDX-License-Identifier: Apache-2.0 */
#ifndef LINUX_DMA_ENGINE_H
#define LINUX_DMA_ENGINE_H
#include <linux/bitmap.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/idr.h>
#include <linux/kref.h>
#include <linux/percpu.h>
#include <linux/scatterlist.h>

typedef s32 dma_cookie_t;
#define DMA_MIN_COOKIE 1
static inline int dma_submit_error(dma_cookie_t cookie) { return cookie < 0 ? cookie : 0; }

enum dma_status { DMA_COMPLETE, DMA_IN_PROGRESS, DMA_PAUSED, DMA_ERROR, DMA_OUT_OF_ORDER };
enum dma_transfer_direction {
    DMA_MEM_TO_MEM, DMA_MEM_TO_DEV, DMA_DEV_TO_MEM, DMA_DEV_TO_DEV, DMA_TRANS_NONE,
};
static inline bool is_slave_direction(enum dma_transfer_direction dir)
{ return dir == DMA_MEM_TO_DEV || dir == DMA_DEV_TO_MEM || dir == DMA_DEV_TO_DEV; }

enum dma_transaction_type {
    DMA_MEMCPY, DMA_XOR, DMA_PQ, DMA_XOR_VAL, DMA_PQ_VAL, DMA_MEMSET, DMA_MEMSET_SG,
    DMA_INTERRUPT, DMA_PRIVATE, DMA_ASYNC_TX, DMA_SLAVE, DMA_CYCLIC, DMA_INTERLEAVE,
    DMA_COMPLETION_NO_ORDER, DMA_REPEAT, DMA_LOAD_EOT, DMA_TX_TYPE_END,
};
typedef struct { DECLARE_BITMAP(bits, DMA_TX_TYPE_END); } dma_cap_mask_t;
#define dma_cap_zero(mask) bitmap_zero((mask).bits, DMA_TX_TYPE_END)
#define dma_cap_set(cap, mask) __set_bit((cap), (mask).bits)
#define dma_cap_clear(cap, mask) __clear_bit((cap), (mask).bits)
#define dma_has_cap(cap, mask) test_bit((cap), (mask).bits)
#define for_each_dma_cap_mask(cap, mask) for_each_set_bit(cap, (mask).bits, DMA_TX_TYPE_END)

enum dma_ctrl_flags {
    DMA_PREP_INTERRUPT = BIT(0), DMA_CTRL_ACK = BIT(1),
    DMA_PREP_PQ_DISABLE_P = BIT(2), DMA_PREP_PQ_DISABLE_Q = BIT(3),
    DMA_PREP_CONTINUE = BIT(4), DMA_PREP_FENCE = BIT(5), DMA_CTRL_REUSE = BIT(6),
    DMA_PREP_CMD = BIT(7), DMA_PREP_REPEAT = BIT(8), DMA_PREP_LOAD_EOT = BIT(9),
};
enum dma_desc_metadata_mode {
    DESC_METADATA_NONE, DESC_METADATA_CLIENT = BIT(0), DESC_METADATA_ENGINE = BIT(1),
};
enum dma_slave_buswidth {
    DMA_SLAVE_BUSWIDTH_UNDEFINED = 0, DMA_SLAVE_BUSWIDTH_1_BYTE = 1,
    DMA_SLAVE_BUSWIDTH_2_BYTES = 2, DMA_SLAVE_BUSWIDTH_3_BYTES = 3,
    DMA_SLAVE_BUSWIDTH_4_BYTES = 4, DMA_SLAVE_BUSWIDTH_8_BYTES = 8,
    DMA_SLAVE_BUSWIDTH_16_BYTES = 16, DMA_SLAVE_BUSWIDTH_32_BYTES = 32,
    DMA_SLAVE_BUSWIDTH_64_BYTES = 64, DMA_SLAVE_BUSWIDTH_128_BYTES = 128,
};
enum dma_residue_granularity {
    DMA_RESIDUE_GRANULARITY_DESCRIPTOR, DMA_RESIDUE_GRANULARITY_SEGMENT,
    DMA_RESIDUE_GRANULARITY_BURST,
};
enum dmaengine_alignment {
    DMAENGINE_ALIGN_1_BYTE, DMAENGINE_ALIGN_2_BYTES, DMAENGINE_ALIGN_4_BYTES,
    DMAENGINE_ALIGN_8_BYTES, DMAENGINE_ALIGN_16_BYTES, DMAENGINE_ALIGN_32_BYTES,
    DMAENGINE_ALIGN_64_BYTES, DMAENGINE_ALIGN_128_BYTES, DMAENGINE_ALIGN_256_BYTES,
};
enum dmaengine_tx_result {
    DMA_TRANS_NOERROR, DMA_TRANS_READ_FAILED, DMA_TRANS_WRITE_FAILED, DMA_TRANS_ABORTED,
};
enum sum_check_bits { SUM_CHECK_P, SUM_CHECK_Q };
enum sum_check_flags { SUM_CHECK_P_RESULT = BIT(SUM_CHECK_P), SUM_CHECK_Q_RESULT = BIT(SUM_CHECK_Q) };
struct dmaengine_result { enum dmaengine_tx_result result; u32 residue; };
struct dma_tx_state { dma_cookie_t last, used; u32 residue, in_flight_bytes; };
struct dma_vec { dma_addr_t addr; size_t len; };
struct data_chunk { size_t size, icg, dst_icg, src_icg; };
struct dma_interleaved_template {
    dma_addr_t src_start, dst_start;
    enum dma_transfer_direction dir;
    bool src_inc, dst_inc, src_sgl, dst_sgl;
    size_t numf, frame_size;
    struct data_chunk sgl[];
};

struct dma_slave_config {
    enum dma_transfer_direction direction;
    phys_addr_t src_addr, dst_addr;
    enum dma_slave_buswidth src_addr_width, dst_addr_width;
    u32 src_maxburst, dst_maxburst, src_port_window_size, dst_port_window_size;
    bool device_fc;
    void *peripheral_config;
    size_t peripheral_size;
};
struct dma_slave_caps {
    u32 src_addr_widths, dst_addr_widths, directions;
    u32 min_burst, max_burst, max_sg_burst;
    bool cmd_pause, cmd_resume, cmd_terminate;
    enum dma_residue_granularity residue_granularity;
    bool descriptor_reuse;
};
struct dma_device;
struct dma_chan_dev;
struct dma_router;
struct device_node;
struct seq_file;
struct dma_chan_percpu { unsigned long memcpy_count, bytes_transferred; };
struct dma_chan {
    struct dma_device *device;
    struct device *slave;
    dma_cookie_t cookie, completed_cookie;
    int chan_id;
    struct dma_chan_dev *dev;
    const char *name;
    struct list_head device_node;
    struct dma_chan_percpu __percpu *local;
    int client_count, table_count;
    struct dma_router *router;
    void *route_data, *private;
};
struct dma_chan_dev {
    struct dma_chan *chan;
    struct device device;
    int dev_id;
    bool chan_dma_dev;
};

typedef bool (*dma_filter_fn)(struct dma_chan *, void *);
typedef void (*dma_async_tx_callback)(void *);
typedef void (*dma_async_tx_callback_result)(void *, const struct dmaengine_result *);
struct dma_slave_map { const char *devname, *slave; void *param; };
struct dma_filter { dma_filter_fn fn; int mapcnt; const struct dma_slave_map *map; };

struct dma_async_tx_descriptor {
    dma_cookie_t cookie;
    enum dma_ctrl_flags flags;
    dma_addr_t phys;
    struct dma_chan *chan;
    dma_cookie_t (*tx_submit)(struct dma_async_tx_descriptor *);
    int (*desc_free)(struct dma_async_tx_descriptor *);
    dma_async_tx_callback callback;
    dma_async_tx_callback_result callback_result;
    void *callback_param;
    struct dmaengine_unmap_data *unmap;
    enum dma_desc_metadata_mode desc_metadata_mode;
    struct dma_descriptor_metadata_ops *metadata_ops;
};

struct dma_device {
    struct kref ref;
    unsigned int chancnt, privatecnt;
    struct list_head channels, global_node;
    struct dma_filter filter;
    dma_cap_mask_t cap_mask;
    enum dma_desc_metadata_mode desc_metadata_modes;
    unsigned short max_xor, max_pq;
    enum dmaengine_alignment copy_align, xor_align, pq_align, fill_align;
    int dev_id;
    struct device *dev;
    struct module *owner;
    struct ida chan_ida;
    u32 src_addr_widths, dst_addr_widths, directions, min_burst, max_burst, max_sg_burst;
    bool descriptor_reuse;
    enum dma_residue_granularity residue_granularity;
    int (*device_alloc_chan_resources)(struct dma_chan *);
    int (*device_router_config)(struct dma_chan *);
    void (*device_free_chan_resources)(struct dma_chan *);
    struct dma_async_tx_descriptor *(*device_prep_dma_memcpy)(struct dma_chan *,
        dma_addr_t, dma_addr_t, size_t, unsigned long);
    struct dma_async_tx_descriptor *(*device_prep_dma_xor)(struct dma_chan *,
        dma_addr_t, dma_addr_t *, unsigned int, size_t, unsigned long);
    struct dma_async_tx_descriptor *(*device_prep_dma_xor_val)(struct dma_chan *,
        dma_addr_t *, unsigned int, size_t, enum sum_check_flags *, unsigned long);
    struct dma_async_tx_descriptor *(*device_prep_dma_pq)(struct dma_chan *,
        dma_addr_t *, dma_addr_t *, unsigned int, const unsigned char *, size_t, unsigned long);
    struct dma_async_tx_descriptor *(*device_prep_dma_pq_val)(struct dma_chan *,
        dma_addr_t *, dma_addr_t *, unsigned int, const unsigned char *, size_t,
        enum sum_check_flags *, unsigned long);
    struct dma_async_tx_descriptor *(*device_prep_dma_memset)(struct dma_chan *,
        dma_addr_t, int, size_t, unsigned long);
    struct dma_async_tx_descriptor *(*device_prep_dma_memset_sg)(struct dma_chan *,
        struct scatterlist *, unsigned int, int, unsigned long);
    struct dma_async_tx_descriptor *(*device_prep_dma_interrupt)(struct dma_chan *, unsigned long);
    struct dma_async_tx_descriptor *(*device_prep_peripheral_dma_vec)(struct dma_chan *,
        const struct dma_vec *, size_t, enum dma_transfer_direction, unsigned long);
    struct dma_async_tx_descriptor *(*device_prep_slave_sg)(struct dma_chan *, struct scatterlist *,
        unsigned int, enum dma_transfer_direction, unsigned long, void *);
    struct dma_async_tx_descriptor *(*device_prep_dma_cyclic)(struct dma_chan *, dma_addr_t,
        size_t, size_t, enum dma_transfer_direction, unsigned long);
    struct dma_async_tx_descriptor *(*device_prep_interleaved_dma)(struct dma_chan *,
        struct dma_interleaved_template *, unsigned long);
    struct dma_async_tx_descriptor *(*device_prep_dma_imm_data)(struct dma_chan *,
        dma_addr_t, u64, unsigned long);
    void (*device_caps)(struct dma_chan *, struct dma_slave_caps *);
    int (*device_config)(struct dma_chan *, struct dma_slave_config *);
    int (*device_pause)(struct dma_chan *);
    int (*device_resume)(struct dma_chan *);
    int (*device_terminate_all)(struct dma_chan *);
    void (*device_synchronize)(struct dma_chan *);
    enum dma_status (*device_tx_status)(struct dma_chan *, dma_cookie_t, struct dma_tx_state *);
    void (*device_issue_pending)(struct dma_chan *);
    void (*device_release)(struct dma_device *);
    void (*dbg_summary_show)(struct seq_file *, struct dma_device *);
    struct dentry *dbg_dev_root;
};

/// Publish the controller and register each of its channels with the DMA class.
int dma_async_device_register(struct dma_device *device);
int dmaenginem_async_device_register(struct dma_device *device);
void dma_async_device_unregister(struct dma_device *device);
int dma_async_device_channel_register(struct dma_device *device, struct dma_chan *chan,
                                       const char *name);
void dma_async_device_channel_unregister(struct dma_device *device, struct dma_chan *chan);
int dma_get_slave_caps(struct dma_chan *chan, struct dma_slave_caps *caps);
/// Request exclusive ownership of a peripheral channel by its consumer name.
struct dma_chan *dma_request_chan(struct device *dev, const char *name);
struct dma_chan *dma_request_chan_by_mask(const dma_cap_mask_t *mask);
struct dma_chan *__dma_request_channel(const dma_cap_mask_t *mask, dma_filter_fn fn,
                                        void *param, struct device_node *np);
#define dma_request_channel(mask, fn, param) __dma_request_channel(&(mask), fn, param, NULL)
void dma_release_channel(struct dma_chan *chan);
void dma_async_tx_descriptor_init(struct dma_async_tx_descriptor *tx, struct dma_chan *chan);
enum dma_status dma_sync_wait(struct dma_chan *chan, dma_cookie_t cookie);
enum dma_status dma_wait_for_async_tx(struct dma_async_tx_descriptor *tx);
void dma_issue_pending_all(void);

static inline struct dma_chan *dma_request_slave_channel(struct device *dev, const char *name)
{
    struct dma_chan *chan = dma_request_chan(dev, name);
    return IS_ERR(chan) ? NULL : chan;
}
static inline struct dma_chan *dma_request_slave_channel_compat(const dma_cap_mask_t mask,
        dma_filter_fn fn, void *param, struct device *dev, const char *name)
{
    struct dma_chan *chan = dma_request_slave_channel(dev, name);
    return chan ?: (fn ? dma_request_channel(mask, fn, param) : NULL);
}
static inline const char *dma_chan_name(struct dma_chan *chan) { return dev_name(&chan->dev->device); }
static inline struct device *dmaengine_get_dma_device(struct dma_chan *chan)
{ return chan->dev && chan->dev->chan_dma_dev ? &chan->dev->device : chan->device->dev; }
static inline char *dmaengine_get_direction_text(enum dma_transfer_direction dir)
{
    switch (dir) {
    case DMA_MEM_TO_DEV: return "MEM_TO_DEV";
    case DMA_DEV_TO_MEM: return "DEV_TO_MEM";
    case DMA_MEM_TO_MEM: return "MEM_TO_MEM";
    case DMA_DEV_TO_DEV: return "DEV_TO_DEV";
    default: return "invalid";
    }
}
static inline int dmaengine_slave_config(struct dma_chan *chan, struct dma_slave_config *cfg)
{ return chan->device->device_config ? chan->device->device_config(chan, cfg) : -ENOSYS; }
static inline struct dma_async_tx_descriptor *dmaengine_prep_slave_sg(struct dma_chan *chan,
        struct scatterlist *sg, unsigned int count, enum dma_transfer_direction dir,
        unsigned long flags)
{
    if (!chan || !chan->device || !chan->device->device_prep_slave_sg) return NULL;
    return chan->device->device_prep_slave_sg(chan, sg, count, dir, flags, NULL);
}
static inline struct dma_async_tx_descriptor *dmaengine_prep_slave_single(struct dma_chan *chan,
        dma_addr_t dma, size_t len, enum dma_transfer_direction dir, unsigned long flags)
{
    struct scatterlist sg;
    sg_init_table(&sg, 1);
    sg_dma_address(&sg) = dma;
    sg_dma_len(&sg) = len;
    return dmaengine_prep_slave_sg(chan, &sg, 1, dir, flags);
}
static inline struct dma_async_tx_descriptor *dmaengine_prep_dma_cyclic(struct dma_chan *chan,
        dma_addr_t dma, size_t len, size_t period, enum dma_transfer_direction dir, unsigned long flags)
{
    if (!chan || !chan->device || !chan->device->device_prep_dma_cyclic) return NULL;
    return chan->device->device_prep_dma_cyclic(chan, dma, len, period, dir, flags);
}
static inline struct dma_async_tx_descriptor *dmaengine_prep_dma_memcpy(struct dma_chan *chan,
        dma_addr_t dst, dma_addr_t src, size_t len, unsigned long flags)
{
    if (!chan || !chan->device || !chan->device->device_prep_dma_memcpy) return NULL;
    return chan->device->device_prep_dma_memcpy(chan, dst, src, len, flags);
}
static inline struct dma_async_tx_descriptor *dmaengine_prep_dma_memset(struct dma_chan *chan,
        dma_addr_t dst, int value, size_t len, unsigned long flags)
{
    if (!chan || !chan->device || !chan->device->device_prep_dma_memset) return NULL;
    return chan->device->device_prep_dma_memset(chan, dst, value, len, flags);
}
static inline struct dma_async_tx_descriptor *dmaengine_prep_interleaved_dma(struct dma_chan *chan,
        struct dma_interleaved_template *xt, unsigned long flags)
{
    if (!chan || !chan->device || !chan->device->device_prep_interleaved_dma) return NULL;
    if ((flags & DMA_PREP_REPEAT) && !dma_has_cap(DMA_REPEAT, chan->device->cap_mask)) return NULL;
    return chan->device->device_prep_interleaved_dma(chan, xt, flags);
}
static inline dma_cookie_t dmaengine_submit(struct dma_async_tx_descriptor *tx)
{ return tx->tx_submit(tx); }
static inline void dma_async_issue_pending(struct dma_chan *chan)
{ chan->device->device_issue_pending(chan); }
static inline int dmaengine_terminate_async(struct dma_chan *chan)
{ return chan->device->device_terminate_all ? chan->device->device_terminate_all(chan) : -ENOSYS; }
static inline int dmaengine_terminate_all(struct dma_chan *chan)
{ return dmaengine_terminate_async(chan); }
static inline void dmaengine_synchronize(struct dma_chan *chan)
{ if (chan->device->device_synchronize) chan->device->device_synchronize(chan); }
static inline int dmaengine_terminate_sync(struct dma_chan *chan)
{
    int ret = dmaengine_terminate_async(chan);
    if (!ret) dmaengine_synchronize(chan);
    return ret;
}
static inline int dmaengine_pause(struct dma_chan *chan)
{ return chan->device->device_pause ? chan->device->device_pause(chan) : -ENOSYS; }
static inline int dmaengine_resume(struct dma_chan *chan)
{ return chan->device->device_resume ? chan->device->device_resume(chan) : -ENOSYS; }
static inline void async_tx_ack(struct dma_async_tx_descriptor *tx) { tx->flags |= DMA_CTRL_ACK; }
static inline void async_tx_clear_ack(struct dma_async_tx_descriptor *tx) { tx->flags &= ~DMA_CTRL_ACK; }
static inline bool async_tx_test_ack(struct dma_async_tx_descriptor *tx) { return tx->flags & DMA_CTRL_ACK; }
static inline enum dma_status dmaengine_tx_status(struct dma_chan *chan, dma_cookie_t cookie,
                                                  struct dma_tx_state *state)
{ return chan->device->device_tx_status(chan, cookie, state); }
static inline void dma_set_tx_state(struct dma_tx_state *state, dma_cookie_t last,
                                    dma_cookie_t used, u32 residue)
{
    if (state) *state = (struct dma_tx_state){ .last = last, .used = used, .residue = residue };
}
static inline enum dma_status dma_async_is_complete(dma_cookie_t cookie, dma_cookie_t last,
                                                    dma_cookie_t used)
{
    bool pending = last <= used ? cookie > last && cookie <= used : cookie > last || cookie <= used;
    return pending ? DMA_IN_PROGRESS : DMA_COMPLETE;
}
static inline enum dma_status dma_async_is_tx_complete(struct dma_chan *chan, dma_cookie_t cookie,
                                                       dma_cookie_t *last, dma_cookie_t *used)
{
    struct dma_tx_state state = {};
    enum dma_status status = dmaengine_tx_status(chan, cookie, &state);
    if (last) *last = state.last;
    if (used) *used = state.used;
    return status;
}
static inline int dmaengine_desc_set_reuse(struct dma_async_tx_descriptor *tx)
{
    struct dma_slave_caps caps;
    int ret = dma_get_slave_caps(tx->chan, &caps);
    if (ret) return ret;
    if (!caps.descriptor_reuse) return -EPERM;
    tx->flags |= DMA_CTRL_REUSE;
    return 0;
}
static inline bool dmaengine_desc_test_reuse(struct dma_async_tx_descriptor *tx)
{ return tx->flags & DMA_CTRL_REUSE; }
static inline void dmaengine_desc_clear_reuse(struct dma_async_tx_descriptor *tx)
{ tx->flags &= ~DMA_CTRL_REUSE; }
static inline int dmaengine_desc_free(struct dma_async_tx_descriptor *tx)
{ return dmaengine_desc_test_reuse(tx) && tx->desc_free ? tx->desc_free(tx) : -EPERM; }
#endif
