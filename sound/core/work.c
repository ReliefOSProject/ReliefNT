/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/workqueue.h>
#include "audio.h"
#include <reliefnt/lock.h>
#include "sound.h"

static struct delayed_work snd_work;

/* A controller may have to stop DMA before the last stream can be freed.
 * Transfer ownership of the work item across the sleepable part of STOP. */
static void snd_pcm_work(struct work_struct *work)
{
    (void)work;
    struct kernel_execution_suspend_token token = {};
    bool outer = kernel_execution_is_outermost();
    if (outer && kernel_execution_suspend_irqrestore(&token)) return;
    audio_pcm_retry_releases(32);
    if (outer && kernel_execution_resume_irqsave(&token)) __builtin_trap();
    audio_pcm_finish_releases();
    if (audio_pcm_release_work_pending()) snd_pcm_schedule_release();
}

void snd_pcm_schedule_release(void)
{
    schedule_delayed_work(&snd_work, 1);
}

int snd_work_init(void)
{
    INIT_DELAYED_WORK(&snd_work, snd_pcm_work);
    return 0;
}

void snd_work_exit(void)
{
    cancel_delayed_work_sync(&snd_work);
}
