/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BLK_MQ_INTERNAL_H
#define BLK_MQ_INTERNAL_H
#include <linux/blk-mq.h>

int blk_mq_init_hctxs(struct request_queue *q, struct blk_mq_tag_set *set);
void blk_mq_exit_hctxs(struct request_queue *q);
int blk_rq_count_segments(struct request_queue *q, struct request *rq);
struct completion;
void blk_mq_wait_for_io(struct bio *bio, struct completion *done);
void blk_mq_submit_bio(struct bio *bio);
#endif
