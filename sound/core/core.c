#include <linux/spinlock.h>
#include <stddef.h>
#include <sound/pcm.h>
#include <linux/export.h>
#include <linux/errno.h>
#include "audio.h"
#include "card.h"
#include <reliefnt/sched.h>
#include <reliefnt/wait.h>
#define CARD_MAX SNDRV_CARDS
#define STREAM_MAX 64U
#define SLOT_MASK 255U
struct card_entry {
    uint32_t id, live, closing, calls, streams;
    struct audio_card_identity identity;
    struct snd_card *card;
    struct module *code_owner;
    /* Registration/pending disconnect retains sound-core code independently
     * of hardware-driver ELF dependencies and external PCM/control files. */
    struct module *core_owner;
    uint64_t periods, frames;
    int error;
};
struct stream_entry {
    uint32_t id, card, device, live, detached, calls;
    enum audio_direction direction;
    struct snd_pcm_substream *substream;
    uint64_t pcm_frames;
    bool hw_configured;
    struct module *code_owner;
    uint64_t period_frames;
    int period_error;
    uint32_t period_seq, period_seen;
};
static struct card_entry cards[CARD_MAX];
static struct snd_card *reserved_cards[CARD_MAX];
static struct stream_entry streams[STREAM_MAX];
static uint32_t card_generation, stream_generation;
static audio_pcm_notify_fn audio_pcm_notifier;
static DEFINE_RAW_SPINLOCK(audio_lock);

struct snd_card *snd_card_ref(int index)
{
    if ((unsigned int)index >= CARD_MAX) return NULL;
    uint64_t flags;
    raw_spin_lock_irqsave(&audio_lock, flags);
    struct snd_card *card = reserved_cards[index];
    if (card && (!card->registered || card->shutdown || !get_device(&card->card_dev)))
        card = NULL;
    raw_spin_unlock_irqrestore(&audio_lock, flags);
    return card;
}
EXPORT_SYMBOL_GPL(snd_card_ref);

/** @brief Reserve the ALSA number while a driver constructs its PCM devices. */
int audio_card_reserve_number(struct snd_card *card, int index)
{
    if (index >= (int)CARD_MAX) return -EINVAL;
    uint32_t allowed = index < 0 ? (uint32_t)index : 1u << index;
    uint64_t flags;
    raw_spin_lock_irqsave(&audio_lock, flags);
    for (unsigned int i = 0; i < CARD_MAX; ++i) {
        if (!(allowed & (1u << i)) || cards[i].live || reserved_cards[i]) continue;
        reserved_cards[i] = card;
        card->number = (int)i;
        raw_spin_unlock_irqrestore(&audio_lock, flags);
        return 0;
    }
    raw_spin_unlock_irqrestore(&audio_lock, flags);
    return index < 0 ? -ENOSPC : -EBUSY;
}

void audio_card_release_number(struct snd_card *card)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&audio_lock, flags);
    if ((unsigned int)card->number < CARD_MAX && reserved_cards[card->number] == card)
        reserved_cards[card->number] = NULL;
    raw_spin_unlock_irqrestore(&audio_lock, flags);
}
static struct kernel_wait_queue audio_pcm_waiters = {
    .lock = __RAW_SPIN_LOCK_UNLOCKED(lock),
};
static uint32_t audio_pcm_epoch;
/** @brief Look up a generation-tagged card while registry lock is held.
 * @param id Opaque generation and slot token; borrowed, no ownership transfer.
 * @return Live or disconnecting entry, or NULL. IRQ safe, no sleep.
 */
static struct card_entry *find_card(uint32_t id)
{
    uint32_t slot = id & SLOT_MASK;
    return slot < CARD_MAX && cards[slot].id == id && cards[slot].live ? &cards[slot] : NULL;
}
/** @brief Look up an open stream under registry lock.
 * @param id Opaque generation and slot token.
 * @return Owned core entry, or NULL. IRQ safe, no sleep.
 */
static struct stream_entry *find_stream(uint32_t id)
{
    uint32_t slot = id & SLOT_MASK;
    return slot < STREAM_MAX && streams[slot].id == id && streams[slot].live ? &streams[slot] : NULL;
}
/** Publish a complete ALSA card and retain the sound core until its final disconnect. */
int audio_register_card_owned(struct snd_card *card, const struct audio_card_identity *identity,
                              uint32_t *out_id)
{
    if (!card || !identity || !out_id) return -EINVAL;
    if(!try_module_get(THIS_MODULE))return -ENODEV;
    uint64_t flags;
    raw_spin_lock_irqsave(&audio_lock, flags);
    for (uint32_t i = 0; i < CARD_MAX; ++i) {
        if (cards[i].live || reserved_cards[i] != card || (card && card->number != (int)i)) continue;
        /* Never wrap and reuse a generation token. */
        if (card_generation == 0xffffffu) break;
        cards[i] = (struct card_entry){0};
        cards[i].id = (++card_generation << 8) | i;
        cards[i].code_owner = card->module;
        cards[i].core_owner = THIS_MODULE;
        cards[i].live = 1;
        cards[i].identity = *identity;
        cards[i].card = card;
        cards[i].identity.id[15] = 0;
        cards[i].identity.name[79] = 0;
        *out_id = cards[i].id;
        raw_spin_unlock_irqrestore(&audio_lock, flags);
        return 0;
    }
    raw_spin_unlock_irqrestore(&audio_lock, flags);
    module_put(THIS_MODULE);
    return -28;
}

/** @brief Acquire an external module reference while the card registration is stable.
 * @param card Generation-tagged card id.
 * @param out Required owned reference result, NULL for builtin code.
 * @return Zero or -EINVAL/-ENODEV. IRQ-safe; no locks span callbacks or I/O.
 * The module-table lock never enters audio code, preserving lock order.
 */
int audio_card_module_get(uint32_t card,struct module **out)
{
    if(!out) return -EINVAL;
    *out=NULL;
    uint64_t flags; raw_spin_lock_irqsave(&audio_lock, flags);
    struct card_entry *entry=find_card(card);
    bool admitted=entry && !entry->closing && try_module_get(entry->code_owner);
    if(admitted) *out=entry->code_owner;
    raw_spin_unlock_irqrestore(&audio_lock,flags);
    return admitted ? 0 : -ENODEV;
}
/** @brief Release a callback/module execution pin under the registry lock.
 * @param c Borrowed pinned card.
 * @param s Optional pinned stream.
 * @return None. IRQ safe; never waits or calls a module.
 */
static void call_done(struct card_entry *c, struct stream_entry *s)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&audio_lock, flags);
    __atomic_sub_fetch(&c->calls, 1, __ATOMIC_RELEASE);
    if (s) __atomic_sub_fetch(&s->calls, 1, __ATOMIC_RELEASE);
    raw_spin_unlock_irqrestore(&audio_lock, flags);
}
/** @brief Wait for callback pins to drain without holding any registry lock.
 * @param calls Atomic count whose owner remains reserved until this returns.
 * @return None. Task context only; no execution lock; never called by a callback.
 */
static void synchronize_calls(uint32_t *calls)
{
    while (__atomic_load_n(calls, __ATOMIC_ACQUIRE)) __asm__ volatile("pause" ::: "memory");
}
/** @brief Open a core-owned stream lease and serialize its eventual disconnect.
 * @param card Generation token for card.
 * @param device PCM device index.
 * @param direction Valid playback/capture selector.
 * @param out_id Receives stream generation token.
 * @return 0 or negative errno. Task context without execution lock; callback may wait.
 */
int audio_stream_open_pcm(uint32_t card, struct snd_pcm_substream *substream, uint32_t *out_id)
{
    if (!substream || !out_id || (unsigned int)substream->stream > AUDIO_CAPTURE)
        return -EINVAL;
    uint32_t device = substream->pcm->device;
    enum audio_direction direction = substream->stream;
    uint64_t flags;
    raw_spin_lock_irqsave(&audio_lock, flags);
    struct card_entry *c = find_card(card);
    if (!c || c->closing) { raw_spin_unlock_irqrestore(&audio_lock, flags); return -19; }
    struct snd_pcm *pcm = device < 8 ? c->card->pcms[device] : NULL;
    struct snd_pcm_str *pstr = pcm ? &pcm->streams[direction] : NULL;
    if (!pstr || !pstr->ops || !pstr->substream_count || pstr->substream_opened) {
        int error = pstr && pstr->substream_opened ? -EBUSY : -ENODEV;
        raw_spin_unlock_irqrestore(&audio_lock, flags);
        return error;
    }
    struct stream_entry *s = NULL;
    for (uint32_t i = 0; i < STREAM_MAX; ++i) if (!streams[i].live) { s = &streams[i]; break; }
    if (!s || stream_generation == 0xffffffu) { raw_spin_unlock_irqrestore(&audio_lock, flags); return -28; }
    if(!try_module_get(c->code_owner)) { raw_spin_unlock_irqrestore(&audio_lock,flags); return -ENODEV; }
    *s = (struct stream_entry){.id = (++stream_generation << 8) | (uint32_t)(s - streams),
        .card = card, .device = device, .direction = direction, .live = 1, .calls = 1,.code_owner=c->code_owner};
    __atomic_add_fetch(&c->calls, 1, __ATOMIC_ACQUIRE); ++c->streams;
    pstr->substream = substream;
    pstr->substream_opened = 1;
    substream->pstr = pstr;
    substream->pcm = pstr->pcm;
    s->substream = substream;
    substream->ops = pstr->ops;
    substream->private_data = substream->pcm->private_data;
    substream->stream_id = s->id;
    raw_spin_unlock_irqrestore(&audio_lock, flags);
    int ret = substream->ops->open(substream);
    raw_spin_lock_irqsave(&audio_lock, flags);
    __atomic_sub_fetch(&c->calls, 1, __ATOMIC_RELEASE); __atomic_sub_fetch(&s->calls, 1, __ATOMIC_RELEASE);
    struct module *drop=NULL;
    if (ret) {
        if (pstr) {
            pstr->substream = NULL;
            pstr->substream_opened = 0;
            substream->pstr = NULL;
            substream->pcm = NULL;
            substream->ops = NULL;
            substream->private_data = NULL;
        }
        s->live = 0; --c->streams; drop=s->code_owner; s->code_owner=NULL;
    }
    else *out_id = s->id;
    raw_spin_unlock_irqrestore(&audio_lock, flags);
    module_put(drop);
    return ret;
}

/** @brief Query the basic PCM constraints through a pinned card callback. */
int audio_card_pcm_caps(uint32_t card, uint32_t device, enum audio_direction direction,
                        struct audio_caps *caps)
{
    if (!caps || (uint32_t)direction > AUDIO_CAPTURE) return -22;
    uint64_t flags;
    raw_spin_lock_irqsave(&audio_lock, flags);
    struct card_entry *c = find_card(card);
    if (!c || c->closing) { raw_spin_unlock_irqrestore(&audio_lock, flags); return -19; }
    __atomic_add_fetch(&c->calls, 1, __ATOMIC_ACQUIRE);
    raw_spin_unlock_irqrestore(&audio_lock, flags);
    int ret = snd_pcm_stream_caps(c->card, device, direction, caps);
    call_done(c, NULL);
    return ret;
}
/** @brief Pin an attached stream callback while registry lock is held.
 * @param id Core stream generation token.
 * @param out Receives associated pinned card.
 * @return Pinned stream or NULL. IRQ safe and nonblocking.
 */
static struct stream_entry *stream_call(uint32_t id, struct card_entry **out)
{
    struct stream_entry *s = find_stream(id);
    if (!s || s->detached || s->calls) return NULL;
    struct card_entry *c = find_card(s->card);
    if (!c || c->closing) return NULL;
    __atomic_add_fetch(&c->calls, 1, __ATOMIC_ACQUIRE); __atomic_add_fetch(&s->calls, 1, __ATOMIC_ACQUIRE); *out = c;
    return s;
}
/* A native substream borrows the OFD's runtime until close. All task
 * callbacks run outside the registry lock with the same disconnect pins
 * as legacy streams. Repeated STOP must be safe during final teardown. */
static int pcm_hw_free(struct stream_entry *s)
{
    struct snd_pcm_substream *ss = s->substream;
    if (!ss || !s->hw_configured) return 0;
    int ret = ss->ops->hw_free ? ss->ops->hw_free(ss) : 0;
    if (!ret) s->hw_configured = false;
    return ret;
}

int audio_stream_hw_params(uint32_t id, struct snd_pcm_hw_params *params)
{
    uint64_t flags;
    struct card_entry *c = NULL;
    raw_spin_lock_irqsave(&audio_lock, flags);
    struct stream_entry *s = stream_call(id, &c);
    raw_spin_unlock_irqrestore(&audio_lock, flags);
    if (!s) return -ENODEV;
    struct snd_pcm_substream *ss = s->substream;
    int ret = ss && ss->ops->hw_params ? ss->ops->hw_params(ss, params) : 0;
    if (ss && !ret) s->hw_configured = true;
    call_done(c, s);
    return ret;
}

int audio_stream_hw_free(uint32_t id)
{
    uint64_t flags;
    struct card_entry *c = NULL;
    raw_spin_lock_irqsave(&audio_lock, flags);
    struct stream_entry *s = stream_call(id, &c);
    raw_spin_unlock_irqrestore(&audio_lock, flags);
    if (!s) return -ENODEV;
    int ret = pcm_hw_free(s);
    call_done(c, s);
    return ret;
}

static int prepare_substream(struct stream_entry *s)
{
    if (!s->hw_configured) return -EBADFD;
    int ret = s->substream->ops->prepare(s->substream);
    if (!ret) s->pcm_frames = 0;
    return ret;
}

static int trigger_stream(struct stream_entry *s, enum audio_trigger trigger)
{
    static const int commands[] = {
        [AUDIO_START] = SNDRV_PCM_TRIGGER_START, [AUDIO_STOP] = SNDRV_PCM_TRIGGER_STOP,
        [AUDIO_PAUSE] = SNDRV_PCM_TRIGGER_PAUSE_PUSH, [AUDIO_UNPAUSE] = SNDRV_PCM_TRIGGER_PAUSE_RELEASE,
    };
    return s->substream->ops->trigger(s->substream, commands[trigger]);
}

static int shutdown_stream(struct stream_entry *s)
{
    int ret = trigger_stream(s, AUDIO_STOP);
    if (ret) return ret;
    struct snd_pcm_substream *ss = s->substream;
    if (ss->ops->sync_stop) ret = ss->ops->sync_stop(ss);
    if (!ret) ret = pcm_hw_free(s);
    if (!ret) ret = ss->ops->close(ss);
    if (!ret && ss->pstr) {
        uint64_t flags;
        raw_spin_lock_irqsave(&audio_lock, flags);
        ss->pstr->substream = NULL;
        ss->pstr->substream_opened = 0;
        ss->pstr = NULL;
        ss->pcm = NULL;
        ss->ops = NULL;
        ss->private_data = NULL;
        raw_spin_unlock_irqrestore(&audio_lock, flags);
    }
    return ret;
}

int audio_stream_prepare(uint32_t id)
{
    uint64_t flags;
    struct card_entry *c;
    raw_spin_lock_irqsave(&audio_lock, flags);
    struct stream_entry *s = stream_call(id, &c);
    raw_spin_unlock_irqrestore(&audio_lock, flags);
    if (!s) return -ENODEV;
    int ret = prepare_substream(s);
    call_done(c, s);
    return ret;
}

/** @brief Trigger an attached hardware stream using a module execution pin.
 * @param id Core stream token.
 * @param trigger START/STOP/PAUSE/UNPAUSE; STOP synchronously quiesces DMA.
 * @return Driver status or -EINVAL/-ENODEV. IRQ safe; callback cannot sleep.
 */
int audio_stream_trigger(uint32_t id, enum audio_trigger trigger)
{
    if ((uint32_t)trigger > AUDIO_UNPAUSE) return -22;
    uint64_t flags; struct card_entry *c = NULL;
    raw_spin_lock_irqsave(&audio_lock, flags);
    struct stream_entry *s = stream_call(id, &c);
    raw_spin_unlock_irqrestore(&audio_lock, flags);
    if (!s) return -19;
    int ret = trigger_stream(s, trigger);
    call_done(c, s);
    return ret;
}
/** @brief Read monotonic hardware position through a pinned callback.
 * @param id Core stream token.
 * @param frames Receives hardware frames.
 * @return Driver status or -ENODEV/-EINVAL. IRQ safe; never sleeps.
 */
int audio_stream_pointer(uint32_t id, uint64_t *frames)
{
    if (!frames) return -22;
    uint64_t flags; struct card_entry *c = NULL;
    raw_spin_lock_irqsave(&audio_lock, flags);
    struct stream_entry *s = stream_call(id, &c);
    raw_spin_unlock_irqrestore(&audio_lock, flags);
    if (!s) return -19;
    int ret = 0;
    struct snd_pcm_substream *ss = s->substream;
    {
        /* ALSA returns a frame offset within the ring. Extend it only after
         * the driver has ruled out an ambiguous, missed full revolution. */
        snd_pcm_uframes_t size = ss->runtime->buffer_size;
        snd_pcm_uframes_t pos = ss->ops->pointer(ss);
        if (pos == SNDRV_PCM_POS_XRUN || pos >= size) {
            ret = -EPIPE;
        } else {
            uint64_t previous = s->pcm_frames % size;
            s->pcm_frames += pos >= previous ? pos - previous : size - previous + pos;
        }
        *frames = s->pcm_frames;
    }
    call_done(c, s);
    return ret;
}
/** @brief Consume one coalesced period notification without calling module code. */
int audio_stream_period_poll(uint32_t id, uint64_t *frames, int *error)
{
    if (!frames || !error) return -22;
    uint64_t flags;
    raw_spin_lock_irqsave(&audio_lock, flags);
    struct stream_entry *s = find_stream(id);
    if (!s || s->detached) {
        raw_spin_unlock_irqrestore(&audio_lock, flags);
        return -19;
    }
    if (s->period_seq == s->period_seen) {
        raw_spin_unlock_irqrestore(&audio_lock, flags);
        return 0;
    }
    *frames = s->period_frames;
    *error = s->period_error;
    s->period_seen = s->period_seq;
    raw_spin_unlock_irqrestore(&audio_lock, flags);
    return 1;
}
/** @brief Close a stream lease after the last fd/VMA owner drops it.
 * @param id Core-owned stream token. Caller serializes last-reference close.
 * @return 0, EAGAIN for an active/preempted callback, queued disconnect errno
 * or STOP error; failure retains the lease and module for deferred retry. Task context
 * without execution lock; detached leases call no module.
 * DMA page release belongs to the PCM owner, after this returns.
 */
int audio_stream_close(uint32_t id)
{
    uint64_t flags;
    for (;;) {
        raw_spin_lock_irqsave(&audio_lock, flags);
        struct stream_entry *s = find_stream(id);
        if (!s) { raw_spin_unlock_irqrestore(&audio_lock, flags); return 0; }
        struct card_entry *c = find_card(s->card);
        if (s->detached || !c) {
            if (s->calls) { raw_spin_unlock_irqrestore(&audio_lock, flags); return -EAGAIN; }
            struct module *drop=s->code_owner; s->code_owner=NULL;
            s->live = 0; raw_spin_unlock_irqrestore(&audio_lock, flags);
            module_put(drop); return 0;
        }
        if (c->closing) {
            raw_spin_unlock_irqrestore(&audio_lock, flags); return -EAGAIN;
        }
        /* A same-CPU caller may have preempted an admitted callback. Final
         * PCM release queues retries while retaining its lease/code/DMA. */
        if(s->calls){raw_spin_unlock_irqrestore(&audio_lock,flags);return -EAGAIN;}
        __atomic_add_fetch(&c->calls, 1, __ATOMIC_ACQUIRE);
        s->detached = 1;
        __atomic_add_fetch(&s->calls, 1, __ATOMIC_ACQUIRE);
        raw_spin_unlock_irqrestore(&audio_lock, flags);
        int ret = shutdown_stream(s);
        if (ret) {
            raw_spin_lock_irqsave(&audio_lock, flags);
            s->detached=0;
            __atomic_sub_fetch(&s->calls,1,__ATOMIC_RELEASE);
            __atomic_sub_fetch(&c->calls,1,__ATOMIC_RELEASE);
            raw_spin_unlock_irqrestore(&audio_lock,flags);
            return ret;
        }
        raw_spin_lock_irqsave(&audio_lock, flags);
        --c->streams; __atomic_sub_fetch(&c->calls, 1, __ATOMIC_RELEASE);
        __atomic_sub_fetch(&s->calls, 1, __ATOMIC_RELEASE); s->live = 0;
        struct module *drop=s->code_owner; s->code_owner=NULL;
        raw_spin_unlock_irqrestore(&audio_lock, flags);
        module_put(drop);
        return 0;
    }
}
/** @brief Quiesce a card reserved as closing, preserving leases on STOP failure.
 * @param c Borrowed reserved entry whose module owner remains mapped.
 * @return 0 or STOP error. Task context; drains callbacks without registry lock.
 * Closing blocks new service/stream callbacks; detached stream objects stay live
 * for fd/VMA owners. A fatal request keeps admission closed on STOP failure;
 * ordinary unload failures reopen the card for recovery. Successful disconnect
 * drops the registration's independent sound-core pin after notifications;
 * failed STOP retains it. The caller keeps its admitted callback/dependency pin
 * until returning, and no module put runs under the card registry lock.
 */
static int disconnect_card(struct card_entry *c)
{
    uint64_t flags,frames[STREAM_MAX];uint32_t tokens[STREAM_MAX],count=0,id=c->id;
    synchronize_calls(&c->calls);
    for (uint32_t i=0;i<STREAM_MAX;++i) {
        raw_spin_lock_irqsave(&audio_lock, flags);
        struct stream_entry *s=&streams[i];
        bool stop=s->live && s->card==id && !s->detached;
        if(stop){s->detached=1;__atomic_add_fetch(&s->calls,1,__ATOMIC_ACQUIRE);}
        raw_spin_unlock_irqrestore(&audio_lock,flags);
        if(!stop)continue;
        int ret=shutdown_stream(s);
        raw_spin_lock_irqsave(&audio_lock, flags);
        __atomic_sub_fetch(&s->calls,1,__ATOMIC_RELEASE);
        if(ret){s->detached=0;c->closing=0;
            c->error=ret;raw_spin_unlock_irqrestore(&audio_lock,flags);return ret;}
        --c->streams;
        raw_spin_unlock_irqrestore(&audio_lock,flags);
    }
    raw_spin_lock_irqsave(&audio_lock, flags);
    c->live = 0;
    c->card = NULL;
    struct module *core_owner=c->core_owner;c->core_owner=NULL;
    ++audio_pcm_epoch;
    audio_pcm_notify_fn notify=audio_pcm_notifier;
    for(uint32_t i=0;i<STREAM_MAX;++i)
        if(streams[i].live && streams[i].card==id){
            tokens[count]=streams[i].id;frames[count++]=streams[i].period_frames;
        }
    raw_spin_unlock_irqrestore(&audio_lock,flags);
    if(notify)for(uint32_t i=0;i<count;++i)notify(tokens[i],frames[i],-ENODEV);
    (void)kernel_wait_queue_wake_all(&audio_pcm_waiters);
    module_put(core_owner);
    return 0;
}
/** @brief Disconnect a card before its module is finalized.
 * @param id Card generation token.
 * @param force Nonzero permits disconnect of open stream leases.
 * @return 0, -ENODEV, -EBUSY or STOP error (module must remain mapped).
 * Task context, never from callbacks/IRQ. Closing cancels service admission,
 * synchronizes callbacks and stops/closes hardware while preserving fd/VMA leases.
 */
int audio_unregister_card(uint32_t id,uint32_t force)
{
    uint64_t flags;raw_spin_lock_irqsave(&audio_lock, flags);
    struct card_entry *c=find_card(id);
    if(!c){raw_spin_unlock_irqrestore(&audio_lock,flags);return -19;}
    if(c->closing ||
        (!force && (c->streams || c->calls))){raw_spin_unlock_irqrestore(&audio_lock,flags);return -16;}
    c->closing=1;
    raw_spin_unlock_irqrestore(&audio_lock,flags);return disconnect_card(c);
}
/** @brief Install the permanent built-in PCM metadata notification hook.
 * @param notify Non-sleeping kernel-resident hook, or NULL before PCM use.
 * @return None. Task context; never a module callback. The hook runs after
 * releasing the registry lock and has permanent text/storage lifetime.
 */
void audio_pcm_set_notifier(audio_pcm_notify_fn notify)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&audio_lock, flags);
    audio_pcm_notifier = notify;
    raw_spin_unlock_irqrestore(&audio_lock,flags);
}
/** @brief Submit a bounded period notification; stale generations are ignored.
 * @param card Card token held by driver.
 * @param stream Driver hardware stream id (matched by later PCM subscriber).
 * @param frames Completed frame count.
 * @param error Negative stream error, or zero.
 * @return None. IRQ safe; only updates core counters, never calls module/userland.
 */
static void report_period(uint32_t stream, struct snd_pcm_substream *ss,
                          uint64_t frames, int error)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&audio_lock, flags);
    struct stream_entry *matched_stream = find_stream(stream);
    if (!matched_stream || matched_stream->detached || matched_stream->substream != ss) {
        raw_spin_unlock_irqrestore(&audio_lock, flags);
        return;
    }
    struct card_entry *c = find_card(matched_stream->card);
    if (!c || c->closing) {
        raw_spin_unlock_irqrestore(&audio_lock, flags);
        return;
    }
    if (matched_stream) {
        matched_stream->period_frames = frames;
        matched_stream->period_error = error;
        ++matched_stream->period_seq;
        ++audio_pcm_epoch;
        ++c->periods; c->frames += frames; c->error = error;
    }
    audio_pcm_notify_fn notify = audio_pcm_notifier;
    uint32_t token = matched_stream ? matched_stream->id : 0;
    uint32_t timer_card = matched_stream ? matched_stream->card : 0;
    uint32_t timer_device = matched_stream ? matched_stream->device : 0;
    enum audio_direction timer_direction = matched_stream
        ? matched_stream->direction : AUDIO_PLAYBACK;
    raw_spin_unlock_irqrestore(&audio_lock, flags);
    if (token && notify) notify(token,frames,error);
    if (token) audio_timer_period_elapsed(timer_card, timer_device,
                                          timer_direction, frames, error);
    if (token) (void)kernel_wait_queue_wake_all(&audio_pcm_waiters);
}
void snd_pcm_period_elapsed(struct snd_pcm_substream *ss)
{
    if (!ss || !ss->runtime || !ss->ops) return;
    uint32_t id = ss->stream_id;
    uint64_t frames = 0;
    int ret = audio_stream_pointer(id, &frames);
    if (ret != -ENODEV) report_period(id, ss, frames, ret);
}
EXPORT_SYMBOL(snd_pcm_period_elapsed);

/** @brief Snapshot the IRQ PCM notification epoch before probing a transfer.
 * @return Wrapping epoch; task/IRQ safe. No reference or ownership transfer.
 */
uint32_t audio_pcm_event_epoch(void)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&audio_lock, flags);
    uint32_t epoch = audio_pcm_epoch;
    raw_spin_unlock_irqrestore(&audio_lock, flags);
    return epoch;
}

/** @brief Register the current PCM caller and publish interruptible sleep.
 * @return None. Task context under execution ownership; the pinned OFD remains
 * held across retry. Recheck the event epoch after publishing sleep. A full
 * wait queue leaves the caller runnable for the scheduler retry fallback.
 */
void audio_pcm_wait_current(void)
{
    struct task_struct *task = sched_current_task();
    if (!task || !task->pid || task->state == TASK_EXITED) return;
    if (kernel_wait_queue_add(&audio_pcm_waiters, task) < 0) return;
    sched_signal_wait_current(0);
}

/** @brief Remove a completed or stale PCM wait on syscall entry.
 * @param task Borrowed task pinned by the execution transaction.
 * @return None. Task context; preserves scheduler state and OFD ownership.
 */
void audio_pcm_wait_remove(struct task_struct *task)
{
    kernel_wait_queue_remove(&audio_pcm_waiters, task);
}
/** @brief Copy the identity of a live card through a registry execution pin.
 * @param card Generation token.
 * @param identity Writable identity output.
 * @return Zero, -EINVAL, or -ENODEV. Task context.
 */
int audio_card_identity(uint32_t card, struct audio_card_identity *identity)
{
    if (!identity) return -22;
    uint64_t flags;
    raw_spin_lock_irqsave(&audio_lock, flags);
    struct card_entry *c = find_card(card);
    if (!c || c->closing) { raw_spin_unlock_irqrestore(&audio_lock, flags); return -19; }
    *identity = c->identity;
    raw_spin_unlock_irqrestore(&audio_lock, flags);
    return 0;
}

/** @brief Report one real PCM device using Linux INFO layout.
 * @param card Live generation token; registry ordinal is returned in INFO.
 * @param info In/out kernel-accessible storage with device/subdevice/stream selectors.
 * @return Zero, -ENXIO for absent device/subdevice/direction, or device errno.
 * Task context; module callbacks run pinned without the registry lock. No
 * reference ownership changes; subdevices_avail reflects active core leases.
 */
int audio_card_pcm_info(uint32_t card, struct snd_pcm_info *info)
{
    if (!info) return -EINVAL;
    uint32_t device = info->device;
    int direction = info->stream;
    if (device > 7u || info->subdevice || direction < 0 || direction > AUDIO_CAPTURE)
        return -ENXIO;
    struct audio_caps caps;
    int ret = audio_card_pcm_caps(card,device,(enum audio_direction)direction,&caps);
    if (ret) return ret == -ENODEV ? ret : -ENXIO;
    struct audio_card_identity identity;
    ret = audio_card_identity(card,&identity);
    if (ret) return ret;
    int ordinal = audio_card_index(card);
    if (ordinal < 0) return -ENODEV;
    __builtin_memset(info,0,sizeof(*info));
    info->device = device;
    info->stream = direction;
    info->card = ordinal;
    __builtin_memcpy(info->id,identity.id,sizeof(identity.id));
    __builtin_memcpy(info->name,identity.name,sizeof(info->name)-1u);
    __builtin_memcpy(info->subname,"subdevice #0",sizeof("subdevice #0"));
    info->dev_class = SNDRV_PCM_CLASS_GENERIC;
    info->dev_subclass = SNDRV_PCM_SUBCLASS_GENERIC_MIX;
    info->subdevices_count = info->subdevices_avail = 1;
    uint64_t flags;
    raw_spin_lock_irqsave(&audio_lock, flags);
    for (uint32_t i=0;i<STREAM_MAX;++i)
        if (streams[i].live && streams[i].card == card &&
            streams[i].device == device && streams[i].direction == (uint32_t)direction)
            info->subdevices_avail = 0;
    raw_spin_unlock_irqrestore(&audio_lock,flags);
    return 0;
}

/** @brief Read period count of a live generation for diagnostics.
 * @param card Generation token.
 * @return Count, or zero for stale/disconnected card. IRQ safe, no ownership.
 */
uint64_t audio_card_periods(uint32_t card)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&audio_lock, flags);
    struct card_entry *c = find_card(card); uint64_t result = c ? c->periods : 0;
    raw_spin_unlock_irqrestore(&audio_lock, flags); return result;
}
/** @brief Copy one live card for dynamic /dev/snd directory enumeration. */
int audio_card_snapshot(uint32_t index, uint32_t *out_id,
                        struct audio_card_identity *identity)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&audio_lock, flags);
    if (index < CARD_MAX && cards[index].live && !cards[index].closing) {
        if (out_id) *out_id = cards[index].id;
        if (identity) *identity = cards[index].identity;
        raw_spin_unlock_irqrestore(&audio_lock, flags);
        return 0;
    }
    raw_spin_unlock_irqrestore(&audio_lock, flags);
    return -2;
}
/** @copydoc audio_default_card */
int audio_default_card(uint32_t *out_id)
{
    uint64_t flags;
    int ret = -ENODEV;
    raw_spin_lock_irqsave(&audio_lock, flags);
    for (unsigned int i = 0; i < CARD_MAX; ++i) {
        if (!cards[i].live || cards[i].closing) continue;
        if (out_id) *out_id = cards[i].id;
        ret = 0;
        break;
    }
    raw_spin_unlock_irqrestore(&audio_lock, flags);
    return ret;
}

/** @brief Resolve a live generation token to its stable ALSA card number. */
int audio_card_index(uint32_t card)
{
    uint64_t flags;
    raw_spin_lock_irqsave(&audio_lock, flags);
    struct card_entry *c = find_card(card);
    int index = c && !c->closing ? (int)(c - cards) : -ENOENT;
    raw_spin_unlock_irqrestore(&audio_lock, flags);
    return index;
}
