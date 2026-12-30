/* Verify that independent NIC contexts retain distinct identities and owners. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../kernel/device/manager_internal.h"
#include <reliefnt/driver_manager_phase.h>
#include <reliefnt/proc_stats.h>
#include <reliefnt/deferred.h>
#include <reliefnt/net_wlan.h>
#include <linux/errno.h>

extern void netdev_rx_notify(uint32_t) __attribute__((weak));
extern uint32_t netdev_rx_take(uint32_t) __attribute__((weak));
static unsigned wakeups;
void kernel_deferred_request(enum kernel_deferred_service service) { (void)service; ++wakeups; }

int32_t loading_slot = -1;
struct driver_slot driver_slots[RELIEFOS_DRIVER_MAX];
struct kernel_spinlock manager_service_lock = KERNEL_SPINLOCK_INIT;
static unsigned attached[64], detached[64], attaches, detaches;
void net_device_attached(uint32_t id) { attached[attaches++] = id; }
void net_device_detached(uint32_t id) { detached[detaches++] = id; }
void kernel_spin_lock_irqsave(struct kernel_spinlock *lock, uint64_t *flags)
{ assert(!lock->state); lock->state = 1; *flags = 0; }
void kernel_spin_unlock_irqrestore(struct kernel_spinlock *lock, uint64_t flags)
{ (void)flags; assert(lock->state); lock->state = 0; }
static struct kernel_spinlock execution_lock = KERNEL_SPINLOCK_INIT;
void kernel_execution_lock_irqsave(uint64_t *flags)
{ kernel_spin_lock_irqsave(&execution_lock, flags); }
void kernel_execution_unlock_irqrestore(uint64_t flags)
{ kernel_spin_unlock_irqrestore(&execution_lock, flags); }
void driver_memcpy(void *out, const void *in, uint64_t size) { memcpy(out, in, size); }
void driver_memzero(void *out, uint64_t size) { memset(out, 0, size); }
void *kernel_malloc(size_t size) { return calloc(1, size); }
void kernel_free(void *p) { free(p); }

struct nic { uint8_t mac[6]; unsigned tx; uint8_t rx; unsigned link_down; };
static int ready(void *arg) { return arg && !((struct nic *)arg)->link_down; }
static const uint8_t *mac(void *arg) { return ((struct nic *)arg)->mac; }
static int send(void *arg, const void *frame, uint32_t length)
{ assert(frame && length == 1); ++((struct nic *)arg)->tx; return 0; }
static int poll(void *arg, void *frame, uint32_t capacity, uint32_t *length)
{ assert(capacity); *(uint8_t *)frame = ((struct nic *)arg)->rx; *length = 1; return 1; }
static void info(void *arg, struct e1000_info *out)
{ *out = (struct e1000_info){.present = 1, .active = 1}; memcpy(out->mac, mac(arg), 6); }
static const struct reliefnt_netdev_ops ops = {1, sizeof(ops), ready, mac, send, poll, info};

static uint32_t closing_ifindex;

static int send_during_removal(void *context, const void *frame, uint32_t length)
{
    assert(netdev_hotplug_detach(closing_ifindex) == -EBUSY);
    assert(!netdev_is_ready(closing_ifindex));
    netdev_rx_notify(closing_ifindex);
    assert(!netdev_rx_take(0));
    return send(context, frame, length);
}

static void check_hotplug_services(void)
{
    struct nic first = {{2, 0, 0, 0, 1, 1}, 0, 1, 0};
    struct nic second = {{2, 0, 0, 0, 1, 2}, 0, 2, 0};
    struct reliefnt_netdev_ops removable = ops;
    removable.send = send_during_removal;
    uint32_t old, other;
    unsigned published = attaches, removed = detaches;
    assert(!netdev_hotplug_attach(&removable, &first, &closing_ifindex));
    assert(!netdev_hotplug_attach(&ops, &second, &other));
    old = closing_ifindex;
    assert(old < other && attached[published] == old && attached[published + 1] == other);
    netdev_rx_notify(old);
    uint8_t frame = 0;
    assert(!netdev_send(old, &frame, 1) && first.tx == 1 && detaches == removed);
    assert(netdev_send(old, &frame, 1) == -ENODEV);
    assert(!netdev_hotplug_detach(old) && detached[removed] == old);
    assert(!netdev_hotplug_detach(old) && detaches == removed + 1);
    assert(!netdev_send(other, &frame, 1) && second.tx == 1);
    assert(!netdev_hotplug_attach(&ops, &first, &closing_ifindex) && closing_ifindex > other);
    assert(!netdev_hotplug_detach(closing_ifindex));
    assert(!netdev_hotplug_detach(other) && !netdev_next(0));
    puts("PASS hotplug identities, removal during a pinned callback and stale RX rejection");
}

#ifdef CONFIG_WLAN
static struct nic *wireless_context;
static unsigned wireless_enabled, wireless_polled, wireless_key_calls, wireless_auth_calls;

/** @brief Check key dispatch outside the registry lock while its owner stays pinned.
 * @param context Retained wireless NIC. @param request Borrowed key operation.
 * @return A provider error unchanged through the service boundary.
 */
static int wireless_key(void *context, const struct net_wlan_key_request *request)
{
    assert(context == wireless_context && !manager_service_lock.state);
    assert(request && request->token == 17 && request->association == 9);
    driver_manager_service_close(0);
    assert(!netdev_wlan_present(0xffffffffu));
    driver_manager_service_reopen(0);
    ++wireless_key_calls;
    return -28;
}

/** @brief Check external-auth dispatch outside the registry lock with its owner pinned.
 * @param context Retained wireless NIC. @param request Borrowed authentication operation.
 * @return A provider error unchanged through the service boundary.
 */
static int wireless_auth(void *context, const struct net_wlan_auth_request *request)
{
    assert(context == wireless_context && !manager_service_lock.state);
    assert(request && request->token == 19 && request->frequency == 2412);
    driver_manager_service_close(0);
    assert(!netdev_wlan_present(0xffffffffu));
    driver_manager_service_reopen(0);
    ++wireless_auth_calls;
    return -11;
}

/** @brief Check retained context and reentrant registry access in an enable callback.
 * @param context Pinned wireless NIC.
 */
static void wireless_enable(void *context)
{
    assert(context == wireless_context && !manager_service_lock.state);
    driver_manager_service_close(0);
    driver_manager_service_reopen(0);
    ++wireless_enabled;
}

/** @brief Accept a copied control token in the service dispatch fixture.
 * @param context Pinned wireless NIC. @param request Borrowed control request.
 * @return Zero on the expected request.
 */
static int wireless_submit(void *context, const struct net_wlan_request *request)
{ assert(context == wireless_context && request->token == 9); return 0; }

/** @brief Return one copied BSS control event through legacy dispatch.
 * @param context Pinned NIC. @param out Required event output. @return One event.
 */
static int wireless_poll(void *context, struct net_wlan_event *out)
{
    assert(context == wireless_context && !manager_service_lock.state);
    *out = (struct net_wlan_event){.token = 9, .type = NET_WLAN_SCAN_BSS};
    ++wireless_polled;
    return 1;
}

/** @brief Return an event with complete atomic information elements.
 * @param context Pinned NIC. @param out Event output. @param ies IE output.
 * @return One event.
 */
static int wireless_poll_info(void *context, struct net_wlan_event *out, struct net_wlan_ies *ies)
{
    *ies = (struct net_wlan_ies){.length = 3, .bytes = {0, 1, 'A'}};
    return wireless_poll(context, out);
}

/** @brief Supply one immutable channel in the service fixture.
 * @param context Pinned NIC. @param out Capability output. @return Zero.
 */
static int wireless_capabilities(void *context, struct net_wlan_capabilities *out)
{
    assert(context == wireless_context);
    *out = (struct net_wlan_capabilities){
        .count = 1, .channels = {{2412, 0}},
        .bitrates = {{10, 20, 55, 110, 60, 90, 120, 180, 240, 360, 480, 540}},
    };
    return 0;
}

/** @brief Check optional WLAN callbacks, owner publication and legacy IE fallback. */
static void check_wireless_services(void)
{
    struct nic nic = {{2, 0, 0, 0, 0, 4}, 0, 0xd4, 0};
    wireless_context = &nic;
    const struct reliefnt_wlan_ops full = {
        .submit = wireless_submit, .poll = wireless_poll, .capabilities = wireless_capabilities,
        .poll_info = wireless_poll_info, .enable = wireless_enable, .key = wireless_key,
        .auth = wireless_auth,
    };
    const struct reliefnt_wlan_ops legacy = {
        .submit = wireless_submit, .poll = wireless_poll, .capabilities = wireless_capabilities,
    };
    uint32_t first, second;
    loading_slot = 0;
    assert(!driver_register_wlan_netdev(&ops, &full, &nic, &first));
    assert(!driver_register_wlan_netdev(&ops, &legacy, &nic, &second));
    struct net_wlan_event event;
    struct net_wlan_ies ies = {.length = 42};
    const struct net_wlan_key_request key = {.token = 17, .association = 9};
    const struct net_wlan_auth_request auth = {.token = 19, .frequency = 2412};
    netdev_wlan_enable(first);
    assert(!wireless_enabled && !netdev_wlan_present(first));
    assert(netdev_wlan_key(first, &key) == -19 && !wireless_key_calls);
    assert(netdev_wlan_auth(first, &auth) == -19 && !wireless_auth_calls);
    assert(netdev_wlan_poll_info(first, &event, &ies) == -19 && !ies.length);
    driver_manager_service_enable(0);
    driver_netdev_publish_owner(0);
    loading_slot = -1;
    assert(netdev_wlan_present(first) && netdev_wlan_present(second));
    assert(netdev_wlan_key(first, &key) == -28 && wireless_key_calls == 1);
    assert(netdev_wlan_key(second, &key) == -95 && wireless_key_calls == 1);
    assert(netdev_wlan_auth(first, &auth) == -11 && wireless_auth_calls == 1);
    assert(netdev_wlan_auth(second, &auth) == -95 && wireless_auth_calls == 1);
    netdev_wlan_enable(first);
    netdev_wlan_enable(second);
    assert(wireless_enabled == 1);
    const struct net_wlan_request request = {.token = 9};
    assert(!netdev_wlan_submit(first, &request));
    struct net_wlan_capabilities capabilities;
    assert(!netdev_wlan_capabilities(first, &capabilities) && capabilities.count == 1);
    assert(netdev_wlan_poll_info(first, NULL, &ies) == -22);
    assert(netdev_wlan_poll_info(first, &event, NULL) == -22 && !wireless_polled);
    assert(netdev_wlan_poll_info(first, &event, &ies) == 1 && event.token == 9);
    assert(ies.length == 3 && !memcmp(ies.bytes, "\0\1A", 3));
    ies.length = 42;
    assert(netdev_wlan_poll_info(second, &event, &ies) == 1 && !ies.length && wireless_polled == 2);
    driver_manager_service_close(0);
    netdev_wlan_enable(first);
    assert(wireless_enabled == 1 && !netdev_wlan_present(first));
    assert(netdev_wlan_key(first, &key) == -19 && wireless_key_calls == 1);
    assert(netdev_wlan_auth(first, &auth) == -19 && wireless_auth_calls == 1);
    driver_manager_service_drain(0);
    driver_netdev_remove_owner(0);
    netdev_wlan_enable(first);
    assert(wireless_enabled == 1 && !netdev_next(0));
    assert(netdev_wlan_key(first, &key) == -19 && wireless_key_calls == 1);
    assert(netdev_wlan_auth(first, &auth) == -19 && wireless_auth_calls == 1);
    puts("PASS WLAN service owner pins, optional enable, complete IE dispatch and legacy fallback");
}
#endif

int main(void)
{
    struct nic a = {{2,0,0,0,0,1},0,0xa1,0}, b = {{2,0,0,0,0,2},0,0xb2,0};
    struct nic c = {{2,0,0,0,0,3},0,0xc3,0};
    uint32_t ia, ib, ic;
    loading_slot = 0;
    assert(!driver_register_netdev(&ops, &a, &ia));
    assert(!driver_register_netdev(&ops, &b, &ib));
    assert(ia == 2 && ib == 3 && netdev_next(0) == 0 && !attaches);
    if (!netdev_rx_notify || !netdev_rx_take) {
        fputs("FAIL: IRQ receive notification is unavailable\n", stderr); return 1;
    }
    netdev_rx_notify(ia); /* An early IRQ is retained until publication. */
    assert(!netdev_rx_take(0));
    driver_manager_service_enable(0); driver_netdev_publish_owner(0);
    assert(netdev_rx_take(0)==ia && !netdev_rx_take(0));
    netdev_rx_notify(ia); netdev_rx_notify(ia); netdev_rx_notify(ib);
    assert(netdev_rx_take(ia)==ib && netdev_rx_take(ib)==ia && !netdev_rx_take(0));
    assert(wakeups);
    loading_slot = 1;
    assert(!driver_register_netdev(&ops, &c, &ic) && ic == 4);
    driver_manager_service_enable(1); driver_netdev_publish_owner(1);
    loading_slot = -1;
    assert(attaches == 3 && attached[0] == ia && attached[1] == ib && attached[2] == ic);
    assert(netdev_next(0) == ia && netdev_next(ia) == ib && netdev_next(ib) == ic);
    assert(netdev_is_ready(ib) && !memcmp(netdev_mac(ib), b.mac, 6));
    uint8_t byte = 9; uint32_t length = 0;
    assert(!netdev_send(ib, &byte, 1) && b.tx == 1 && !a.tx && !c.tx);
    assert(netdev_poll(ic, &byte, 1, &length) == 1 && length == 1 && byte == 0xc3);
    struct net_proc_counters counts;
    netdev_counters(ib, &counts); assert(counts.tx_packets == 1 && !counts.rx_packets);
    netdev_counters(ic, &counts); assert(!counts.tx_packets && counts.rx_packets == 1);
    /* Carrier negotiation has no received packet to classify as an RX error. */
    c.link_down = 1;
    assert(netdev_poll(ic, &byte, 1, &length) == -19 && length == 0);
    netdev_counters(ic, &counts);
    assert(counts.rx_packets == 1 && !counts.rx_errors && !counts.rx_drops);
    assert(netdev_poll_notified(ic,&byte,1,&length)==1 && length==1);
    netdev_counters(ic,&counts); assert(counts.rx_packets==2 && !counts.rx_errors);
    c.link_down = 0;
    driver_manager_service_close(0); driver_manager_service_drain(0);
    netdev_rx_notify(ia);
    driver_netdev_remove_owner(0);
    assert(!netdev_rx_take(0));
    unsigned before_wakeups=wakeups;
    netdev_rx_notify(ia); netdev_rx_notify(0xffffffffu);
    assert(wakeups==before_wakeups && !netdev_rx_take(0));
    assert(detaches == 2 && detached[0] == ia && detached[1] == ib);
    assert(netdev_next(0) == ic && !netdev_is_ready(ia));
    struct e1000_info absent = {.present = 1}; netdev_get_info(ia, &absent);
    assert(!absent.present && netdev_send(ia, &byte, 1) < 0);
    assert(!netdev_send(ic, &byte, 1) && c.tx == 1);
    loading_slot = 0; assert(!driver_register_netdev(&ops, &a, &ia) && ia == 5);
    driver_manager_service_enable(0); driver_netdev_publish_owner(0);
    assert(netdev_next(ic) == ia);
    /* The core must not impose a fixed 16-NIC registry limit. */
    for (unsigned n=0; n<20; ++n) {
        uint32_t more;
        assert(!driver_register_netdev(&ops, &a, &more) && more == 6+n);
    }
    driver_netdev_publish_owner(0);
    assert(netdev_next(24) == 25 && netdev_next(25) == 0);
    driver_manager_service_close(0); driver_manager_service_drain(0);
    driver_netdev_remove_owner(0);
    driver_manager_service_close(1); driver_manager_service_drain(1);
    driver_netdev_remove_owner(1);
    assert(!netdev_next(0));
#ifdef CONFIG_WLAN
    check_wireless_services();
#endif
    check_hotplug_services();
    puts("PASS netdev owner isolation, context dispatch, publication and stable ifindex");
    return 0;
}
