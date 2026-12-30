/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DMAENGINE_INT_H
#define DMAENGINE_INT_H
#include <linux/dmaengine.h>

static inline void dma_cookie_init(struct dma_chan *chan)
{
    chan->completed_cookie = DMA_MIN_COOKIE;
    chan->cookie = DMA_MIN_COOKIE;
}

static inline dma_cookie_t dma_cookie_assign(struct dma_async_tx_descriptor *tx)
{
    struct dma_chan *chan = tx->chan;
    dma_cookie_t id = chan->cookie == 0x7fffffff ? DMA_MIN_COOKIE : chan->cookie + 1;
    tx->cookie = id;
    __atomic_store_n(&chan->cookie, id, __ATOMIC_RELEASE);
    return id;
}

static inline void dma_cookie_complete(struct dma_async_tx_descriptor *tx)
{
    __atomic_store_n(&tx->chan->completed_cookie, tx->cookie, __ATOMIC_RELEASE);
    tx->cookie = 0;
}

static inline enum dma_status dma_cookie_status(struct dma_chan *chan, dma_cookie_t cookie,
                                                struct dma_tx_state *state)
{
    dma_cookie_t last = __atomic_load_n(&chan->completed_cookie, __ATOMIC_ACQUIRE);
    dma_cookie_t used = __atomic_load_n(&chan->cookie, __ATOMIC_ACQUIRE);
    dma_set_tx_state(state, last, used, 0);
    return dma_async_is_complete(cookie, last, used);
}

static inline void dma_set_residue(struct dma_tx_state *state, u32 bytes)
{ if (state) state->residue = bytes; }
static inline void dma_set_in_flight_bytes(struct dma_tx_state *state, u32 bytes)
{ if (state) state->in_flight_bytes = bytes; }

struct dmaengine_desc_callback {
    dma_async_tx_callback callback;
    dma_async_tx_callback_result callback_result;
    void *callback_param;
};
static inline void dmaengine_desc_get_callback(struct dma_async_tx_descriptor *tx,
                                                struct dmaengine_desc_callback *cb)
{
    cb->callback = tx->callback;
    cb->callback_result = tx->callback_result;
    cb->callback_param = tx->callback_param;
}
static inline bool dmaengine_desc_callback_valid(struct dmaengine_desc_callback *cb)
{ return cb->callback || cb->callback_result; }

static inline void dmaengine_desc_callback_invoke(struct dmaengine_desc_callback *cb,
                                                  const struct dmaengine_result *result)
{
    const struct dmaengine_result success = { .result = DMA_TRANS_NOERROR };
    if (cb->callback_result) cb->callback_result(cb->callback_param, result ?: &success);
    else if (cb->callback) cb->callback(cb->callback_param);
}

static inline void dmaengine_desc_get_callback_invoke(struct dma_async_tx_descriptor *tx,
                                                      const struct dmaengine_result *result)
{
    struct dmaengine_desc_callback cb;
    dmaengine_desc_get_callback(tx, &cb);
    dmaengine_desc_callback_invoke(&cb, result);
}

struct dma_chan *dma_get_slave_channel(struct dma_chan *chan);
struct dma_chan *dma_get_any_slave_channel(struct dma_device *device);
#endif
