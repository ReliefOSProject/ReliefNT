/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/container_of.h>
#include <linux/errno.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <reliefnt/sound_card.h>
#include <reliefos/driver.h>
#include "pcm_internal.h"

/* The legacy manager needs a generation token and a mixer/service contract.
 * Keep them private to the sound core instead of adding them to snd_card. */
struct card_backend {
    struct snd_card card;
    const struct reliefos_driver_kernel_api *api;
    struct audio_card_identity identity;
    struct audio_card_ops ops;
    uint32_t token;
};

static void copy_name(char *dst, size_t size, const char *src)
{
    size_t i = 0;
    while (src && i + 1 < size && src[i]) { dst[i] = src[i]; ++i; }
    dst[i] = 0;
}

void snd_card_set_id(struct snd_card *card, const char *id)
{
    if (card && !card->registered) copy_name(card->id, sizeof(card->id), id);
}
EXPORT_SYMBOL(snd_card_set_id);

/** @brief Reserve a stable card number and retain the parent through private_free. */
int snd_card_new(struct device *parent, int idx, const char *xid, struct module *module,
                 int extra_size, struct snd_card **card_ret)
{
    if (!card_ret || extra_size < 0) return -EINVAL;
    *card_ret = NULL;
    struct card_backend *backend = kzalloc(sizeof(*backend) + (size_t)extra_size, GFP_KERNEL);
    if (!backend) return -ENOMEM;
    struct snd_card *card = &backend->card;
    card->dev = get_device(parent);
    if (parent && !card->dev) { kfree(backend); return -ENODEV; }
    int ret = audio_card_reserve_number(card, idx);
    if (ret) {
        put_device(card->dev);
        kfree(backend);
        return ret;
    }
    card->module = module;
    if (extra_size) card->private_data = backend + 1;
    snd_card_set_id(card, xid);
    *card_ret = card;
    return 0;
}
EXPORT_SYMBOL(snd_card_new);

/** @brief Create one device with independently selectable playback and capture operations. */
int snd_pcm_new(struct snd_card *card, const char *id, int device, int playback_count,
                int capture_count, struct snd_pcm **rpcm)
{
    if (rpcm) *rpcm = NULL;
    if (!card || card->registered || card->shutdown || (unsigned int)device >= 8 ||
        playback_count < 0 || capture_count < 0 || (!playback_count && !capture_count))
        return -EINVAL;
    if (playback_count > 1 || capture_count > 1) return -EOPNOTSUPP;
    if (card->pcms[device]) return -EBUSY;
    struct snd_pcm *pcm = kzalloc(sizeof(*pcm), GFP_KERNEL);
    if (!pcm) return -ENOMEM;
    pcm->card = card;
    pcm->device = device;
    copy_name(pcm->id, sizeof(pcm->id), id);
    copy_name(pcm->name, sizeof(pcm->name), id);
    for (int i = 0; i < 2; ++i) {
        pcm->streams[i].stream = i;
        pcm->streams[i].pcm = pcm;
        pcm->streams[i].substream_count = i ? capture_count : playback_count;
    }
    card->pcms[device] = pcm;
    if (rpcm) *rpcm = pcm;
    return 0;
}
EXPORT_SYMBOL(snd_pcm_new);

void snd_pcm_set_ops(struct snd_pcm *pcm, int direction, const struct snd_pcm_ops *ops)
{
    if (pcm && !pcm->card->registered && (unsigned int)direction < 2 &&
        pcm->streams[direction].substream_count) pcm->streams[direction].ops = ops;
}
EXPORT_SYMBOL(snd_pcm_set_ops);

/** @brief Preserve native mixer, service and disconnect ownership during driver migration. */
int audio_card_bind_provider(struct snd_card *card, const struct reliefos_driver_kernel_api *api,
                             const struct audio_card_identity *identity, const struct audio_card_ops *ops)
{
    if (!card || card->registered || !api || !api->audio_register_card ||
        !api->audio_unregister_card || !identity || !ops || ops->size < sizeof(*ops))
        return -EINVAL;
    struct card_backend *backend = container_of(card, struct card_backend, card);
    backend->api = api;
    backend->identity = *identity;
    backend->ops = *ops;
    return 0;
}
EXPORT_SYMBOL(audio_card_bind_provider);

static uint32_t no_controls(void *opaque) { (void)opaque; return 0; }

/* Enumeration needs device presence before ->open() supplies runtime->hw.
 * The common PCM layer restricts these bounds after the driver's open. */
static int pcm_caps(void *opaque, uint32_t device, enum audio_direction dir, struct audio_caps *caps)
{
    struct snd_card *card = opaque;
    if (device >= 8 || !card->pcms[device] || (unsigned int)dir >= 2 ||
        !card->pcms[device]->streams[dir].substream_count) return -ENODEV;
    *caps = (struct audio_caps){
        .formats = AUDIO_FORMAT_S8 | AUDIO_FORMAT_U8 | AUDIO_FORMAT_S16_LE | AUDIO_FORMAT_S20_LE |
                   AUDIO_FORMAT_S24_LE | AUDIO_FORMAT_S32_LE,
        .rates = (AUDIO_RATE_192000 << 1) - 1, .channels_min = 1, .channels_max = 32,
        .period_bytes_min = 1, .period_bytes_max = AUDIO_PCM_BUFFER_BYTES,
        .buffer_bytes_max = AUDIO_PCM_BUFFER_BYTES,
    };
    return 0;
}

static int pcm_format_caps(void *opaque, uint32_t device, enum audio_direction direction,
                           struct audio_format_caps *caps)
{
    *caps = (struct audio_format_caps){0};
    for (int i = 0; i < 6; ++i) {
        caps->format_bits[i] = 1u << i;
        caps->subformats[i] = 1u << AUDIO_SUBFORMAT_STD;
    }
    return pcm_caps(opaque, device, direction, &caps->pcm);
}

/** @brief Publish a complete graph. Registration errors leave all objects driver-owned. */
int snd_card_register(struct snd_card *card)
{
    if (!card || card->shutdown) return -EINVAL;
    if (card->registered) return 0;
    struct card_backend *backend = container_of(card, struct card_backend, card);
    for (unsigned int i = 0; i < 8; ++i) {
        struct snd_pcm *pcm = card->pcms[i];
        if (!pcm) continue;
        for (unsigned int j = 0; j < 2; ++j) {
            if (!pcm->streams[j].substream_count) continue;
            const struct snd_pcm_ops *ops = pcm->streams[j].ops;
            if (!ops || !ops->open || !ops->close || !ops->prepare || !ops->trigger ||
                !ops->pointer) return -EINVAL;
        }
    }
    if (!card->id[0]) snd_card_set_id(card, card->shortname[0] ? card->shortname : card->driver);
    struct audio_card_identity *id = &backend->identity;
    copy_name(id->id, sizeof(id->id), card->id);
    copy_name(id->name, sizeof(id->name), card->longname[0] ? card->longname : card->shortname);
    if (!backend->api)
        backend->ops = (struct audio_card_ops){
            .version = AUDIO_CARD_OPS_VERSION, .size = sizeof(backend->ops),
            .pcm_caps = pcm_caps, .pcm_format_caps = pcm_format_caps, .control_count = no_controls,
        };
    backend->ops.card = card;
    int ret = backend->api ?
        backend->api->audio_register_card(id, &backend->ops, card->private_data, &backend->token) :
        audio_register_card_owned(id, &backend->ops, card, UINT32_MAX, &backend->token);
    if (!ret) card->registered = true;
    return ret;
}
EXPORT_SYMBOL(snd_card_register);

uint32_t audio_card_token(struct snd_card *card)
{
    return container_of(card, struct card_backend, card)->token;
}
EXPORT_SYMBOL(audio_card_token);

/** @brief A failed hardware STOP keeps the graph and its index for a later retry. */
int audio_card_stop(struct snd_card *card)
{
    if (!card) return 0;
    struct card_backend *backend = container_of(card, struct card_backend, card);
    if (card->registered) {
        int ret = backend->api ? backend->api->audio_unregister_card(backend->token, 1) :
                                 audio_unregister_card(backend->token, 1);
        if (ret && ret != -ENODEV) return ret;
        card->registered = false;
        backend->token = 0;
    }
    card->shutdown = 1;
    audio_card_release_number(card);
    return 0;
}
EXPORT_SYMBOL(audio_card_stop);

void snd_card_disconnect(struct snd_card *card) { (void)audio_card_stop(card); }
EXPORT_SYMBOL(snd_card_disconnect);
void snd_card_disconnect_sync(struct snd_card *card) { snd_card_disconnect(card); }
EXPORT_SYMBOL(snd_card_disconnect_sync);

void snd_card_free(struct snd_card *card)
{
    if (!card || audio_card_stop(card)) return;
    for (int i = 7; i >= 0; --i) {
        struct snd_pcm *pcm = card->pcms[i];
        if (!pcm) continue;
        if (pcm->private_free) pcm->private_free(pcm);
        kfree(pcm);
        card->pcms[i] = NULL;
    }
    if (card->private_free) card->private_free(card);
    put_device(card->dev);
    kfree(container_of(card, struct card_backend, card));
}
EXPORT_SYMBOL(snd_card_free);
