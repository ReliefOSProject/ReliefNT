#include "hda.h"
#include <sound/pcm_params.h>
#include <linux/compiler.h>
#include <linux/timer.h>
#include <linux/workqueue.h>
#include <linux/errno.h>
#include <linux/pci.h>
#include <linux/sprintf.h>
#include <sound/tlv.h>
#include <stddef.h>

#include <linux/module.h>
#define HDA_MAX_PCMS 8u
struct azx;
struct hda_endpoint {
    struct hda_route_group group;
    struct hda_route capture;
    struct hda_stream *lease;
    uint8_t is_capture;
};
struct hda_codec_card {
    struct snd_card *sound;
    struct hda_codec_card *next;
    struct azx *owner;
    struct hda_codec codec;
    struct hda_endpoint playback[HDA_MAX_PCMS], capture[HDA_MAX_PCMS];
    uint32_t playback_count, capture_count;
    struct hda_controls controls;
    uint8_t control_ids[5];
    uint8_t control_count, controls_ready, capture_source;
    atomic_t operation_busy;
    struct hda_endpoint *policy_speaker, *policy_headphone, *policy_selected;
};
struct azx {
    struct timer_list timer;
    struct delayed_work work;
    bool monitor_jacks;
    unsigned int num_cards;
    struct hda_codec_card *cards;
    struct pci_dev *pdev;
    struct hda_controller hw;
    struct hda_stream streams[HDA_STREAM_MAX];
};

static const struct pci_device_id hda_ids[] = {
    { PCI_DEVICE_CLASS(0x040300, 0xffff00) },
    { }
};
MODULE_DEVICE_TABLE(pci, hda_ids);

/** @brief Log one bounded discovery failure with stable BDF/codec identifiers.
 * @param stage Static operation name.
 * @param dev Borrowed PCI identity.
 * @param cad Codec address, zero for controller operations.
 * @param error Negative errno.
 * @return None. Task-only diagnostic without physical or virtual addresses.
 */
static void azx_error(const char *stage,struct pci_dev *dev,
                             uint8_t cad,int error)
{
    pr_err("[hda] %s bdf=%02x:%02x.%x cad=%x errno=%d\n", stage,
        (unsigned)dev->bus->number, PCI_SLOT(dev->devfn), PCI_FUNC(dev->devfn),
        (unsigned)cad, error);
}

/** @brief Resolve one logical device to its direction-specific codec endpoint.
 * @param card Borrowed live card.
 * @param device Logical PCM number.
 * @param direction Playback or capture.
 * @return Endpoint or NULL for unavailable direction/device. Read-only metadata.
 */
static struct hda_endpoint *hda_endpoint_for(struct hda_codec_card *card,
                                             uint32_t device,int direction)
{
    if(!card)return NULL;
    if(direction==SNDRV_PCM_STREAM_PLAYBACK)
        return device<card->playback_count?&card->playback[device]:NULL;
    if(direction==SNDRV_PCM_STREAM_CAPTURE){
        if(!device)device=card->capture_source;
        return device<card->capture_count?&card->capture[device]:NULL;
    }
    return NULL;
}

/** Intersect the capabilities of all converters driving this route. */
static int hda_pcm_hardware(struct hda_codec_card *card, unsigned int device, int stream,
                            struct snd_pcm_hardware *hw)
{
    struct hda_endpoint *ep = hda_endpoint_for(card, device, stream);
    if (!ep || !ep->group.total_channels) return -ENODEV;
    unsigned int gcap = card->owner->hw.gcap;
    unsigned int dedicated = stream == SNDRV_PCM_STREAM_PLAYBACK ? (gcap >> 12) & 15 :
                                                                    (gcap >> 8) & 15;
    if (!dedicated && !((gcap >> 3) & 31)) return -ENODEV;
    unsigned int pcm = UINT32_MAX, formats = UINT32_MAX;
    for (unsigned int i = 0; i < ep->group.member_count; ++i) {
        const struct hda_codec_node *node =
            &card->codec.nodes[ep->group.members[i].converter_nid];
        pcm &= node->pcm_rates;
        formats &= node->stream_formats;
    }
    if (!(formats & 1)) return -ENODEV;
    *hw = (struct snd_pcm_hardware){
        .info = SNDRV_PCM_INFO_MMAP | SNDRV_PCM_INFO_MMAP_VALID |
                SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_PAUSE,
        .channels_min = ep->group.total_channels, .channels_max = ep->group.total_channels,
        .period_bytes_min = 128, .period_bytes_max = 512 * 1024,
        .periods_min = 2, .periods_max = HDA_BDL_MAX,
        .buffer_bytes_max = 1024 * 1024,
    };
    if (pcm & (1U << 17)) hw->formats |= SNDRV_PCM_FMTBIT_S16_LE;
    if (pcm & (1U << 18)) hw->subformats |= SNDRV_PCM_SUBFMTBIT_MSBITS_20;
    if (pcm & (1U << 19)) hw->subformats |= SNDRV_PCM_SUBFMTBIT_MSBITS_24;
    if (pcm & (1U << 20)) hw->subformats |= SNDRV_PCM_SUBFMTBIT_MSBITS_MAX | SNDRV_PCM_SUBFMTBIT_STD;
    if (hw->subformats) hw->formats |= SNDRV_PCM_FMTBIT_S32_LE;
    if (pcm & (1U << 5)) hw->rates |= SNDRV_PCM_RATE_44100;
    if (pcm & (1U << 6)) hw->rates |= SNDRV_PCM_RATE_48000;
    hw->rate_min = hw->rates & SNDRV_PCM_RATE_44100 ? 44100 : 48000;
    hw->rate_max = hw->rates & SNDRV_PCM_RATE_48000 ? 48000 : 44100;
    return hw->formats && hw->rates ? 0 : -ENODEV;
}

/** @brief Own one card operation without waiting on another task's codec verbs.
 * @param card Borrowed card retained by the core callback reference.
 * @return True with ownership, false on contention or NULL.
 * @par Context Task callbacks; no spinlock or IRQ state change.
 */
static bool hda_card_enter(struct hda_codec_card *card)
{
    return card && atomic_cmpxchg(&card->operation_busy, 0, 1) == 0;
}

/** @brief Release the card transaction after its stream and route changes.
 * @param card Card whose operation gate the caller owns.
 * @return None; release publishes the completed metadata transaction.
 */
static void hda_card_leave(struct hda_codec_card *card)
{ atomic_set_release(&card->operation_busy, 0); }

/** @brief Locate the actual output amplifier on a resolved endpoint path.
 * @param card Borrowed codec metadata.
 * @param ep Resolved single-member analog endpoint.
 * @return Real amplifier NID or zero; bounded metadata lookup with no verbs.
 */
static uint8_t hda_card_output_amp(struct hda_codec_card *card,struct hda_endpoint *ep)
{
    if(!ep || ep->group.member_count!=1)return 0;
    struct hda_route *r=&ep->group.members[0];
    for(unsigned n=0;n<r->path_count && n<HDA_ROUTE_MAX_NODES;n++){
        uint8_t nid=r->path[n];
        if(card->codec.nodes[nid].present &&
           (card->codec.nodes[nid].widget_caps&HDA_WCAP_OUT_AMP))return nid;
    }
    return 0;
}

/** @brief Read or write both implemented output amplifier channels.
 * @param card Live card under its operation gate.
 * @param nid Actual output amplifier NID.
 * @param values Borrowed two-channel words, output for read and input for write.
 * @param write Select write/readback instead of read.
 * @return Zero or verb errno; caller owns rollback of any partial write.
 * @par Context Waitable task; a nonwaiting codec gate spans no spinlock.
 */
static int hda_card_amp(struct hda_codec_card *card,uint8_t nid,uint16_t values[2],bool write)
{
    if(!nid)return -ENODEV;
    struct hda_codec_node *node=&card->codec.nodes[nid];
    int ret=hda_codec_control_gate_enter(&card->codec);if(ret)return ret;
    for(unsigned n=0;n<((node->widget_caps&HDA_WCAP_STEREO)?2u:1u);n++){
        ret=write?hda_codec_control_write_amp(&card->codec,nid,false,0,n!=0,
                                              values[n],node->amp_output_caps):
                  hda_codec_control_read_amp(&card->codec,nid,false,0,n!=0,&values[n]);
        if(ret)break;
    }
    if(!write && !(node->widget_caps&HDA_WCAP_STEREO))values[1]=values[0];
    hda_codec_control_gate_leave(&card->codec);return ret;
}

/** @brief Detect converter ownership or a failed release that still needs retry.
 * @param group Borrowed route group.
 * @return True if any member retains stream binding metadata; no hardware access.
 */
static bool hda_card_group_bound(struct hda_route_group *group)
{
    if(!group)return false;
    for(unsigned n=0;n<group->member_count;n++)
        if(group->members[n].stream_bound || group->members[n].stream_bind_dirty)return true;
    return false;
}

/** @brief Bind actual converters then publish their complete stream ownership.
 * @param group Active route group borrowed from the card.
 * @param tag Existing SD tag or zero for release.
 * @param format Existing complete SD format, zero for release.
 * @return Zero after hardware verification, or errno with dirty leases retained.
 * @par Context Waitable task while card-owned SD RUN is clear.
 */
static int hda_card_group_bind(struct hda_route_group *group,uint8_t tag,uint16_t format)
{
    int ret=hda_route_group_stream_bind(group,tag,format);if(ret)return ret;
    for(unsigned n=0;n<group->member_count;n++){
        group->members[n].stream_bound=tag!=0;
        group->members[n].stream_tag=tag;group->members[n].stream_format=format;
    }
    return 0;
}

/** @brief Fail closed if rollback cannot prove the SD and codec topology safe.
 * @param card Live card under its operation gate.
 * @param stream Optional affected SD lease retained for later teardown.
 * @param error Negative failure recorded for diagnostics.
 * @return None; hide all cards on this BDF without freeing live DMA or metadata.
 * @par Context Waitable task outside core locks. STOP failure retains ownership.
 */
static void hda_card_policy_fault(struct hda_codec_card *card,struct hda_stream *stream,int error)
{
    if(stream){
        (void)hda_pcm_trigger(stream, SNDRV_PCM_TRIGGER_STOP);
    }
    card->controls.last_error=error;
    WRITE_ONCE(card->owner->hw.disconnect_requested, 1);
}

/** @brief Switch complete speaker/headphone groups while retaining the PCM lease.
 * @param opaque Borrowed live card under its operation and controls state gates.
 * @param enabled Requested auto-mute policy.
 * @param headphone_present Latest deduplicated hardware presence sample.
 * @return Zero after readback/resume, EBUSY for an independently leased headphone,
 * or original errno after rollback. Unprovable rollback disconnects the BDF.
 * @par Context Waitable task with IRQ enabled and no execution/core spinlock.
 * @par Ownership DMA, BDL, generation and SD tag remain owned by the original
 * speaker lease. RUN is cleared before any gain, route or converter mutation.
 */
static int hda_card_apply_policy(void *opaque,bool enabled,bool headphone_present)
{
    struct hda_codec_card *card=opaque;
    struct hda_endpoint *old=card->policy_selected;
    struct hda_endpoint *target=enabled && headphone_present?card->policy_headphone:card->policy_speaker;
    if(!old || !target)return -ENODEV;
    if(card->policy_headphone->lease)return -EBUSY;
    if(old==target)return 0;
    if(target->group.active || hda_card_group_bound(&target->group))return -EBUSY;
    if(old->group.rollback_failed || target->group.rollback_failed)return -EIO;
    struct hda_stream *s=card->policy_speaker->lease;
    if(s && s->group && s->group!=&old->group)return -EBUSY;
    uint8_t old_nid=hda_card_output_amp(card,old),new_nid=hda_card_output_amp(card,target);
    uint16_t gains[2],muted[2];
    int ret=hda_card_amp(card,old_nid,gains,false);if(ret)return ret;
    bool running=s && s->state==HDA_STREAM_RUNNING;
    bool old_active=old->group.active,old_bound=hda_card_group_bound(&old->group);
    bool old_disable_attempted=false;
    if(old_bound && !s)return -EBUSY;
    uint8_t tag=old_bound?old->group.members[0].stream_tag:0;
    uint16_t format=old_bound?old->group.members[0].stream_format:0;
    if(running){ret=hda_pcm_trigger(s, SNDRV_PCM_TRIGGER_PAUSE_PUSH);if(ret)return ret;}
    /* Mute during the silent topology window; restore user gain/mute on target.
     * A shared DAC is unmuted only after the old pin path has been disabled. */
    muted[0]=gains[0]|0x80u;muted[1]=gains[1]|0x80u;
    ret=hda_card_amp(card,old_nid,muted,true);if(ret)goto restore;
    if(old_bound){ret=hda_card_group_bind(&old->group,0,0);if(ret)goto restore;}
    if(old->group.active){
        old_disable_attempted=true;
        ret=hda_apply_route_group(&card->codec,&old->group,false);if(ret)goto restore;
    }
    ret=hda_apply_route_group(&card->codec,&target->group,true);if(ret)goto restore;
    ret=hda_card_amp(card,new_nid,gains,true);if(ret)goto restore;
    if(old_bound){ret=hda_card_group_bind(&target->group,tag,format);if(ret)goto restore;}
    if(s)s->group=&target->group;
    if(running){
        ret=hda_pcm_trigger(s, SNDRV_PCM_TRIGGER_PAUSE_RELEASE);
        if(ret){hda_card_policy_fault(card,s,ret);return ret;}
    }
    card->policy_selected=target;card->controls.playback_amp_nid=new_nid;
    card->controls.policy_mute=0;return 0;
restore:
    {
        int original=ret,rollback=0,next;
        if(hda_card_group_bound(&target->group)){
            next=hda_card_group_bind(&target->group,0,0);if(next)rollback=next;
        }
        if(!rollback && target->group.active){
            next=hda_apply_route_group(&card->codec,&target->group,false);if(next)rollback=next;
        }
        /* active after a failed restore means a retained, possibly partial
         * snapshot. Complete that restore before taking a fresh original path. */
        if(!rollback && old_disable_attempted && old->group.active){
            next=hda_apply_route_group(&card->codec,&old->group,false);if(next)rollback=next;
        }
        if(!rollback && old_active && !old->group.active){
            next=hda_apply_route_group(&card->codec,&old->group,true);if(next)rollback=next;
        }
        if(!rollback){next=hda_card_amp(card,old_nid,gains,true);if(next)rollback=next;}
        if(!rollback && old_bound){
            /* Failed releases may still retain a dirty tag; clear before rebind. */
            if(hda_card_group_bound(&old->group)){
                next=hda_card_group_bind(&old->group,0,0);if(next)rollback=next;
            }
            if(!rollback){next=hda_card_group_bind(&old->group,tag,format);if(next)rollback=next;}
        }
        if(s)s->group=&old->group;
        if(!rollback && running){next=hda_pcm_trigger(s, SNDRV_PCM_TRIGGER_PAUSE_RELEASE);if(next)rollback=next;}
        if(rollback){
            /* Keep whichever group still owns converters reachable by close;
             * all groups also remain card-owned for teardown retry. */
            if(s)s->group=target->group.active?&target->group:
                          old->group.active?&old->group:NULL;
            hda_card_policy_fault(card,s,rollback);
        }
        else card->controls.last_error=original;
        return original;
    }
}

/** Pick a free dedicated or bidirectional SD while the codec route is stable. */
static int hda_open_stream(struct hda_codec_card *card, struct snd_pcm_substream *ss)
{
    int direction = ss->stream;
    struct hda_endpoint *ep = hda_endpoint_for(card, ss->pcm->device, direction);
    int ret = hda_pcm_hardware(card, ss->pcm->device, direction, &ss->runtime->hw);
    if (ret) return ret;
    if (ep->lease) return -EBUSY;
    if(ep==card->policy_headphone && card->controls.auto_mute)return -EBUSY;
    struct hda_controller *c=&card->owner->hw;
    uint32_t inputs=(c->gcap>>8)&15u,outputs=(c->gcap>>12)&15u;
    for(uint32_t i=0;i<c->stream_count;i++){
        bool usable=direction==SNDRV_PCM_STREAM_CAPTURE?i<inputs:i>=inputs && i<inputs+outputs;
        usable|=i>=inputs+outputs;
        if(!usable || c->streams[i].state!=HDA_STREAM_FREE)continue;
        ret = hda_pcm_open(c, i, ss);
        if (ret) return ret;
        ep->lease = &c->streams[i];
        return 0;
    }
    return -EBUSY;
}

/** @brief Find an endpoint only when its hardware lease belongs to this card.
 * @param card Live card metadata.
 * @param stream Borrowed stream descriptor.
 * @return Matching endpoint or NULL. No lock or ownership transfer.
 */
static struct hda_endpoint *hda_endpoint_lease(struct hda_codec_card *card,
                                               struct hda_stream *stream)
{
    if (!card || !stream || !stream->substream) return NULL;
    for(uint32_t dir=0;dir<2;dir++){
        struct hda_endpoint *eps=dir?card->capture:card->playback;
        uint32_t count=dir?card->capture_count:card->playback_count;
        for(uint32_t n=0;n<count;n++)
            if (eps[n].lease == stream) return &eps[n];
    }
    return NULL;
}

/** Bind the selected converter group while its hardware stream is stopped. */
static int hda_prepare_stream(struct hda_codec_card *card, struct hda_stream *stream)
{
    struct hda_endpoint *ep = hda_endpoint_lease(card, stream);
    if (!ep) return -EINVAL;
    if (stream->state != HDA_STREAM_OPEN && stream->state != HDA_STREAM_STOPPED) return -EBUSY;
    int ret;
    struct hda_route_group *group=ep==card->policy_speaker?&card->policy_selected->group:&ep->group;
    if(ep->lease->group && hda_card_group_bound(ep->lease->group)){
        ret=hda_card_group_bind(ep->lease->group,0,0);if(ret)return ret;
    }
    if(hda_card_group_bound(group)){ret=hda_card_group_bind(group,0,0);if(ret)return ret;}
    uint8_t nid=0;
    /* The published mixer also exists on codecs without auto-mute. Only
     * restore its amplifier when that real NID belongs to this output group. */
    if(!ep->is_capture && card->controls_ready && card->controls.playback_amp_nid){
        for(unsigned m=0;m<group->member_count;m++){
            struct hda_route *route=&group->members[m];
            for(unsigned n=0;n<route->path_count && n<HDA_ROUTE_MAX_NODES;n++)
                if(route->path[n]==card->controls.playback_amp_nid)
                    nid=card->controls.playback_amp_nid;
        }
    }
    uint16_t original_gain[2]={0,0};
    if(nid){ret=hda_card_amp(card,nid,original_gain,false);if(ret)return ret;}
    bool activated=!group->active;
    if(activated){
        ret=ep->is_capture?hda_apply_route(&card->codec,&ep->capture,true):
                           hda_apply_route_group(&card->codec,group,true);
        if(ep->is_capture)group->active=ep->capture.active;
        if(ret){azx_error("route apply failed",card->owner->pdev,card->codec.cad,ret);return ret;}
    }
    ep->lease->group=group;
    ret=hda_pcm_prepare(stream);
    if(ret){azx_error("SD prepare failed",card->owner->pdev,card->codec.cad,ret);return ret;}
    /* Converter format binding may recreate the codec's output voice. Restore
     * the user's gain/mute after that operation, while RUN is still clear. */
    if(nid){
        uint16_t gain[2]={card->controls.playback_gain[0],card->controls.playback_gain[1]};
        if(card->controls.playback_mute){gain[0]|=0x80u;gain[1]|=0x80u;}
        ret=hda_card_amp(card,nid,gain,true);
        if(ret){
            int rollback=hda_pcm_trigger(stream, SNDRV_PCM_TRIGGER_STOP);
            if(!rollback)rollback=hda_card_amp(card,nid,original_gain,true);
            if(rollback)hda_card_policy_fault(card,ep->lease,rollback);
            return ret;
        }
    }
    return 0;
}

static int hda_ctl_info(struct snd_kcontrol *kctl, struct snd_ctl_elem_info *info)
{
    struct hda_codec_card *card = snd_kcontrol_chip(kctl);
    if (kctl->private_value != HDA_CONTROL_CAPTURE_SOURCE)
        return hda_controls_info(&card->controls, kctl->private_value, info);
    unsigned int item = info->value.enumerated.item;
    if (item >= card->capture_count) item = card->capture_count - 1;
    unsigned int pin = card->capture[item].capture.pin_nid;
    unsigned int kind = (card->codec.nodes[pin].pin_default >> 20) & 15;
    info->type = SNDRV_CTL_ELEM_TYPE_ENUMERATED;
    info->count = 1;
    info->value.enumerated.items = card->capture_count;
    info->value.enumerated.item = item;
    snprintf(info->value.enumerated.name, sizeof(info->value.enumerated.name),
             "%s Pin %02x", kind == 10 ? "Mic" : "Line", pin);
    return 0;
}

static int hda_ctl_get(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *value)
{
    struct hda_codec_card *card = snd_kcontrol_chip(kctl);
    unsigned int id = kctl->private_value;
    if (!hda_card_enter(card)) return -EBUSY;
    int ret = 0;
    if (id == HDA_CONTROL_CAPTURE_SOURCE)
        value->value.enumerated.item[0] = card->capture_source;
    else {
        ret = hda_controls_read(&card->controls, id, value);
        if (!ret && id == HDA_CONTROL_PLAYBACK_MUTE)
            value->value.integer.value[0] = !value->value.integer.value[0];
    }
    hda_card_leave(card);
    return ret;
}

static int hda_ctl_put(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *value)
{
    struct hda_codec_card *card = snd_kcontrol_chip(kctl);
    unsigned int id = kctl->private_value;
    if (!hda_card_enter(card)) return -EBUSY;
    int ret = 0;
    if (id == HDA_CONTROL_CAPTURE_SOURCE) {
        unsigned int item = value->value.enumerated.item[0];
        if (item >= card->capture_count) ret = -EINVAL;
        else if (item != card->capture_source) {
            for (unsigned int i = 0; i < card->capture_count; ++i)
                if (card->capture[i].lease) ret = -EBUSY;
            if (!ret) {
                card->capture_source = item;
                ret = 1;
            }
        }
    } else if (id == HDA_CONTROL_PLAYBACK_MUTE) {
        long enabled = value->value.integer.value[0];
        if (enabled != 0 && enabled != 1) ret = -EINVAL;
        else {
            value->value.integer.value[0] = !enabled;
            ret = hda_controls_write(&card->controls, id, value);
            value->value.integer.value[0] = enabled;
        }
    } else ret = hda_controls_write(&card->controls, id, value);
    hda_card_leave(card);
    return ret;
}

/** Register controls only for amplifier, pin and route capabilities found at probe. */
static int hda_build_controls(struct hda_codec_card *card)
{
    static const char *const names[] = {
        [HDA_CONTROL_PLAYBACK_VOLUME] = "Master Playback Volume",
        [HDA_CONTROL_PLAYBACK_MUTE] = "Master Playback Switch",
        [HDA_CONTROL_CAPTURE_SOURCE] = "Capture Source",
        [HDA_CONTROL_HEADPHONE_JACK] = "Headphone Jack",
        [HDA_CONTROL_AUTO_MUTE] = "Auto-Mute Mode",
    };
    struct hda_controls *controls = &card->controls;
    controls->card = card->sound;
    for (unsigned int i = 0; i < card->control_count; ++i) {
        unsigned int id = card->control_ids[i];
        struct snd_kcontrol_new desc = {
            .iface = SNDRV_CTL_ELEM_IFACE_MIXER, .name = names[id],
            .access = SNDRV_CTL_ELEM_ACCESS_READWRITE,
            .info = hda_ctl_info, .get = hda_ctl_get, .put = hda_ctl_put,
            .private_value = id,
        };
        if (id == HDA_CONTROL_PLAYBACK_VOLUME) {
            unsigned int caps = card->codec.nodes[controls->playback_amp_nid].amp_output_caps;
            controls->volume_tlv[0] = SNDRV_CTL_TLVT_DB_SCALE;
            controls->volume_tlv[1] = 2 * sizeof(unsigned int);
            controls->volume_tlv[2] = hda_amp_db(caps, 0);
            controls->volume_tlv[3] = hda_amp_db(caps, 1) - hda_amp_db(caps, 0);
            desc.tlv.p = controls->volume_tlv;
            desc.access |= SNDRV_CTL_ELEM_ACCESS_TLV_READ;
        } else if (id == HDA_CONTROL_HEADPHONE_JACK) {
            desc.iface = SNDRV_CTL_ELEM_IFACE_CARD;
            desc.access = SNDRV_CTL_ELEM_ACCESS_READ | SNDRV_CTL_ELEM_ACCESS_VOLATILE;
            desc.put = NULL;
        } else if (id == HDA_CONTROL_CAPTURE_SOURCE && card->capture_count < 2) {
            desc.access = SNDRV_CTL_ELEM_ACCESS_READ;
            desc.put = NULL;
        }
        struct snd_kcontrol *kctl = snd_ctl_new1(&desc, card);
        int ret = snd_ctl_add(card->sound, kctl);
        if (ret) return ret;
        controls->kctls[id] = kctl;
    }
    return 0;
}

/* The codec endpoint owns the SD and tag. The PCM runtime keeps its lease
 * across HW_FREE, and close only consumes it after converter unbind succeeds. */
static int hda_snd_open(struct snd_pcm_substream *ss)
{
    struct hda_codec_card *card = snd_pcm_substream_chip(ss);
    int ret = snd_pcm_hw_constraint_step(ss->runtime, 0, SNDRV_PCM_HW_PARAM_PERIOD_BYTES, 128);
    if (ret < 0) return ret;
    ret = snd_pcm_hw_constraint_step(ss->runtime, 0, SNDRV_PCM_HW_PARAM_BUFFER_BYTES, 128);
    if (ret < 0) return ret;
    if (!hda_card_enter(card)) return -EBUSY;
    ret = hda_open_stream(card, ss);
    hda_card_leave(card);
    return ret;
}

static int hda_snd_close(struct snd_pcm_substream *ss)
{
    struct hda_codec_card *card = snd_pcm_substream_chip(ss);
    struct hda_stream *stream = ss->runtime->private_data;
    if (!hda_card_enter(card)) return -EBUSY;
    struct hda_endpoint *ep = hda_endpoint_lease(card, stream);
    int ret = ep && stream->substream == ss ? hda_pcm_close(stream) : -ENODEV;
    if (!ret) {
        ep->lease = NULL;
        ss->runtime->private_data = NULL;
    }
    hda_card_leave(card);
    return ret;
}

static int hda_snd_trigger(struct snd_pcm_substream *ss, int command)
{
    struct hda_codec_card *card = snd_pcm_substream_chip(ss);
    struct hda_stream *stream = ss->runtime->private_data;
    if (!stream || stream->substream != ss) return -ENODEV;
    if (!hda_card_enter(card)) return -EBUSY;
    int ret = hda_pcm_trigger(stream, command);
    hda_card_leave(card);
    return ret;
}

static int hda_snd_hw_params(struct snd_pcm_substream *ss, struct snd_pcm_hw_params *params)
{
    struct hda_stream *sd = ss->runtime->private_data;
    if (!sd || !ss->runtime->dma_area || !ss->runtime->dma_addr) return -EINVAL;
    if (params_format(params) != SNDRV_PCM_FORMAT_S16_LE &&
        params_format(params) != SNDRV_PCM_FORMAT_S32_LE) return -EINVAL;
    if (params_periods(params) < 2 || params_periods(params) > HDA_BDL_MAX ||
        !params_period_bytes(params) || (params_period_bytes(params) & 127) ||
        params_buffer_bytes(params) != ss->runtime->dma_bytes ||
        (ss->runtime->dma_addr & 127)) return -EINVAL;
    uint64_t last = ss->runtime->dma_addr + ss->runtime->dma_bytes - 1;
    if (last < ss->runtime->dma_addr || (!(sd->controller->gcap & 1) && last > UINT32_MAX))
        return -ERANGE;
    if (sd->state == HDA_STREAM_PREPARED) return hda_snd_trigger(ss, SNDRV_PCM_TRIGGER_STOP);
    return 0;
}

static int hda_snd_hw_free(struct snd_pcm_substream *ss)
{
    struct hda_stream *sd = ss->runtime->private_data;
    if (!sd) return -ENODEV;
    if (sd->state != HDA_STREAM_OPEN && sd->state != HDA_STREAM_STOPPED) return -EBUSY;
    return 0;
}

static int hda_snd_prepare(struct snd_pcm_substream *ss)
{
    struct hda_codec_card *card = snd_pcm_substream_chip(ss);
    struct hda_stream *stream = ss->runtime->private_data;
    if (!stream || stream->substream != ss) return -ENODEV;
    if (!hda_card_enter(card)) return -EBUSY;
    int ret = hda_prepare_stream(card, stream);
    hda_card_leave(card);
    return ret;
}

static snd_pcm_uframes_t hda_snd_pointer(struct snd_pcm_substream *ss)
{
    struct hda_stream *stream = ss->runtime->private_data;
    uint64_t frames;
    if (!stream || stream->substream != ss || !ss->runtime->buffer_size ||
        hda_pcm_pointer(stream, &frames)) return SNDRV_PCM_POS_XRUN;
    return frames % ss->runtime->buffer_size;
}

static const struct snd_pcm_ops hda_pcm_ops = {
    .open = hda_snd_open, .close = hda_snd_close, .hw_params = hda_snd_hw_params,
    .hw_free = hda_snd_hw_free, .prepare = hda_snd_prepare,
    .trigger = hda_snd_trigger, .pointer = hda_snd_pointer,
};

/* Poll the shared controller once per tick. Jack verbs and the disconnect
 * path can sleep, so neither is issued from the IRQ or timer callback. */
static void hda_work(struct work_struct *work)
{
    struct azx *owner = container_of(to_delayed_work(work), struct azx, work);
    bool failed = READ_ONCE(owner->hw.disconnect_requested);
    bool pending = false;
    for (struct hda_codec_card *card = owner->cards; card; card = card->next) {
        if (!card->sound || card->sound->shutdown) continue;
        if (failed) {
            snd_card_disconnect(card->sound);
            if (!card->sound->shutdown) pending = true;
            continue;
        }
        if (!card->controls_ready || !card->controls.headphone_pin || !hda_card_enter(card))
            continue;
        hda_controls_task_service(&card->controls, 32);
        hda_card_leave(card);
    }
    if (failed && !pending) timer_shutdown_sync(&owner->timer);
}

static void hda_tick(struct timer_list *timer)
{
    struct azx *owner = container_of(timer, struct azx, timer);
    if (!READ_ONCE(owner->hw.disconnect_requested))
        hda_controller_service_budget(&owner->hw, 32);
    if (owner->monitor_jacks || READ_ONCE(owner->hw.disconnect_requested))
        schedule_delayed_work(&owner->work, 1);
    mod_timer(timer, jiffies + 1);
}

/** @brief Discover all distinct analog associations and capture pin paths.
 * @param card Probed codec metadata, retained even after partial failure.
 * @return 0 if any endpoint is usable, or errno. Task init; exact group allocations owned here.
 */
static int hda_card_routes(struct hda_codec_card *card)
{
    uint16_t seen=0;
    for(unsigned pin=1;pin<HDA_CODEC_MAX_NIDS;pin++){
        struct hda_codec_node *node=&card->codec.nodes[pin];
        if(!node->present || node->type!=HDA_WIDGET_PIN || (node->widget_caps&HDA_WCAP_DIGITAL) ||
            ((node->pin_default>>30)&3u)==1u)continue;
        unsigned association=(node->pin_default>>4)&15u;
        if((node->pin_caps&HDA_PINCAP_OUTPUT) && association &&
            (association==15 || !(seen&(1u<<association))) && card->playback_count<HDA_MAX_PCMS){
            struct hda_endpoint *ep=&card->playback[card->playback_count];
            int ret=hda_find_route_group(&card->codec,(uint8_t)pin,&ep->group);
            if(!ret){card->playback_count++;seen|=(uint16_t)(1u<<association);}
            else if(ret==-ENOMEM)return ret;
        }
        if((node->pin_caps&HDA_PINCAP_INPUT) && card->capture_count<HDA_MAX_PCMS){
            struct hda_endpoint *ep=&card->capture[card->capture_count];
            int ret=hda_find_route(&card->codec,(uint8_t)pin,HDA_ROUTE_CAPTURE,&ep->capture);
            if(ret){if(ret==-ENOMEM)return ret;continue;}
            uint8_t channels=16;
            for(unsigned n=0;n<ep->capture.path_count;n++){
                uint32_t wc=card->codec.nodes[ep->capture.path[n]].widget_caps;
                uint8_t capacity=(uint8_t)((((wc>>13)&7u)<<1)|(wc&1u))+1u;
                if(capacity<channels)channels=capacity;
            }
            ep->is_capture=1;ep->capture.channel_count=channels;
            ep->group.codec=&card->codec;ep->group.members=&ep->capture;
            ep->group.member_count=1;ep->group.total_channels=channels;
            card->capture_count++;
        }
    }
    return card->playback_count || card->capture_count?0:-ENODEV;
}

/** @brief Freeze the real gain/mute, capture and headphone registration indices.
 * @param card Live probed codec with resolved groups, not yet published.
 * @return None. Unavailable hardware controls are omitted from the frozen set.
 * @par Context Task init; amplifier readback/unsolicited setup may wait.
 * @par Ownership and locks/IRQ Routes remain card-owned. Auto-mute is exposed
 * only for compatible single-member stereo groups with real mute amplifiers.
 */
static void hda_card_init_controls(struct hda_codec_card *card)
{
    struct hda_route *speaker=NULL,*headphone=NULL;
    struct hda_endpoint *speaker_ep=NULL,*headphone_ep=NULL;
    for(unsigned ep=0;ep<card->playback_count;ep++){
        struct hda_route_group *group=&card->playback[ep].group;
        for(unsigned n=0;n<group->member_count;n++){
            struct hda_route *route=&group->members[n];
            struct hda_codec_node *pin=&card->codec.nodes[route->pin_nid];
            unsigned kind=(pin->pin_default>>20)&15u;
            if(!speaker && (kind==0u || kind==1u)){speaker=route;speaker_ep=&card->playback[ep];}
            if(!headphone && kind==2u && (pin->pin_caps&HDA_PINCAP_PRESENCE)){
                headphone=route;headphone_ep=&card->playback[ep];
            }
        }
    }
    if(!speaker && card->playback_count)speaker=&card->playback[0].group.members[0];
    if(speaker && !hda_controls_init(&card->controls,&card->codec,speaker,headphone,
                                    speaker->pin_nid,headphone?headphone->pin_nid:0,
                                    NULL,0,false)){
        card->controls_ready=1;
        struct snd_ctl_elem_info info = {};
        if(!hda_controls_info(&card->controls,HDA_CONTROL_PLAYBACK_VOLUME,&info))
            card->control_ids[card->control_count++]=HDA_CONTROL_PLAYBACK_VOLUME;
        if(!hda_controls_info(&card->controls,HDA_CONTROL_PLAYBACK_MUTE,&info))
            card->control_ids[card->control_count++]=HDA_CONTROL_PLAYBACK_MUTE;
    }
    if(card->capture_count)card->control_ids[card->control_count++]=HDA_CONTROL_CAPTURE_SOURCE;
    if(card->controls_ready && card->controls.headphone_pin)
        card->control_ids[card->control_count++]=HDA_CONTROL_HEADPHONE_JACK;
    if(card->controls_ready && speaker_ep && headphone_ep && speaker_ep!=headphone_ep &&
       speaker_ep->group.member_count==1 && headphone_ep->group.member_count==1 &&
       speaker_ep->group.total_channels==2 && headphone_ep->group.total_channels==2){
        uint8_t a=hda_card_output_amp(card,speaker_ep),b=hda_card_output_amp(card,headphone_ep);
        struct hda_codec_node *ac=&card->codec.nodes[speaker->converter_nid];
        struct hda_codec_node *bc=&card->codec.nodes[headphone->converter_nid];
        if(a && b && (card->codec.nodes[a].amp_output_caps&(1u<<31)) &&
           card->codec.nodes[a].amp_output_caps==card->codec.nodes[b].amp_output_caps &&
           !((card->codec.nodes[a].widget_caps^card->codec.nodes[b].widget_caps)&HDA_WCAP_STEREO) &&
           ac->pcm_rates==bc->pcm_rates && ac->stream_formats==bc->stream_formats){
            card->policy_speaker=card->policy_selected=speaker_ep;
            card->policy_headphone=headphone_ep;
            card->controls.apply_policy=hda_card_apply_policy;card->controls.policy_opaque=card;
            card->control_ids[card->control_count++]=HDA_CONTROL_AUTO_MUTE;
        }
    }
}

/** @brief Register separate PCM directions for each usable codec endpoint. */
static int hda_register_card(struct hda_codec_card *card)
{
    struct pci_dev *dev = card->owner->pdev;
    char id[16];
    snprintf(id, sizeof(id), "HDA%02x%02x%x%x", dev->bus->number, PCI_SLOT(dev->devfn),
             PCI_FUNC(dev->devfn), card->codec.cad);
    int ret = snd_card_new(&dev->dev, -1, id, THIS_MODULE, 0, &card->sound);
    if (ret) return ret;
    struct snd_card *sound = card->sound;
    sound->private_data = card;
    strscpy(sound->driver, "HDA-Intel");
    strscpy(sound->shortname, "HDA Intel");
    snprintf(sound->longname, sizeof(sound->longname), "HDA Intel at %s", pci_name(dev));
    snprintf(sound->mixername, sizeof(sound->mixername), "HDA %08x", card->codec.vendor_id);
    snprintf(sound->components, sizeof(sound->components), "HDA:%08x,%08x,%08x",
             card->codec.vendor_id, card->codec.subsystem_id, card->codec.revision_id);
    for (unsigned int i = 0; i < card->playback_count || i < card->capture_count; ++i) {
        struct snd_pcm *pcm;
        int playback = i < card->playback_count, capture = i < card->capture_count;
        ret = snd_pcm_new(sound, "HDA Analog", i, playback, capture, &pcm);
        if (ret) return ret;
        pcm->private_data = card;
        pcm->nonatomic = true;
        if (playback) snd_pcm_set_ops(pcm, SNDRV_PCM_STREAM_PLAYBACK, &hda_pcm_ops);
        if (capture) snd_pcm_set_ops(pcm, SNDRV_PCM_STREAM_CAPTURE, &hda_pcm_ops);
    }
    ret = hda_build_controls(card);
    if (ret) return ret;
    if (card->controls_ready && card->controls.headphone_pin) card->owner->monitor_jacks = true;
    return snd_card_register(sound);
}

/** @brief Restore and destroy one codec after all its PCM leases are stopped.
 * @param card Owned card metadata retained on any uncertain release.
 * @return 0 or first negative error. Task teardown; failed resources remain retryable.
 */
static int hda_card_destroy(struct hda_codec_card *card)
{
    if (card->sound) {
        snd_card_disconnect(card->sound);
        if (!card->sound->shutdown) return -EBUSY;
        card->controls.card = NULL;
        snd_card_free(card->sound);
        card->sound = NULL;
    }
    for(unsigned dir=0;dir<2;dir++){
        struct hda_endpoint *eps=dir?card->capture:card->playback;
        unsigned count=dir?card->capture_count:card->playback_count;
        for(unsigned n=0;n<count;n++){
            struct hda_endpoint *ep=&eps[n];
            if(ep->lease){
                int ret = hda_pcm_trigger(ep->lease, SNDRV_PCM_TRIGGER_STOP);
                if (!ret) ret = hda_pcm_close(ep->lease);
                if (ret) return ret;
                ep->lease=NULL;
            }
            if(hda_card_group_bound(&ep->group)){
                int ret=hda_card_group_bind(&ep->group,0,0);if(ret)return ret;
            }
            if(ep->group.active){
                int ret=dir?hda_apply_route(&card->codec,&ep->capture,false):
                            hda_apply_route_group(&card->codec,&ep->group,false);
                if(dir)ep->group.active=ep->capture.active;
                if(ret)return ret;
            }
            if(!dir && ep->group.members){int ret=hda_route_group_destroy(&ep->group);if(ret)return ret;}
        }
    }
    hda_controls_destroy(&card->controls);
    return card->codec.probed?hda_codec_destroy(&card->codec):0;
}

/** @brief Drop a single PCI function only once all codec and DMA leases are safe.
 * @return Zero after unlinking the owner, or a retryable teardown error.
 */
static int hda_release_owner(struct azx *owner)
{
    while (owner->cards) {
        struct hda_codec_card *card = owner->cards;
        int ret = hda_card_destroy(card);
        if (ret)
            return ret;
        owner->cards = card->next;
        kfree(card);
    }
    int ret = 0;
    if (owner->hw.streams)
        ret = hda_stream_controller_destroy(&owner->hw);
    if (!ret && owner->hw.pdev)
        ret = hda_controller_destroy(&owner->hw);
    if (ret)
        return ret;
    pci_dev_put(owner->pdev);
    kfree(owner);
    return 0;
}

/** @brief Discover usable codecs on one matched HDA controller. */
static int hda_discover(struct azx *owner)
{
    struct pci_dev *pdev = owner->pdev;
    int ret=hda_controller_init(&owner->hw, pdev);
    if(ret){azx_error("controller init failed",pdev,0,ret);return ret;}
    unsigned slots=((owner->hw.gcap>>8)&15u)+((owner->hw.gcap>>12)&15u)+((owner->hw.gcap>>3)&31u);
    if(!slots || slots>HDA_STREAM_MAX)return -EOPNOTSUPP;
    ret=hda_stream_controller_init(&owner->hw,owner->streams,slots);
    if(ret){azx_error("stream init failed",pdev,0,ret);return ret;}
    for(unsigned cad=0;cad<=HDA_CODEC_MAX_CAD;cad++){
        if(!(owner->hw.codec_mask&(1u<<cad)))continue;
        struct hda_codec_card *card=kzalloc(sizeof(*card), GFP_KERNEL);
        if(!card)return -ENOMEM;
        card->owner = owner;
        card->next=owner->cards;owner->cards=card;
        ret=hda_codec_probe(&owner->hw,(uint8_t)cad,&card->codec);
        if(ret){azx_error("codec probe failed",pdev,(uint8_t)cad,ret);if(ret==-ENOMEM)return ret;continue;}
        hda_codec_dump(&card->codec);
        ret=hda_card_routes(card);
        if(ret){azx_error("routes unavailable",pdev,(uint8_t)cad,ret);if(ret==-ENOMEM)return ret;continue;}
        struct snd_pcm_hardware caps;
        if(hda_pcm_hardware(card,0,SNDRV_PCM_STREAM_PLAYBACK,&caps) &&
            hda_pcm_hardware(card,0,SNDRV_PCM_STREAM_CAPTURE,&caps))continue;
        hda_card_init_controls(card);
        ret=hda_register_card(card);if(ret)return ret;
        ++owner->num_cards;
        pr_info("[hda] registered usable codec card\n");
    }
    return 0;
}

static int hda_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    (void)id;
    struct azx *owner = kzalloc(sizeof(*owner), GFP_KERNEL);
    if (!owner) return -ENOMEM;
    owner->pdev = pci_dev_get(pdev);
    int ret = hda_discover(owner);
    if (ret || !owner->num_cards) {
        int cleanup = hda_release_owner(owner);
        return cleanup ? cleanup : (ret ? ret : -ENODEV);
    }
    INIT_DELAYED_WORK(&owner->work, hda_work);
    timer_setup(&owner->timer, hda_tick, 0);
    pci_set_drvdata(pdev, owner);
    mod_timer(&owner->timer, jiffies + 1);
    return 0;
}

static void hda_remove(struct pci_dev *pdev)
{
    struct azx *owner = pci_get_drvdata(pdev);
    pci_set_drvdata(pdev, NULL);
    timer_shutdown_sync(&owner->timer);
    cancel_delayed_work_sync(&owner->work);
    if (hda_release_owner(owner))
        pr_err("[hda] controller failed to stop, retaining DMA buffers\n");
}

static struct pci_driver hda_pci_driver = {
    .name = KBUILD_MODNAME, .id_table = hda_ids, .probe = hda_probe, .remove = hda_remove,
};

module_pci_driver(hda_pci_driver);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("High Definition Audio controller");
#ifndef MODULE
MODULE_ALIAS("pci:v*d*sv*sd*bc04sc03i*");
#endif
