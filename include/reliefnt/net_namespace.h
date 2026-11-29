/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_NET_NAMESPACE_H
#define RELIEFNT_NET_NAMESPACE_H

#include <stdint.h>

struct user_namespace;

/** @brief Reference-counted network identity with an immutable user owner.
 * NULL denotes the permanent initial network namespace. Tasks and sockets own
 * independent references. Execution ownership serializes namespace publication.
 */
struct net_namespace {
    uint64_t references;
    struct user_namespace *user_ns;
};

/** @brief Allocate an empty network identity and retain its user owner.
 * @param owner Borrowed user namespace, NULL for the initial user namespace.
 * @param out Required output, cleared on failure, owning one reference on success.
 * @return Zero, -EINVAL or -ENOMEM. Caller supplies execution ownership and
 * authorization. The identity does not copy interfaces or protocol state.
 */
int net_namespace_create(struct user_namespace *owner, struct net_namespace **out);

/** @brief Retain a live network identity without allocating or taking locks.
 * @param ns Borrowed namespace, nullable for the permanent initial namespace.
 * @return The same pointer with one additional owned reference.
 */
struct net_namespace *net_namespace_get(struct net_namespace *ns);

/** @brief Release a network identity and its owner after the final reference.
 * @param ns Owned reference, nullable for the permanent initial namespace.
 * Does not acquire scheduler or network locks or access task state.
 */
void net_namespace_put(struct net_namespace *ns);

#endif
