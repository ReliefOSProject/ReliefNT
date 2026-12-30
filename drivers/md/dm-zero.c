/* SPDX-License-Identifier: Apache-2.0 */
#include "dm.h"

static int zero_ctr(struct dm_target *ti, unsigned int argc, char **argv)
{
    (void)argv;
    if (argc)
        return -EINVAL;
    ti->num_discard_bios = 1;
    return 0;
}

static int zero_map(struct dm_target *ti, struct bio *bio)
{
    (void)ti;
    switch (bio_op(bio)) {
    case REQ_OP_READ:
        zero_fill_bio(bio);
        break;
    case REQ_OP_WRITE:
    case REQ_OP_DISCARD:
        break;
    default:
        return DM_MAPIO_KILL;
    }
    bio_endio(bio);
    return DM_MAPIO_SUBMITTED;
}

struct target_type zero_target = {
    .name = "zero",
    .version = {1, 2, 0},
    .ctr = zero_ctr,
    .map = zero_map,
};
