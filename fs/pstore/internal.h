/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_PSTORE_INTERNAL_H
#define RELIEFNT_PSTORE_INTERNAL_H

#include <reliefnt/pstore.h>

enum ramoops_slot_state {
    RAMOOPS_EMPTY,
    RAMOOPS_PRESENT,
    RAMOOPS_BUSY,
};

struct ramoops_record {
    uint64_t seconds;
    uint32_t microseconds;
    uint32_t offset;
    uint32_t length;
    uint32_t state;
    bool compressed;
};

#define RAMOOPS_MAX_RECORDS 16u

extern struct ramoops_record ramoops_records[RAMOOPS_MAX_RECORDS];
extern uint32_t ramoops_count;

/** @brief Read a retained boot record, including through an open unlinked inode. */
void ramoops_read(uint32_t slot, uint32_t offset, void *bytes, uint32_t length);
/** @brief Invalidate the retained record on media and remove its directory name. */
int ramoops_erase(uint32_t slot);

#endif
