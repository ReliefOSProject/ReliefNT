/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <reliefnt/heap.h>

static struct net_ipv6_state initial_state = {
    .all_controls = IPV6_CONTROL_DEFAULTS,
    .default_controls = IPV6_CONTROL_DEFAULTS,
};

/** @copydoc net_ipv6_state_get */
struct net_ipv6_state *net_ipv6_state_get(struct net_namespace *ns)
{
    return ns ? ns->ipv6 : &initial_state;
}

/** @copydoc net_ipv6_state_create */
struct net_ipv6_state *net_ipv6_state_create(struct net_namespace *ns)
{
    struct net_ipv6_state *state = kernel_malloc(sizeof(*state));
    if (!state) return NULL;
    *state = (struct net_ipv6_state){.net_ns = ns, .initialized = true,
                                    .all_controls = IPV6_CONTROL_DEFAULTS,
                                    .default_controls = IPV6_CONTROL_DEFAULTS,
                                    .next = initial_state.next};
    initial_state.next = state;
    return state;
}

/** @copydoc net_ipv6_state_reset */
void net_ipv6_state_reset(struct net_ipv6_state *state)
{
    for (uint32_t i = 0; i < IPV6_PENDING_MAX; ++i)
        if (state->pending[i].used) kernel_free(state->pending[i].data);
    for (uint32_t i = 0; i < IPV6_REASM_MAX; ++i) {
        kernel_free(state->reassembly[i].data);
        kernel_free(state->reassembly[i].bitmap);
        kernel_free(state->reassembly[i].prefix);
    }
    while (state->links) {
        struct ipv6_link *link = state->links;
        state->links = link->next;
        kernel_free(link);
    }
    *state = (struct net_ipv6_state){.net_ns = state->net_ns, .next = state->next,
        .all_controls = IPV6_CONTROL_DEFAULTS, .default_controls = IPV6_CONTROL_DEFAULTS};
}

/** @copydoc net_ipv6_state_destroy */
void net_ipv6_state_destroy(struct net_ipv6_state *state)
{
    struct net_ipv6_state **slot = &initial_state.next;
    while (*slot && *slot != state) slot = &(*slot)->next;
    if (*slot) *slot = state->next;
    net_ipv6_state_reset(state);
    kernel_free(state);
}
