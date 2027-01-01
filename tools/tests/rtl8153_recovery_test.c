/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>

/* Keep lock assertions without executing privileged CLI/STI in the host test. */
#undef spin_lock_irqsave
#define spin_lock_irqsave(lock, flags) do {                    \
    (flags) = 0;                                              \
    assert(!spin_is_locked(lock));                             \
    arch_spin_lock(&(lock)->rlock.raw_lock);                   \
} while (0)
#define spin_unlock_irqrestore(lock, flags) do {               \
    (void)(flags);                                            \
    assert(spin_is_locked(lock));                              \
    arch_spin_unlock(&(lock)->rlock.raw_lock);                 \
} while (0)

#include "../../drivers/net/usb/r8152.c"

struct work_slot {
    struct delayed_work *work;
    unsigned long expires;
    bool pending;
};

struct fake_adapter {
    struct net_device dev;
    _Alignas(NETDEV_ALIGN) struct r8152 tp;
    struct netdev_queue tx_queue;
    struct usb_device usb;
    struct work_slot link_work, tx_timeout, rx_retry;
    unsigned char tx_buffer[TX_DESCRIPTOR + RTL8153_ETH_MAX];
    unsigned char rx_buffer[RTL8153_RX_BYTES];
    unsigned char rx_frame[64];
    struct sk_buff rx_skb;
    unsigned tx_kills, rx_submits, packets_received, clear_halt_calls;
    unsigned rx_submit_failures, clear_halt_failures;
    unsigned buffers_freed, urbs_freed;
    int rx_submit_error, tx_submit_error;
    bool tx_active, rx_active, immediate_tx_completion, dispatch_watchdog_on_submit;
    bool netdev_unregistered, netdev_freed;
};

static struct fake_adapter adapter;
static struct urb tx_urb, rx_urb;
static unsigned long now;
static int preempt_depth;
static unsigned char long_queue;
struct workqueue_struct *system_long_wq = (void *)&long_queue;

uint64_t time_ticks(void)
{
    return now;
}

void queued_spin_lock_slowpath(struct qspinlock *lock, u32 val)
{
    (void)lock;
    (void)val;
    assert(!"no contended lock is possible in the fixture");
}

void preempt_count_add(int val)
{
    preempt_depth += val;
}

void preempt_count_sub(int val)
{
    assert(preempt_depth >= val);
    preempt_depth -= val;
}

static struct work_slot *slot_for(struct delayed_work *work)
{
    if (work == adapter.tx_timeout.work)
        return &adapter.tx_timeout;
    if (work == adapter.rx_retry.work)
        return &adapter.rx_retry;
    assert(work == adapter.link_work.work);
    return &adapter.link_work;
}

bool queue_delayed_work_on(int cpu, struct workqueue_struct *wq, struct delayed_work *work,
                           unsigned long delay)
{
    assert(cpu == WORK_CPU_UNBOUND);
    assert(wq == system_long_wq);
    struct work_slot *slot = slot_for(work);
    if (slot->pending)
        return false;
    slot->pending = true;
    slot->expires = now + delay;
    atomic_long_set(&slot->work->work.data, WORK_STRUCT_NO_POOL | WORK_STRUCT_PENDING);
    return true;
}

bool cancel_delayed_work(struct delayed_work *work)
{
    struct work_slot *slot = slot_for(work);
    bool pending = slot->pending;
    slot->pending = false;
    atomic_long_set(&slot->work->work.data, WORK_STRUCT_NO_POOL);
    return pending;
}

bool cancel_delayed_work_sync(struct delayed_work *work)
{
    assert(!spin_is_locked(&adapter.tp.io_lock));
    return cancel_delayed_work(work);
}

static void run_due_work(struct work_slot *slot)
{
    assert(slot->pending && time_after_eq(now, slot->expires));
    cancel_delayed_work(slot->work);
    slot->work->work.func(&slot->work->work);
}

static void complete_urb(struct urb *urb, int status, unsigned int actual)
{
    bool *active = urb == &tx_urb ? &adapter.tx_active : &adapter.rx_active;
    assert(*active);
    *active = false;
    urb->status = status;
    urb->actual_length = actual;
    urb->complete(urb);
}

int usb_submit_urb(struct urb *urb, gfp_t flags)
{
    if (urb == &tx_urb) {
        assert(flags == GFP_ATOMIC && !adapter.tx_active);
        assert(netif_queue_stopped(&adapter.dev));
        if (adapter.tx_submit_error) {
            int rc = adapter.tx_submit_error;
            adapter.tx_submit_error = 0;
            return rc;
        }
        adapter.tx_active = true;
        if (adapter.dispatch_watchdog_on_submit) {
            run_due_work(&adapter.tx_timeout);
            assert(!adapter.tx_kills && adapter.tx_active);
        }
        if (adapter.immediate_tx_completion)
            complete_urb(urb, 0, urb->transfer_buffer_length);
        return 0;
    }

    assert(urb == &rx_urb && !adapter.rx_active);
    assert(flags == GFP_ATOMIC || flags == GFP_KERNEL);
    ++adapter.rx_submits;
    if (adapter.rx_submit_failures) {
        --adapter.rx_submit_failures;
        return adapter.rx_submit_error;
    }
    adapter.rx_active = true;
    return 0;
}

void usb_kill_urb(struct urb *urb)
{
    assert(!spin_is_locked(&adapter.tp.io_lock));
    if (!adapter.tp.active) {
        assert(!adapter.rx_retry.pending && !adapter.tx_timeout.pending);
    }
    if (urb == &tx_urb && adapter.tx_active) {
        ++adapter.tx_kills;
        complete_urb(urb, -ENOENT, 0);
        /* A synchronous kill still rejects submissions during its callback. */
        assert(netif_queue_stopped(&adapter.dev));
    }
    if (urb == &rx_urb && adapter.rx_active)
        complete_urb(urb, -ENOENT, 0);
}

int usb_clear_halt(struct usb_device *dev, int pipe)
{
    assert(dev == &adapter.usb && pipe == (int)rx_urb.pipe);
    assert(!spin_is_locked(&adapter.tp.io_lock));
    ++adapter.clear_halt_calls;
    if (adapter.clear_halt_failures) {
        --adapter.clear_halt_failures;
        return -ETIMEDOUT;
    }
    return 0;
}

struct sk_buff *__netdev_alloc_skb(struct net_device *dev, unsigned int len, gfp_t flags)
{
    assert(dev == &adapter.dev && len <= sizeof(adapter.rx_frame) && flags == GFP_ATOMIC);
    adapter.rx_skb = (struct sk_buff){ .dev = dev, .head = adapter.rx_frame,
                                     .data = adapter.rx_frame, .end = sizeof(adapter.rx_frame) };
    return &adapter.rx_skb;
}

__be16 eth_type_trans(struct sk_buff *skb, struct net_device *dev)
{
    assert(dev == &adapter.dev && skb == &adapter.rx_skb);
    return 0x0008;
}

int netif_rx(struct sk_buff *skb)
{
    assert(skb == &adapter.rx_skb && skb->len == 60 && skb->data[0] == 2);
    assert(skb->protocol == 0x0008);
    ++adapter.packets_received;
    return 0;
}

void kfree_skb(struct sk_buff *skb)
{
    assert(skb && skb->len == 60);
}

int __skb_linearize(struct sk_buff *skb)
{
    (void)skb;
    assert(!"fixture provides linear Ethernet frames");
    return -EINVAL;
}

void _dev_warn(const struct device *dev, const char *fmt, ...)
{
    (void)dev;
    (void)fmt;
}

void __mutex_init(struct mutex *lock, const char *name, struct lock_class_key *key)
{
    (void)name;
    (void)key;
    atomic_long_set(&lock->owner, 0);
}

void mutex_lock(struct mutex *lock)
{
    assert(!atomic_long_read(&lock->owner));
    atomic_long_set(&lock->owner, 1);
}

void mutex_unlock(struct mutex *lock)
{
    assert(atomic_long_read(&lock->owner));
    atomic_long_set(&lock->owner, 0);
}

void init_timer_key(struct timer_list *timer, void (*fn)(struct timer_list *),
                    unsigned int flags, const char *name, struct lock_class_key *key)
{
    (void)timer;
    (void)fn;
    (void)flags;
    (void)name;
    (void)key;
}

void delayed_work_timer_fn(struct timer_list *timer)
{
    (void)timer;
    assert(!"fixture dispatches delayed work directly");
}

static void unused_link_work(struct work_struct *work)
{
    (void)work;
    assert(!"fixture does not poll media status");
}

static void open_adapter(void)
{
    set_bit(__LINK_STATE_START, &adapter.dev.state);
    assert(!rtl8152_open(&adapter.dev));
    assert(adapter.rx_active && !netif_queue_stopped(&adapter.dev));
}

static void init_adapter(void)
{
    adapter = (struct fake_adapter){0};
    now = 100;
    assert(netdev_priv(&adapter.dev) == &adapter.tp);
    adapter.dev._tx = &adapter.tx_queue;
    adapter.tp.udev = &adapter.usb;
    adapter.tp.netdev = &adapter.dev;
    adapter.tp.tx = &tx_urb;
    adapter.tp.rx = &rx_urb;
    adapter.usb.devnum = 1;
    tx_urb = (struct urb){ .dev = &adapter.usb, .context = &adapter.dev,
        .transfer_buffer = adapter.tx_buffer, .complete = write_bulk_callback };
    rx_urb = (struct urb){ .dev = &adapter.usb, .context = &adapter.dev,
        .pipe = usb_rcvbulkpipe(&adapter.usb, 1), .complete = read_bulk_callback,
        .transfer_buffer = adapter.rx_buffer, .transfer_buffer_length = sizeof(adapter.rx_buffer) };
    spin_lock_init(&adapter.tp.io_lock);
    spin_lock_init(&adapter.tx_queue._xmit_lock);
    mutex_init(&adapter.tp.lifecycle_lock);
    INIT_DELAYED_WORK(&adapter.tp.link_work, unused_link_work);
    INIT_DELAYED_WORK(&adapter.tp.tx_timeout_work, rtl8152_tx_timeout);
    INIT_DELAYED_WORK(&adapter.tp.rx_retry_work, rtl8152_rx_retry);
    adapter.link_work.work = &adapter.tp.link_work;
    adapter.tx_timeout.work = &adapter.tp.tx_timeout_work;
    adapter.rx_retry.work = &adapter.tp.rx_retry_work;
    open_adapter();
}

static void close_adapter(void)
{
    clear_bit(__LINK_STATE_START, &adapter.dev.state);
    assert(!rtl8152_close(&adapter.dev));
    assert(!adapter.tx_active && !adapter.rx_active && netif_queue_stopped(&adapter.dev));
    assert(!adapter.link_work.pending && !adapter.tx_timeout.pending && !adapter.rx_retry.pending);
}

static void send_frame(void)
{
    unsigned char frame[60] = {0x02};
    struct sk_buff skb = { .data = frame, .len = sizeof(frame) };
    unsigned long flags;
    spin_lock_irqsave(&adapter.tx_queue._xmit_lock, flags);
    assert(rtl8152_start_xmit(&skb, &adapter.dev) == NETDEV_TX_OK);
    spin_unlock_irqrestore(&adapter.tx_queue._xmit_lock, flags);
}

static void check_tx_recovery(void)
{
    init_adapter();
    adapter.tx_submit_error = -ENOMEM;
    send_frame();
    assert(!adapter.tx_active && !netif_queue_stopped(&adapter.dev));
    assert(!adapter.tx_timeout.pending && adapter.dev.stats.tx_dropped == 1);

    adapter.immediate_tx_completion = true;
    send_frame();
    assert(!adapter.tx_active && !netif_queue_stopped(&adapter.dev));
    assert(adapter.dev.stats.tx_packets == 1);

    adapter.immediate_tx_completion = false;
    send_frame();
    assert(adapter.tx_active && netif_queue_stopped(&adapter.dev));
    unsigned long old_deadline = now + msecs_to_jiffies(2000);
    now += msecs_to_jiffies(500);
    complete_urb(&tx_urb, 0, tx_urb.transfer_buffer_length);
    send_frame();

    /* A worker dispatched for the old packet may run during a newer packet. */
    now = old_deadline;
    assert(adapter.tx_timeout.expires == old_deadline);
    run_due_work(&adapter.tx_timeout);
    assert(!adapter.tx_kills && adapter.tx_active && netif_queue_stopped(&adapter.dev));
    assert(adapter.tx_timeout.expires == now + msecs_to_jiffies(500));

    now = adapter.tx_timeout.expires;
    run_due_work(&adapter.tx_timeout);
    assert(adapter.tx_kills == 1 && !adapter.tx_active && !netif_queue_stopped(&adapter.dev));
    assert(adapter.dev.stats.tx_errors == 1);
    send_frame();
    complete_urb(&tx_urb, 0, tx_urb.transfer_buffer_length);
    assert(adapter.dev.stats.tx_packets == 3);
    close_adapter();
}

static void receive_frame(void)
{
    adapter.rx_buffer[0] = 64;
    adapter.rx_buffer[RX_DESCRIPTOR] = 2;
    complete_urb(&rx_urb, 0, RX_DESCRIPTOR + 64);
}

static void check_old_watchdog_while_submitting(void)
{
    init_adapter();
    send_frame();
    complete_urb(&tx_urb, 0, tx_urb.transfer_buffer_length);
    now = adapter.tx_timeout.expires;
    adapter.dispatch_watchdog_on_submit = true;
    send_frame();
    assert(adapter.tx_timeout.pending);
    assert(adapter.tx_timeout.expires == now + msecs_to_jiffies(2000));
    complete_urb(&tx_urb, 0, tx_urb.transfer_buffer_length);
    close_adapter();
}

static void run_rx_retry(void)
{
    assert(!adapter.rx_active && adapter.rx_retry.expires == now + msecs_to_jiffies(250));
    now = adapter.rx_retry.expires;
    run_due_work(&adapter.rx_retry);
}

static void check_rx_recovery(void)
{
    init_adapter();
    adapter.rx_submit_failures = 2;
    adapter.rx_submit_error = -ENOMEM;
    receive_frame();
    assert(adapter.packets_received == 1 && adapter.rx_submits == 2);
    run_rx_retry();
    assert(adapter.rx_submits == 3);
    run_rx_retry();
    assert(adapter.rx_active && !adapter.rx_retry.pending && adapter.rx_submits == 4);
    receive_frame();
    assert(adapter.packets_received == 2 && adapter.rx_active);

    adapter.clear_halt_failures = 1;
    complete_urb(&rx_urb, -EPIPE, 0);
    run_rx_retry();
    assert(adapter.clear_halt_calls == 1);
    run_rx_retry();
    assert(adapter.clear_halt_calls == 2 && adapter.rx_active);

    adapter.rx_submit_failures = 1;
    adapter.rx_submit_error = -ENODEV;
    receive_frame();
    assert(!adapter.rx_active && !adapter.rx_retry.pending);
    close_adapter();
}

static void check_close_and_reopen(void)
{
    init_adapter();
    send_frame();
    adapter.rx_submit_failures = 1;
    adapter.rx_submit_error = -ENOMEM;
    receive_frame();
    assert(adapter.tx_timeout.pending && adapter.rx_retry.pending);
    close_adapter();
    assert(adapter.tx_kills == 1);

    open_adapter();
    send_frame();
    assert(adapter.tx_timeout.pending && adapter.tx_active);
    complete_urb(&rx_urb, -ESHUTDOWN, 0);
    assert(!adapter.rx_retry.pending);
    close_adapter();
}

void unregister_netdev(struct net_device *dev)
{
    assert(dev == &adapter.dev && !adapter.netdev_unregistered);
    assert(!adapter.tx_active && !adapter.rx_active && netif_queue_stopped(dev));
    assert(!adapter.link_work.pending && !adapter.tx_timeout.pending && !adapter.rx_retry.pending);
    /* Attempt to reopen before unregistration clears the running bit. */
    assert(netif_running(dev) && rtl8152_open(dev) == -ENODEV);
    close_adapter();
    adapter.netdev_unregistered = true;
}

void kernel_free(void *memory)
{
    assert(adapter.netdev_unregistered && adapter.buffers_freed < 2);
    assert(memory == adapter.rx_buffer || memory == adapter.tx_buffer);
    ++adapter.buffers_freed;
}

void usb_free_urb(struct urb *urb)
{
    assert(adapter.buffers_freed == 2 && adapter.urbs_freed < 2);
    assert(urb == &tx_urb || urb == &rx_urb);
    ++adapter.urbs_freed;
}

void free_netdev(struct net_device *dev)
{
    assert(dev == &adapter.dev && adapter.urbs_freed == 2 && !adapter.netdev_freed);
    adapter.netdev_freed = true;
}

static void check_disconnect(void)
{
    init_adapter();
    send_frame();
    adapter.rx_submit_failures = 1;
    adapter.rx_submit_error = -ENOMEM;
    receive_frame();
    assert(adapter.tx_timeout.pending && adapter.rx_retry.pending);

    struct usb_interface intf = {0};
    usb_set_intfdata(&intf, &adapter.dev);
    rtl8152_disconnect(&intf);
    assert(!usb_get_intfdata(&intf) && adapter.netdev_freed && adapter.tx_kills == 1);
}

int main(void)
{
    check_tx_recovery();
    check_old_watchdog_while_submitting();
    check_rx_recovery();
    check_close_and_reopen();
    check_disconnect();
    assert(!preempt_depth);
    puts("PASS RTL8153 transmit timeout, receive retry, close and disconnect");
    return 0;
}
