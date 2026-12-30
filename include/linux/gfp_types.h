/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_GFP_TYPES_H
#define RELIEFNT_LINUX_GFP_TYPES_H

#include <linux/types.h>
#define __GFP_DMA             (1u << 0)
#define __GFP_DMA32           (1u << 2)
#define __GFP_COMP            (1u << 18)
#define GFP_DMA               __GFP_DMA
#define GFP_DMA32             __GFP_DMA32
#define __GFP_HIGH            (1u << 5)
#define __GFP_IO              (1u << 6)
#define __GFP_FS              (1u << 7)
#define __GFP_ZERO            (1u << 8)
#define __GFP_DIRECT_RECLAIM  (1u << 10)
#define __GFP_KSWAPD_RECLAIM  (1u << 11)
#define __GFP_RECLAIM         (__GFP_DIRECT_RECLAIM | __GFP_KSWAPD_RECLAIM)
#define __GFP_ACCOUNT         (1u << 22)
#define GFP_NOIO              __GFP_RECLAIM
#define GFP_NOFS              (__GFP_RECLAIM | __GFP_IO)
#define GFP_KERNEL            (__GFP_RECLAIM | __GFP_IO | __GFP_FS)
#define GFP_KERNEL_ACCOUNT   (GFP_KERNEL | __GFP_ACCOUNT)
#define GFP_ATOMIC            (__GFP_HIGH | __GFP_KSWAPD_RECLAIM)
#define __GFP_NOWARN          (1u << 13)
#define GFP_NOWAIT            (__GFP_KSWAPD_RECLAIM | __GFP_NOWARN)
#endif
