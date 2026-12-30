/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _TTM_PLACEMENT_H_
#define _TTM_PLACEMENT_H_
#include <linux/types.h>
#define TTM_PL_SYSTEM 0
#define TTM_PL_TT 1
#define TTM_PL_VRAM 2
#define TTM_PL_PRIV 3
#define TTM_PL_FLAG_CONTIGUOUS (1U << 0)
#define TTM_PL_FLAG_TOPDOWN (1U << 1)
#define TTM_PL_FLAG_TEMPORARY (1U << 2)
#define TTM_PL_FLAG_DESIRED (1U << 3)
#define TTM_PL_FLAG_FALLBACK (1U << 4)

/** @brief Placement bounds are page indices, with zero lpfn meaning no upper bound. */
struct ttm_place {
    unsigned int fpfn, lpfn;
    u32 mem_type, flags;
};
struct ttm_placement {
    unsigned int num_placement;
    const struct ttm_place *placement;
};
#endif
