/* SPDX-License-Identifier: Apache-2.0 */
#include "ahci.h"
#include <linux/slab.h>
#include <linux/errno.h>

static struct ahci_port_dma *ports;

_Static_assert(AHCI_MAX_SECTORS * 512u <= AHCI_DMA_DATA_BYTES,
               "ATA request limit must fit the owned DMA data buffer");
_Static_assert(AHCI_DMA_DATA_BYTES <= (1u << 22),
               "One AHCI PRDT entry must describe the complete data buffer");

/** @brief Look up a live driver-owned backing without acquiring a self reference.
 * @param port Mapped hardware-port identity, never dereferenced by lookup.
 * @return Borrowed context or NULL; caller holds transport exclusion through use.
 */
struct ahci_port_dma *ahci_dma_find(struct ahci_hba_port *port)
{
    for (struct ahci_port_dma *dma = ports; dma; dma = dma->next)
        if (dma->port == port) return dma;
    return NULL;
}

/** @brief Expose list head for serialized driver quiesce/retry.
 * @return Borrowed head or NULL; transport exclusion must remain held.
 */
struct ahci_port_dma *ahci_dma_first(void) { return ports; }

/** @brief Allocate complete per-port descriptor and payload ownership atomically.
 * @param port Stable stopped hardware-port identity.
 * @param dev DMA owner with the controller address mask installed.
 * @param out Required borrowed result, NULL on failure.
 * @return Zero or -EINVAL/-EBUSY/allocation errno; no hardware or callback calls.
 * Caller holds transport exclusion; publication occurs only after both allocations.
 */
int ahci_dma_create(struct ahci_hba_port *port, struct device *dev,
                    struct ahci_port_dma **out)
{
    if (!out) return -EINVAL;
    *out = NULL;
    if (!port || !dev) return -EINVAL;
    struct ahci_port_dma *dma = ahci_dma_find(port);
    if (dma) {
        if (dma->dev != dev) return -EBUSY;
        *out = dma;
        return 0;
    }
    dma = kzalloc(sizeof(*dma), GFP_KERNEL);
    if (!dma) return -ENOMEM;
    dma->dev = dev;
    dma->port = port;
    dma->descriptors = dma_alloc_coherent(dev, 4096, &dma->descriptors_dma, GFP_KERNEL);
    if (dma->descriptors)
        dma->data = dma_alloc_coherent(dev, AHCI_DMA_DATA_BYTES, &dma->data_dma, GFP_KERNEL);
    if (!dma->data) {
        if (dma->descriptors)
            dma_free_coherent(dev, 4096, dma->descriptors, dma->descriptors_dma);
        kfree(dma);
        return -ENOMEM;
    }
    dma->next = ports;
    ports = dma;
    *out = dma;
    return 0;
}

/** @brief Translate only the CPU alias of the owned slot-zero header.
 * @param dma Stable per-port backing, serialized by transport exclusion.
 * @return Borrowed header or NULL for absent backing.
 */
struct ahci_cmd_header *ahci_dma_header(struct ahci_port_dma *dma)
{
    return dma ? dma->descriptors : NULL;
}

/** @brief Translate only the CPU alias of the owned slot-zero command table.
 * @param dma Stable per-port backing, serialized by transport exclusion.
 * @return Borrowed table or NULL for absent backing.
 */
struct ahci_cmd_table *ahci_dma_table(struct ahci_port_dma *dma)
{
    return dma && dma->descriptors ?
        (void *)((unsigned char *)dma->descriptors + AHCI_DMA_TABLE_OFFSET) : NULL;
}

/** @brief Reinitialize command RAM after stopping both command and FIS engines.
 * @param dma Exclusively locked stable per-port backing.
 * @param stopped Hardware CR/FR have cleared; false changes no backing.
 * @return Zero, -EINVAL for absent backing, or -EBUSY for failed STOP.
 */
int ahci_dma_reset(struct ahci_port_dma *dma, bool stopped)
{
    if (!dma || !dma->descriptors) return -EINVAL;
    if (!stopped) return -EBUSY;
    if (dma->transfer_bytes) (void)ahci_dma_complete(dma, NULL);
    __builtin_memset(dma->descriptors, 0, 4096);
    struct ahci_cmd_header *header = ahci_dma_header(dma);
    uint64_t table = dma->descriptors_dma + AHCI_DMA_TABLE_OFFSET;
    header->ctba = (uint32_t)table;
    header->ctbau = (uint32_t)(table >> 32);
    header->prdtl = 1;
    dma->quarantined = false;
    return 0;
}

/** @brief Stage bytes and fill actual AHCI slot-zero physical DMA descriptors.
 * @param dma Exclusively owned idle per-port backing.
 * @param bytes Transfer bytes, nonzero and within the coherent data buffer.
 * @param direction Read/write direction.
 * @param source Borrowed valid kernel bytes for write, NULL for read.
 * @param flags Command-specific CFL/ATAPI/W bits supplied by the command builder.
 * @return Zero or -EINVAL/-EBUSY; failure cannot overwrite a live descriptor.
 */
int ahci_dma_prepare(struct ahci_port_dma *dma, size_t bytes,
                     enum dma_data_direction direction, const void *source,
                     uint16_t flags)
{
    if (!dma) return -EINVAL;
    if (dma->quarantined || dma->transfer_bytes) return -EBUSY;
    if (!bytes || bytes > AHCI_DMA_DATA_BYTES ||
        (direction != DMA_FROM_DEVICE && direction != DMA_TO_DEVICE) ||
        (direction == DMA_TO_DEVICE) != (source != NULL)) return -EINVAL;
    if (source) __builtin_memcpy(dma->data, source, bytes);
    dma->transfer_bytes = bytes;
    dma->direction = direction;
    struct ahci_cmd_header *header = ahci_dma_header(dma);
    struct ahci_cmd_table *table = ahci_dma_table(dma);
    unsigned char *clear = (void *)table;
    for (size_t i = 0; i < sizeof(*table); ++i) clear[i] = 0;
    header->flags = flags;
    header->prdtl = 1;
    header->prdbc = 0;
    table->prdt[0].dba = (uint32_t)dma->data_dma;
    table->prdt[0].dbau = (uint32_t)(dma->data_dma >> 32);
    table->prdt[0].dbc = (uint32_t)(bytes - 1u);
    return 0;
}

int ahci_dma_complete(struct ahci_port_dma *dma, void *destination)
{
    if (!dma || !dma->transfer_bytes ||
        (destination && dma->direction != DMA_FROM_DEVICE)) return -EINVAL;
    dma_rmb();
    if (destination) __builtin_memcpy(destination, dma->data, dma->transfer_bytes);
    dma->transfer_bytes = 0;
    dma->direction = DMA_NONE;
    return 0;
}

/** @brief Release exact linked backing after external STOP proved hardware idle.
 * @param dma Driver-owned linked context, invalidated only on success.
 * @param stopped CR/FR clear and no future command admission; false retains all.
 * @return Zero, -EINVAL for unknown context, or -EBUSY. Caller serializes the list.
 */
int ahci_dma_destroy(struct ahci_port_dma *dma, bool stopped)
{
    if (!dma) return -EINVAL;
    if (!stopped) return -EBUSY;
    struct ahci_port_dma **link = &ports;
    while (*link && *link != dma) link = &(*link)->next;
    if (!*link) return -EINVAL;
    if (dma->transfer_bytes) (void)ahci_dma_complete(dma, NULL);
    *link = dma->next;
    dma_free_coherent(dma->dev, AHCI_DMA_DATA_BYTES, dma->data, dma->data_dma);
    dma_free_coherent(dma->dev, 4096, dma->descriptors, dma->descriptors_dma);
    kfree(dma);
    return 0;
}
