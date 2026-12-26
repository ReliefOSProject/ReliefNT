/* SPDX-License-Identifier: ISC AND BSD-3-Clause */
/* Paging ABI and DMA layout follow OpenBSD iwm's BSD-licensed implementation.
 * See LICENSE.iwm for copyright, redistribution and warranty notices.
 */
#include "transport_internal.h"

_Static_assert(IWL9000_PAGING_BLOCKS == IWM_NUM_OF_FW_PAGING_BLOCKS, "Paging address table");

/** @brief Free unpublished or stopped paging leases and clear their geometry.
 * @param t Exclusive transport with mastering disabled.
 */
static void paging_release(struct iwl9000_transport *t)
{
    for (unsigned i = 0; i < IWL9000_PAGING_BLOCKS; ++i) iwl9000_dma_release(t, &t->paging[i]);
    t->paging_bytes = t->paging_blocks = t->paging_last_pages = 0;
}

/** @copydoc iwl9000_paging_prepare */
int iwl9000_paging_prepare(struct iwl9000_transport *t, const struct iwl9000_firmware *firmware,
                           enum iwl9000_image_type image_type)
{
    if (t->dma_started) return -EBUSY;
    t->paging_for_boot = t->paging_published = false;
    const struct iwl9000_fw_image *image = &firmware->images[image_type];
    if (image->paging_index == UINT32_MAX) return 0;
    uint32_t index = image->paging_index;
    if (index >= image->count || image->count - index < 2 ||
        !image->sections[index].data || !image->sections[index].size ||
        image->sections[index].size > IWL9000_PAGE_SIZE ||
        !image->sections[index + 1].data || image->sections[index + 1].size != firmware->paging_size ||
        !firmware->paging_size || firmware->paging_size > IWM_MAX_PAGING_IMAGE_SIZE ||
        firmware->paging_size % IWL9000_PAGE_SIZE)
        return -EBADMSG;
    if (t->paging_bytes != firmware->paging_size) paging_release(t);
    uint32_t blocks = (firmware->paging_size + IWM_PAGING_BLOCK_SIZE - 1) / IWM_PAGING_BLOCK_SIZE;
    int rc = 0;
    for (uint32_t i = 0; i <= blocks; ++i) {
        if (!t->paging[i].data)
            rc = iwl9000_dma_allocate(t, &t->paging[i], i ? IWM_PAGING_BLOCK_SIZE : IWL9000_PAGE_SIZE);
        if (rc) {
            paging_release(t);
            return rc;
        }
        __builtin_memset(t->paging[i].data, 0, t->paging[i].size);
    }
    __builtin_memcpy(t->paging[0].data, image->sections[index].data, image->sections[index].size);
    uint32_t offset = 0;
    for (uint32_t i = 1; i <= blocks; ++i) {
        uint32_t size = firmware->paging_size - offset;
        if (size > IWM_PAGING_BLOCK_SIZE) size = IWM_PAGING_BLOCK_SIZE;
        __builtin_memcpy(t->paging[i].data, image->sections[index + 1].data + offset, size);
        offset += size;
    }
    t->paging_bytes = firmware->paging_size;
    t->paging_blocks = (uint8_t)blocks;
    t->paging_last_pages = (uint8_t)((firmware->paging_size - (blocks - 1) * IWM_PAGING_BLOCK_SIZE) /
                                    IWL9000_PAGE_SIZE);
    t->paging_for_boot = true;
    return 0;
}

/** @copydoc iwl9000_transport_start_paging */
int iwl9000_transport_start_paging(struct iwl9000_transport *t)
{
    if (!t || !t->ops) return -EINVAL;
    int rc = iwl9000_transport_error(t);
    if (rc) return rc;
    if (t->state != IWL9000_TRANSPORT_ALIVE || !t->commands_ready) return -ENETDOWN;
    if (!t->paging_for_boot) return 0;
    if (t->paging_published) return -EALREADY;
    struct iwm_fw_paging_cmd command = {
        .flags = IWM_PAGING_CMD_IS_SECURED | IWM_PAGING_CMD_IS_ENABLED | t->paging_last_pages,
        .block_size = IWM_BLOCK_2_EXP_SIZE, .block_num = t->paging_blocks,
    };
    for (unsigned i = 0; i <= t->paging_blocks; ++i)
        command.device_phy_addr[i] = (uint32_t)(t->paging[i].address >> IWM_PAGE_2_EXP_SIZE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    rc = iwl9000_transport_command(t, IWM_FW_PAGING_BLOCK_CMD, IWM_LONG_GROUP, 0,
                                   &command, sizeof(command), NULL, 0, NULL);
    if (rc) return iwl9000_transport_fail(t, rc);
    t->paging_published = true;
    return 0;
}
