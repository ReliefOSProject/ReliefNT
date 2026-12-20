/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_QEMU_WLAN_TRANSPORT_H
#define RELIEFNT_QEMU_WLAN_TRANSPORT_H

#include <reliefnt/net_wlan.h>

#define QEMU_WLAN_SIGNATURE 0x4e414c57u /* WLAN, little-endian */
#define QEMU_WLAN_VERSION 2u
#define QEMU_WLAN_REGION_BYTES (64u * 1024u)
#define QEMU_WLAN_RING_SLOTS 16u
#define QEMU_WLAN_FRAME_BYTES 1536u

/** @brief Single-producer, single-consumer shared-memory queue cursors.
 * Each side exclusively writes its own cursor. A release publication transfers
 * the slot; the other side takes ownership only after an acquire load.
 */
struct qemu_wlan_queue {
    uint32_t producer, consumer;
};

/** @brief Ethernet data delivered by the simulated FullMAC after association. */
struct qemu_wlan_frame {
    uint64_t association;
    uint32_t length, reserved;
    uint8_t data[QEMU_WLAN_FRAME_BYTES];
};

/** @brief Version-two wire command with a fixed layout independent of kernel state.
 * The open-network backend receives only these fields. Its provider rejects
 * secure CONNECT parameters before publishing a command.
 */
struct qemu_wlan_request {
    uint64_t token;
    uint32_t command;
    uint16_t reason, reserved;
    struct net_wlan_target target;
};

/** @brief One fresh ivshmem BAR2 region per virtual station boot.
 * The backend sets the signature last. The station owns guest_online; it is
 * initially zero. The host owns command/TX consumers and event/RX producers.
 */
struct qemu_wlan_region {
    uint32_t signature, version, size, guest_online;
    uint8_t mac[6], reserved[2];
    struct qemu_wlan_queue commands, events, tx, rx;
    struct qemu_wlan_request request[QEMU_WLAN_RING_SLOTS];
    struct net_wlan_event event[QEMU_WLAN_RING_SLOTS];
    struct qemu_wlan_frame transmit[QEMU_WLAN_RING_SLOTS], receive[QEMU_WLAN_RING_SLOTS];
};

_Static_assert(sizeof(struct qemu_wlan_region) <= QEMU_WLAN_REGION_BYTES, "QEMU WLAN region");
_Static_assert(sizeof(struct qemu_wlan_request) == 64, "QEMU WLAN request");
_Static_assert(sizeof(struct net_wlan_event) == 72, "QEMU WLAN event");

/** @brief Find the producer's next free slot.
 * @param queue Shared cursors. @param position Required absolute cursor output.
 * @return True when the producer owns the indicated slot.
 */
static inline bool qemu_wlan_write_slot(const struct qemu_wlan_queue *queue, uint32_t *position)
{
    uint32_t producer = __atomic_load_n(&queue->producer, __ATOMIC_RELAXED);
    uint32_t consumer = __atomic_load_n(&queue->consumer, __ATOMIC_ACQUIRE);
    *position = producer;
    return producer - consumer < QEMU_WLAN_RING_SLOTS;
}

/** @brief Find the consumer's next published slot.
 * @param queue Shared cursors. @param position Required absolute cursor output.
 * @return True for a bounded, nonempty queue.
 */
static inline bool qemu_wlan_read_slot(const struct qemu_wlan_queue *queue, uint32_t *position)
{
    uint32_t producer = __atomic_load_n(&queue->producer, __ATOMIC_ACQUIRE);
    uint32_t consumer = __atomic_load_n(&queue->consumer, __ATOMIC_RELAXED);
    *position = consumer;
    return producer != consumer && producer - consumer <= QEMU_WLAN_RING_SLOTS;
}

/** @brief Publish initialized contents and release the slot to the consumer.
 * @param queue Shared cursors. @param position Previously reserved producer cursor.
 */
static inline void qemu_wlan_publish(struct qemu_wlan_queue *queue, uint32_t position)
{
    __atomic_store_n(&queue->producer, position + 1u, __ATOMIC_RELEASE);
}

/** @brief Release a consumed slot back to the producer.
 * @param queue Shared cursors. @param position Previously acquired consumer cursor.
 */
static inline void qemu_wlan_release(struct qemu_wlan_queue *queue, uint32_t position)
{
    __atomic_store_n(&queue->consumer, position + 1u, __ATOMIC_RELEASE);
}

#endif
