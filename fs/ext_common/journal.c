/* Native JBD2 ordered metadata transactions. Disk fields are big endian.
 * One bounded group of after-images and a per-operation undo log per mount.
 * Recovery keeps a bounded revoke table. Recovery streams the ring three times; overflow of
 * the revoke table uses a bounded-memory rescan instead of dropping revokes.
 * All entry points require the storage execution lock (never a device lock).
 * Sources: Linux fs/jbd2/{journal,commit,recovery}.c, include/linux/jbd2.h. */
#include "../../block/core/storage_internal.h"
#include <reliefnt/time.h>
#define EJ_MAGIC 0xc03b3998u
#define EJ_CSUM2 8u
#define EJ_CSUM3 16u
#define EJ_REVOKES 512u
#define EJ_BATCH_BLOCKS 8u
#define EJ_GROUP_IMAGES 128u
#define EJ_COMMIT_AGE (5u * RELIEFNT_TICK_HZ)

/* CPU-only staging; the storage execution lock serializes all journal I/O. */
static uint8_t ej_payload[EJ_BATCH_BLOCKS * EXT4_MAX_BLOCK_SIZE];

struct ext4_journal_image {
    uint64_t block;
    bool dirty;
    uint8_t after[EXT4_MAX_BLOCK_SIZE];
};
struct ext4_journal_edit {
    uint32_t slot;
    uint8_t before[EXT4_MAX_BLOCK_SIZE];
};
struct ext4_journal_revoke { uint64_t block; uint32_t sequence; bool valid; };
struct ext4_journal_scan { uint8_t descriptor[EXT4_MAX_BLOCK_SIZE], data[EXT4_MAX_BLOCK_SIZE]; };
struct storage_ext4_journal {
    struct ext4_inode_view inode;
    uint32_t first, maxlen, sequence, start, head, compat, incompat, seed;
    uint32_t count, base, edits, capacity, credits, active;
    uint64_t started;
    int error;
    bool committed, ordered, revoke_overflow;
    uint8_t uuid[16];
    struct storage_ext4_super_view before_super;
    uint64_t before_goal, before_window;
    struct ext4_journal_image images[EJ_GROUP_IMAGES];
    struct ext4_journal_edit undo[EXT4_JOURNAL_CREDITS];
    struct ext4_journal_revoke revokes[EJ_REVOKES];
    struct ext4_journal_scan scan, fallback;
};
static uint32_t ej_be32(const uint8_t *p)
{ return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint16_t ej_be16(const uint8_t *p) { return (uint16_t)((uint16_t)p[0] << 8 | p[1]); }
static void ej_put32(uint8_t *p, uint32_t n)
{ p[0]=n>>24; p[1]=n>>16; p[2]=n>>8; p[3]=n; }
static void ej_put16(uint8_t *p, uint16_t n) { p[0]=n>>8; p[1]=n; }
static bool ej_equal(const uint8_t *a, const uint8_t *b, uint32_t n)
{ for (uint32_t i=0;i<n;i++) if (a[i]!=b[i]) return false; return true; }
static bool ej_csum(const struct storage_ext4_journal *j) { return (j->incompat & 24) != 0; }
static uint32_t ej_next(const struct storage_ext4_journal *j,uint32_t n)
{ return n+1 == j->maxlen ? j->first : n+1; }
static uint32_t ej_tag_size(const struct storage_ext4_journal *j)
{ return j->incompat & EJ_CSUM3 ? 16 : 8 + ((j->incompat & 2) ? 4 : 0) + ((j->incompat & EJ_CSUM2) ? 2 : 0); }
static uint32_t ej_crc32_be(uint32_t crc,const uint8_t *p,uint32_t n)
{
    for (uint32_t i=0;i<n;i++) {
        crc ^= (uint32_t)p[i]<<24;
        for (uint32_t k=0;k<8;k++) crc=(crc<<1)^((crc>>31) ? 0x04c11db7u : 0);
    }
    return crc;
}
static uint32_t ej_zero_csum(uint32_t seed, uint8_t *raw, uint32_t n, uint32_t off)
{
    uint32_t saved=ej_be32(raw+off); ej_put32(raw+off,0);
    uint32_t crc=storage_ext4_crc32c(seed,raw,n); ej_put32(raw+off,saved); return crc;
}
/**
 * @brief Transfer a validated contiguous journal or home-block range.
 * @param v Mounted ext volume under storage execution ownership.
 * @param block First filesystem block. @param count Nonzero number of blocks.
 * @param data Caller buffer covering count filesystem blocks.
 * @param write True to write, false to read.
 * @return Zero or negative bounds/transport errno. The transport owns DMA.
 */
static int ej_io(struct storage_volume *v,uint64_t block,uint32_t count,void *data,bool write)
{
    uint32_t sectors=v->ext4.block_size/SECTOR_SIZE;
    if (!sectors || !count || block>=v->ext4.blocks_count ||
        count>v->ext4.blocks_count-block || block>UINT64_MAX/sectors ||
        count>UINT32_MAX/sectors)
        return -RELIEFOS_EIO;
    uint64_t offset=block*sectors;
    uint32_t transfer=count*sectors;
    if (offset>v->ext_sector_count || transfer>v->ext_sector_count-offset ||
        v->ext_start_lba>UINT64_MAX-offset) return -RELIEFOS_EIO;
    return write ? storage_write_device(v,v->ext_start_lba+offset,transfer,data) :
                   storage_read_device(v,v->ext_start_lba+offset,transfer,data);
}

/**
 * @brief Resolve a log slot to the journal inode's valid on-disk block run.
 * @param v Live ext-family volume with an open journal.
 * @param logical Journal block index, including zero for the journal superblock.
 * @param map Required destination for the mapped physical run.
 * @return Zero or negative mapping/format errno; holes and unwritten runs fail.
 */
static int ej_log_map(struct storage_volume *v,uint32_t logical,struct storage_ext4_map_result *map)
{
    struct storage_ext4_journal *j=v->ext4.journal;
    if ((uint64_t)logical*v->ext4.block_size>=j->inode.size) return -RELIEFOS_EIO;
    int ret=storage_ext4_map_block(v,v->ext4.super_view.journal_inum,&j->inode,logical,false,map);
    if (ret<0) return ret;
    return (map->hole || map->unwritten || !map->length) ? -RELIEFOS_EIO : 0;
}

/**
 * @brief Transfer a single mapped journal block without touching home metadata.
 * @param v Live ext-family volume under storage execution ownership.
 * @param logical Journal inode block index. @param data One filesystem block.
 * @param write True to write, false to read.
 * @return Zero or negative mapping/device errno.
 */
static int ej_log_io(struct storage_volume *v,uint32_t logical,void *data,bool write)
{
    struct storage_ext4_map_result map;
    int ret=ej_log_map(v,logical,&map);
    return ret<0 ? ret : ej_io(v,map.physical,1,data,write);
}

/**
 * @brief Write staged log payload, splitting at extents and the ring boundary.
 * @param v Live ext-family volume under storage execution ownership.
 * @param pos Journal ring cursor, advanced after every successful submission.
 * @param count Number of prepared contiguous blocks in ej_payload.
 * @return Zero or negative mapping/device errno. The caller orders the payload
 * before its separate commit record; failed runs never publish that record.
 */
static int ej_write_payload(struct storage_volume *v,uint32_t *pos,uint32_t count)
{
    const struct storage_ext4_journal *j=v->ext4.journal;
    for (uint32_t done=0;done<count;) {
        struct storage_ext4_map_result map;
        int ret=ej_log_map(v,*pos,&map); if (ret<0) return ret;
        uint32_t run=count-done, tail=j->maxlen-*pos;
        if (run>map.length) run=map.length;
        if (run>tail) run=tail;
        ret=ej_io(v,map.physical,run,ej_payload+(size_t)done*v->ext4.block_size,true);
        if (ret<0) return ret;
        done+=run; *pos=run==tail ? j->first : *pos+run;
    }
    return 0;
}
static bool ej_target_ok(struct storage_volume *v,uint64_t block)
{
    struct storage_ext4_journal *j=v->ext4.journal;
    if (block>=v->ext4.blocks_count) return false;
    /* Neither a replay nor a caller may overwrite the journal itself. */
    for (uint64_t pos=0;pos<j->inode.size/v->ext4.block_size;) {
        struct storage_ext4_map_result m;
        if (storage_ext4_map_block(v,v->ext4.super_view.journal_inum,&j->inode,pos,false,&m)<0 ||
            m.hole || m.unwritten || !m.length) return false;
        if (block>=m.physical && block-m.physical<m.length) return false;
        pos+=m.length;
    }
    return true;
}
static int ej_super_write(struct storage_volume *v,uint32_t start,uint32_t sequence,uint32_t head)
{
    struct storage_ext4_journal *j=v->ext4.journal;
    uint8_t *raw=j->scan.data;
    int ret=ej_log_io(v,0,raw,false); if (ret<0) return ret;
    ej_put32(raw+24,sequence); ej_put32(raw+28,start); ej_put32(raw+88,head);
    if (ej_csum(j)) ej_put32(raw+252,ej_zero_csum(~0u,raw,1024,252));
    return ej_log_io(v,0,raw,true);
}
static void ej_recover_flag_bytes(struct storage_volume *v,uint8_t *sb,bool recover)
{
    uint32_t features=ext4_get_le32(sb+96);
    const uint32_t bit=EXT4_FEATURE_INCOMPAT_RECOVER;
    features=recover ? features|bit : features&~bit; ext4_put_le32(sb+96,features);
    if (v->ext4.super_view.feature_ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM)
        (void)storage_ext4_update_super_checksum(sb,1024);
}
/**
 * @brief Persist a transition of the filesystem's journal recovery flag.
 * @param v Live ext-family volume with an open journal and execution ownership.
 * @param recover True before the first log publication, false only with no live log.
 * @return Zero or the device read, write or flush error.
 * Invalidate only cached blocks overlapping the changed on-disk superblock.
 */
static int ej_recover_flag(struct storage_volume *v,bool recover)
{
    uint8_t *raw=v->ext4.journal->scan.data;
    int ret=storage_read_device(v,v->ext_start_lba+2,2,raw); if (ret<0) return ret;
    ej_recover_flag_bytes(v,raw,recover);
    ret=storage_write_device(v,v->ext_start_lba+2,2,raw);
    if (!ret) {
        if (recover) v->ext4.super_view.feature_incompat|=EXT4_FEATURE_INCOMPAT_RECOVER;
        else v->ext4.super_view.feature_incompat&=~EXT4_FEATURE_INCOMPAT_RECOVER;
        ret=storage_ext4_device_flush(v);
        if (!ret) storage_ext4_cache_invalidate_write(v,NULL,v->ext_start_lba+2,2);
    }
    return ret;
}
static int ej_fail(struct storage_volume *v,int ret)
{
    v->ext4.fs_error=1; v->read_only_reason=STORAGE_EXT4_READ_ONLY_JOURNAL_CORRUPT;
    if (v->ext4.journal) v->ext4.journal->error=ret;
    return ret;
}

int storage_ext4_journal_open(struct storage_volume *v)
{
    if (!v) return -RELIEFOS_EINVAL;
    if (v->ext4.journal) return 0;
    if (!(v->ext4.super_view.feature_compat & EXT4_FEATURE_COMPAT_HAS_JOURNAL)) return 0;
    if (!v->ext4.super_view.journal_inum) return -RELIEFOS_EOPNOTSUPP;
    struct storage_ext4_journal *j=kernel_malloc(sizeof(*j));
    if (!j) return -RELIEFOS_ENOMEM;
    storage_memzero(j,sizeof(*j)); v->ext4.journal=j;
    int ret=storage_ext4_read_inode(v,v->ext4.super_view.journal_inum,&j->inode);
    if (ret<0) goto fail;
    if ((j->inode.mode & EXT2_S_IFMT)!=EXT2_S_IFREG || j->inode.size%v->ext4.block_size) {
        ret=-RELIEFOS_EIO; goto fail;
    }
    ret=ej_log_io(v,0,j->scan.data,false); if (ret<0) goto fail;
    uint8_t *sb=j->scan.data; uint32_t type=ej_be32(sb+4);
    j->maxlen=ej_be32(sb+16); j->first=ej_be32(sb+20);
    j->sequence=ej_be32(sb+24); j->start=ej_be32(sb+28); j->head=ej_be32(sb+88);
    if (ej_be32(sb)!=EJ_MAGIC || (type!=3 && type!=4) ||
        ej_be32(sb+12)!=v->ext4.block_size || !j->first || j->first>=j->maxlen ||
        j->maxlen>0x7fffffffu || (uint64_t)j->maxlen*v->ext4.block_size>j->inode.size ||
        (j->start && (j->start<j->first || j->start>=j->maxlen))) {
        ret=-RELIEFOS_EIO; goto fail;
    }
    if (type==4) {
        j->compat=ej_be32(sb+36); j->incompat=ej_be32(sb+40);
        if ((j->compat&~1u) || (j->incompat&~31u) || ej_be32(sb+44) || ej_be32(sb+64)>1 ||
            ((j->incompat&24)==24) || ((j->compat&1) && ej_csum(j))) {
            ret=-RELIEFOS_EOPNOTSUPP; goto fail;
        }
        if (ej_csum(j) && (sb[80]!=4 || ej_be32(sb+252)!=ej_zero_csum(~0u,sb,1024,252))) {
            ret=-RELIEFOS_EIO; goto fail;
        }
    }
    storage_memcpy(j->uuid,sb+48,16);
    if (type==4 && !ej_equal(j->uuid,v->ext4.super_view.uuid,16)) {
        ret=-RELIEFOS_EOPNOTSUPP; goto fail;
    }
    uint32_t room=j->maxlen-j->first;
    uint32_t tags=(v->ext4.block_size-12-16-(ej_csum(j)?4:0))/ej_tag_size(j);
    /* One descriptor plus its payload and commit, with a ring slot unused. */
    j->capacity=room>3 ? room-3 : 0;
    if (j->capacity>tags) j->capacity=tags;
    if (j->capacity>EJ_GROUP_IMAGES) j->capacity=EJ_GROUP_IMAGES;
    j->seed=storage_ext4_crc32c(~0u,j->uuid,16);
    if (j->head<j->first || j->head>=j->maxlen) j->head=j->first;
    return 0;
fail:
    kernel_free(j); v->ext4.journal=NULL; return ej_fail(v,ret);
}
void storage_ext4_journal_close(struct storage_volume *v)
{
    if (!v || !v->ext4.journal) return;
    /* This discards memory only. Clean teardown calls commit/checkpoint first. */
    storage_ext4_cache_invalidate(v);
    kernel_free(v->ext4.journal); v->ext4.journal=NULL;
}
/**
 * @brief Find a block image in the running or committed group.
 * @param j Borrowed journal under execution ownership.
 * @param block Filesystem block number.
 * @return Image index, or the current count if absent.
 */
static uint32_t ej_image_slot(const struct storage_ext4_journal *j,uint64_t block)
{
    for (uint32_t i=0;i<j->count;i++)
        if (j->images[i].block==block) return i;
    return j->count;
}

/** @copydoc storage_ext4_journal_owns */
bool storage_ext4_journal_owns(const struct storage_volume *v,uint64_t block)
{
    const struct storage_ext4_journal *j=v ? v->ext4.journal : NULL;
    return j && ej_image_slot(j,block)<j->count;
}

/** @copydoc storage_ext4_journal_read */
bool storage_ext4_journal_read(const struct storage_volume *v,uint64_t block,void *out)
{
    const struct storage_ext4_journal *j=v->ext4.journal;
    if (!j) return false;
    uint32_t slot=ej_image_slot(j,block);
    if (slot==j->count) return false;
    storage_memcpy(out,j->images[slot].after,v->ext4.block_size);
    return true;
}

/** @copydoc storage_ext4_journal_capture */
int storage_ext4_journal_capture(struct storage_volume *v,uint64_t block,const uint8_t *data)
{
    if (v->read_only_reason) return -RELIEFOS_EROFS;
    struct storage_ext4_journal *j=v->ext4.journal;
    if (!j) return (v->ext4.super_view.feature_compat&EXT4_FEATURE_COMPAT_HAS_JOURNAL) ? -RELIEFOS_EROFS : 0;
    if (!j->active || j->committed || j->error) return -RELIEFOS_EROFS;
    uint32_t slot=ej_image_slot(j,block);
    for (uint32_t i=0;i<j->edits;i++)
        if (j->undo[i].slot==slot && slot<j->count) return 0;
    if (j->edits>=j->credits || (slot==j->count && slot>=j->capacity))
        return j->error=-RELIEFOS_ENOSPC;
    struct ext4_journal_image *image=&j->images[slot];
    if (slot==j->count) {
        if (!ej_target_ok(v,block)) return j->error=-RELIEFOS_EIO;
        ++j->count; image->block=block; image->dirty=false;
        storage_memcpy(image->after,data,v->ext4.block_size);
    }
    struct ext4_journal_edit *edit=&j->undo[j->edits++];
    edit->slot=slot;
    if (slot<j->base) storage_memcpy(edit->before,image->after,v->ext4.block_size);
    return 0;
}

/** @copydoc storage_ext4_journal_publish */
int storage_ext4_journal_publish(struct storage_volume *v,uint64_t block,const uint8_t *data)
{
    struct storage_ext4_journal *j=v->ext4.journal;
    if (!j) return 0;
    if (!j->active || j->error) return j->error ? j->error : -RELIEFOS_EROFS;
    uint32_t slot=ej_image_slot(j,block);
    for (uint32_t i=0;i<j->edits;i++)
        if (j->undo[i].slot==slot && slot<j->count) {
            struct ext4_journal_image *image=&j->images[slot];
            storage_memcpy(image->after,data,v->ext4.block_size); image->dirty=true;
            return 0;
        }
    return j->error=-RELIEFOS_EIO;
}

/** @brief Retire committed log contents without clearing recovery state. */
static int ej_checkpoint(struct storage_volume *v);

/**
 * @brief Commit and checkpoint a bounded group without clearing RECOVER.
 * @param v Ext volume under synchronous storage execution ownership.
 * @return Zero or journal/transport errno.
 */
static int ej_finish_group(struct storage_volume *v)
{
    int ret=storage_ext4_journal_commit(v,true);
    return ret<0 ? ret : ej_checkpoint(v);
}

/** @copydoc storage_ext4_journal_writeback */
int storage_ext4_journal_writeback(struct storage_volume *v,uint64_t now)
{
    struct storage_ext4_journal *j=v->ext4.journal;
    if (!j || !j->count || j->active || j->error || v->ext4.fs_error || v->read_only_reason ||
        now-j->started<EJ_COMMIT_AGE) return 0;
    return ej_finish_group(v);
}

/** @copydoc storage_ext4_journal_start */
int storage_ext4_journal_start(struct storage_volume *v,uint32_t credits,struct storage_ext4_handle *h)
{
    if (!v || !h || !credits || credits>EXT4_JOURNAL_CREDITS) return -RELIEFOS_EINVAL;
    *h=(struct storage_ext4_handle){0};
    if (v->read_only_reason || v->ext4.fs_error) return -RELIEFOS_EROFS;
    struct storage_ext4_journal *j=v->ext4.journal;
    if (!j && (v->ext4.super_view.feature_compat&EXT4_FEATURE_COMPAT_HAS_JOURNAL)) return -RELIEFOS_EROFS;
    if (j && j->start && !j->committed) return -RELIEFOS_EROFS; /* Recovery must run first. */
    storage_begin_mutation();
    if (j) {
        if (!j->active) {
            /* A nested helper may raise the outer credit limit; reserve for
             * it now so we never run out of group space halfway through an op. */
            if (j->count && (j->ordered || j->committed ||
                j->capacity-j->count<EXT4_JOURNAL_CREDITS ||
                time_ticks()-j->started>=EJ_COMMIT_AGE)) {
                int ret=ej_finish_group(v); if (ret<0) return ret;
            }
            j->before_super=v->ext4.super_view; j->before_goal=v->ext4.next_goal_block;
            j->before_window=v->ext4.reserved_window_end; j->credits=credits; j->error=0;
            j->base=j->count; j->edits=0;
        } else if (credits>j->credits) {
            j->credits=credits;
        }
        ++j->active;
    }
    *h=(struct storage_ext4_handle){.volume=v,.credits=credits,.active=true};
    return 0;
}
int storage_ext4_journal_dirty(struct storage_ext4_handle *h,uint64_t block)
{
    if (!h || !h->active) return -RELIEFOS_EINVAL;
    uint8_t *data;
    int ret=storage_ext4_cache_get(h->volume,block,&data,true);
    return ret<0 ? ret : storage_ext4_cache_mark_dirty(h->volume,block);
}
void storage_ext4_journal_abort(struct storage_ext4_handle *h,int error)
{ if (h && h->active && h->volume->ext4.journal) h->volume->ext4.journal->error=error<0 ? error : -RELIEFOS_EIO; }
/** @copydoc storage_ext4_journal_stop */
int storage_ext4_journal_stop(struct storage_ext4_handle *h)
{
    if (!h || !h->active) return -RELIEFOS_EINVAL;
    h->active=false;
    struct storage_volume *v=h->volume; struct storage_ext4_journal *j=v->ext4.journal;
    if (!j) return 0;
    --j->active; int ret=j->error;
    if (j->active) return ret;
    if (ret) {
        /* The group's previous after-images remain authoritative even if
         * the failing operation touched a previously published block. */
        for (uint32_t i=0;i<j->edits;i++) {
            const struct ext4_journal_edit *edit=&j->undo[i];
            if (edit->slot<j->base)
                storage_memcpy(j->images[edit->slot].after,edit->before,v->ext4.block_size);
        }
        j->count=j->base; j->error=0;
        v->ext4.super_view=j->before_super; v->ext4.next_goal_block=j->before_goal;
        v->ext4.reserved_window_end=j->before_window;
        storage_ext4_invalidate_groups(v); storage_ext4_cache_invalidate(v);
    } else {
        /* The group, not the shared cache, owns completed dirty images.
         * Unpin every edit so unrelated reads and mounts can evict it. */
        for (uint32_t i=0;i<j->edits;i++) {
            const struct ext4_journal_image *image=&j->images[j->undo[i].slot];
            storage_ext4_cache_finish(v,image->block,image->after);
        }
        uint32_t next=j->base;
        for (uint32_t i=j->base;i<j->count;i++) {
            const struct ext4_journal_image *image=&j->images[i];
            if (!image->dirty) continue;
            if (next!=i) {
                j->images[next].block=image->block;
                j->images[next].dirty=true;
                storage_memcpy(j->images[next].after,image->after,v->ext4.block_size);
            }
            ++next;
        }
        if (!j->base && next) j->started=time_ticks();
        j->count=next;
        j->ordered|=v->ext4.order_on_stop || v->ext4.journal_free_count!=0;
    }
    v->ext4.order_on_stop=false; v->ext4.journal_free_count=0;
    if (!ret && (v->mount_flags&(MS_SYNCHRONOUS|MS_DIRSYNC))) ret=ej_finish_group(v);
    return ret;
}

static void ej_header(uint8_t *raw,uint32_t type,uint32_t seq)
{ ej_put32(raw,EJ_MAGIC); ej_put32(raw+4,type); ej_put32(raw+8,seq); }
static uint32_t ej_data_csum(struct storage_ext4_journal *j,uint32_t seq,const uint8_t *raw,uint32_t bs)
{ uint8_t word[4]; ej_put32(word,seq); return storage_ext4_crc32c(storage_ext4_crc32c(j->seed,word,4),raw,bs); }

/**
 * @brief Durably commit one ordered-data metadata transaction to the journal.
 * @param v Live ext-family volume under storage execution ownership.
 * @param wait Retained interface flag; sector completion is always synchronous.
 * @return Zero or a state, capacity or device error; no home metadata is
 * written here. Publish the recovery flag before the first active log, then
 * order file data, journal start and log payload before the commit record.
 */
int storage_ext4_journal_commit(struct storage_volume *v,bool wait)
{
    (void)wait; /* This backend has synchronous sector completion. */
    if (!v) return -RELIEFOS_EINVAL;
    struct storage_ext4_journal *j=v->ext4.journal;
    if (!j) return 0;
    if (j->active) return -RELIEFOS_EBUSY;
    if (!j->count || j->committed) return 0;
    if (j->error || v->ext4.fs_error || v->read_only_reason) return -RELIEFOS_EROFS;
    uint32_t bs=v->ext4.block_size, tags=j->count;
    if (tags>j->capacity) return -RELIEFOS_ENOSPC;
    /* Keep RECOVER set between transactions. A clean journal with RECOVER
     * still set is recoverable; a live journal without it must not be exposed. */
    int ret;
    if (!(v->ext4.super_view.feature_incompat&EXT4_FEATURE_INCOMPAT_RECOVER)) {
        ret=ej_recover_flag(v,true); if (ret<0) return ej_fail(v,ret);
    }
    j->start=j->head;
    ret=ej_super_write(v,j->start,j->sequence,j->head); if (ret<0) return ej_fail(v,ret);
    uint8_t *desc=ej_payload, *data=j->scan.data;
    storage_memzero(desc,bs); ej_header(desc,1,j->sequence);
    uint32_t at=12, nr=0, tag_size=ej_tag_size(j);
    for (uint32_t i=0;i<j->count;i++) {
        struct ext4_journal_image *image=&j->images[i];
        if (image->block==1024/bs) ej_recover_flag_bytes(v,image->after+1024%bs,true);
        if (!image->dirty) continue;
        storage_memcpy(data,image->after,bs);
        uint32_t flags=nr ? 2 : 0;
        if (ej_be32(data)==EJ_MAGIC) { flags|=1; ej_put32(data,0); }
        if (++nr==tags) flags|=8;
        ej_put32(desc+at,(uint32_t)image->block);
        if (j->incompat & EJ_CSUM3) {
            ej_put32(desc+at+4,flags); ej_put32(desc+at+8,(uint32_t)(image->block>>32));
            ej_put32(desc+at+12,ej_data_csum(j,j->sequence,data,bs));
        } else {
            ej_put16(desc+at+6,(uint16_t)flags);
            if (j->incompat&2) ej_put32(desc+at+8,(uint32_t)(image->block>>32));
            else if (image->block>UINT32_MAX) return ej_fail(v,-RELIEFOS_EOVERFLOW);
            if (j->incompat&EJ_CSUM2) ej_put16(desc+at+4,(uint16_t)ej_data_csum(j,j->sequence,data,bs));
        }
        at+=tag_size;
        if (nr==1) { storage_memcpy(desc+at,j->uuid,16); at+=16; }
    }
    if (ej_csum(j)) ej_put32(desc+bs-4,ej_zero_csum(j->seed,desc,bs,bs-4));
    bool legacy_csum=j->compat&1;
    uint32_t crc=legacy_csum ? ej_crc32_be(~0u,desc,bs) : ~0u;
    uint32_t pos=j->head, buffered=1;
    for (uint32_t i=0;i<j->count;i++) if (j->images[i].dirty) {
        uint8_t *slot=ej_payload+(size_t)buffered*bs;
        storage_memcpy(slot,j->images[i].after,bs);
        if (ej_be32(slot)==EJ_MAGIC) ej_put32(slot,0);
        if (legacy_csum) crc=ej_crc32_be(crc,slot,bs);
        if (++buffered==EJ_BATCH_BLOCKS) {
            ret=ej_write_payload(v,&pos,buffered); if (ret<0) return ej_fail(v,ret);
            buffered=0;
        }
    }
    if (buffered) {
        ret=ej_write_payload(v,&pos,buffered); if (ret<0) return ej_fail(v,ret);
    }
    /* The journal start, descriptor/payload and earlier file data must all
     * reach disk before a matching commit record can be written. */
    ret=storage_ext4_device_flush(v); if (ret<0) return ej_fail(v,ret);
    storage_memzero(data,bs); ej_header(data,2,j->sequence);
    if (ej_csum(j)) ej_put32(data+16,ej_zero_csum(j->seed,data,bs,16));
    else if (legacy_csum) { data[12]=1; data[13]=4; ej_put32(data+16,crc); }
    ret=ej_log_io(v,pos,data,true); if (ret<0) return ej_fail(v,ret);
    ret=storage_ext4_device_flush(v); if (ret<0) return ej_fail(v,ret);
    j->head=ej_next(j,pos); j->committed=true; ++v->ext4.journal_commits; return 0;
}
/**
 * @brief Write committed home metadata before durably retiring its log.
 * @param v Live ext-family volume under storage execution ownership.
 * @return Zero or the journal/transport error. Leaves RECOVER set so that the
 * next transaction need not repeat the filesystem-superblock transition.
 */
static int ej_checkpoint(struct storage_volume *v)
{
    if (!v) return -RELIEFOS_EINVAL;
    struct storage_ext4_journal *j=v->ext4.journal;
    if (!j || !j->committed) return 0;
    if (j->active || j->error) return -RELIEFOS_EBUSY;
    uint32_t bs=v->ext4.block_size;
    for (uint32_t i=0;i<j->count;) {
        struct ext4_journal_image *image=&j->images[i++];
        if (!image->dirty) continue;
        uint32_t count=1;
        while (i<j->count && count<EJ_BATCH_BLOCKS) {
            const struct ext4_journal_image *next=&j->images[i];
            if (!next->dirty || next->block<=image->block ||
                next->block-image->block!=count) break;
            storage_memcpy(ej_payload+(size_t)count*bs,next->after,bs);
            ++count; ++i;
        }
        uint8_t *data=image->after;
        if (count>1) {
            storage_memcpy(ej_payload,data,bs);
            data=ej_payload;
        }
        int ret=ej_io(v,image->block,count,data,true);
        if (ret<0) return ej_fail(v,ret);
    }
    int ret=storage_ext4_device_flush(v); if (ret<0) return ej_fail(v,ret);
    ret=ej_super_write(v,0,j->sequence+1,j->head); if (ret<0) return ej_fail(v,ret);
    ret=storage_ext4_device_flush(v); if (ret<0) return ej_fail(v,ret);
    for (uint32_t i=0;i<j->count;i++) storage_ext4_cache_finish(v,j->images[i].block,j->images[i].after);
    ++j->sequence; j->start=0; j->count=0; j->committed=false; j->ordered=false; return 0;
}

/** @copydoc storage_ext4_journal_checkpoint */
int storage_ext4_journal_checkpoint(struct storage_volume *v)
{
    int ret=ej_checkpoint(v);
    if (ret<0) return ret;
    struct storage_ext4_journal *j=v->ext4.journal;
    if (!j || j->active || j->count || j->start || j->error ||
        v->ext4.fs_error || v->read_only_reason ||
        !(v->ext4.super_view.feature_incompat&EXT4_FEATURE_INCOMPAT_RECOVER))
        return 0;
    ret=ej_recover_flag(v,false);
    return ret<0 ? ej_fail(v,ret) : 0;
}

enum ej_pass { EJ_SCAN, EJ_COLLECT, EJ_REPLAY, EJ_FIND_REVOKE };
static int ej_walk(struct storage_volume *,struct ext4_journal_scan *,enum ej_pass,
                    uint32_t,uint32_t *,uint32_t *,uint32_t *,uint64_t,uint32_t,bool *);
static void ej_record_revoke(struct storage_ext4_journal *j,uint64_t block,uint32_t seq)
{
    uint32_t slot=(uint32_t)(block^(block>>32))&(EJ_REVOKES-1);
    for (uint32_t n=0;n<EJ_REVOKES;n++) {
        struct ext4_journal_revoke *r=&j->revokes[(slot+n)&(EJ_REVOKES-1)];
        if (!r->valid || r->block==block) { *r=(struct ext4_journal_revoke){block,seq,true}; return; }
    }
    j->revoke_overflow=true;
}
static int ej_revoked(struct storage_volume *v,uint64_t block,uint32_t seq,uint32_t limit,bool *found)
{
    struct storage_ext4_journal *j=v->ext4.journal; *found=false;
    for (uint32_t n=0;n<EJ_REVOKES;n++) if (j->revokes[n].valid && j->revokes[n].block==block &&
        (int32_t)(j->revokes[n].sequence-seq)>=0) { *found=true; return 0; }
    if (!j->revoke_overflow) return 0;
    uint32_t a,b,c;
    return ej_walk(v,&j->fallback,EJ_FIND_REVOKE,limit,&a,&b,&c,block,seq,found);
}
static int ej_walk(struct storage_volume *v,struct ext4_journal_scan *w,enum ej_pass pass,
                    uint32_t limit,uint32_t *committed,uint32_t *end_seq,uint32_t *end_pos,
                    uint64_t find_block,uint32_t find_seq,bool *found)
{
    struct storage_ext4_journal *j=v->ext4.journal;
    uint32_t pos=j->start, seq=j->sequence, used=0, bs=v->ext4.block_size, crc=~0u;
    *committed=0; *end_seq=seq; *end_pos=pos;
    while (used<limit) {
        int ret=ej_log_io(v,pos,w->descriptor,false); if (ret<0) return ret;
        uint8_t *d=w->descriptor;
        if (ej_be32(d)!=EJ_MAGIC || ej_be32(d+8)!=seq) return pass==EJ_SCAN ? 0 : -RELIEFOS_EIO;
        uint32_t type=ej_be32(d+4); ++used; pos=ej_next(j,pos);
        if (type==1) {
            if (ej_csum(j) && ej_be32(d+bs-4)!=ej_zero_csum(j->seed,d,bs,bs-4)) return -RELIEFOS_EIO;
            crc=ej_crc32_be(crc,d,bs);
            uint32_t at=12, size=ej_tag_size(j), stop=bs-(ej_csum(j)?4:0);
            bool last=false;
            while (at+size<=stop) {
                uint64_t target=ej_be32(d+at);
                uint32_t flags=(j->incompat&EJ_CSUM3) ? ej_be32(d+at+4) : ej_be16(d+at+6);
                uint32_t csum=(j->incompat&EJ_CSUM3) ? ej_be32(d+at+12) : ej_be16(d+at+4);
                if (j->incompat&2) target|=(uint64_t)ej_be32(d+at+8)<<32;
                else if ((j->incompat&EJ_CSUM3) && ej_be32(d+at+8)) return -RELIEFOS_EIO;
                at+=size;
                if (!(flags&2)) {
                    if (at+16>stop || !ej_equal(d+at,j->uuid,16)) return -RELIEFOS_EIO;
                    at+=16;
                }
                if ((flags&~15u) || !ej_target_ok(v,target) || used>=limit) return -RELIEFOS_EIO;
                ret=ej_log_io(v,pos,w->data,false); if (ret<0) return ret;
                /* The scan pass only discovers complete commits. Data in an
                 * uncommitted tail can be absent after power loss. COLLECT
                 * validates every committed data block before REPLAY writes. */
                if (ej_csum(j) && pass!=EJ_SCAN) {
                    uint32_t want=ej_data_csum(j,seq,w->data,bs);
                    if (csum!=((j->incompat&EJ_CSUM3)?want:want&65535)) return -RELIEFOS_EIO;
                }
                crc=ej_crc32_be(crc,w->data,bs);
                if (pass==EJ_REPLAY) {
                    bool revoked;
                    ret=ej_revoked(v,target,seq,limit,&revoked); if (ret<0) return ret;
                    if (!revoked) {
                        if (flags&1) ej_put32(w->data,EJ_MAGIC);
                        ret=ej_io(v,target,1,w->data,true); if (ret<0) return ret;
                        ++v->ext4.journal_replays;
                    } else ++v->ext4.journal_revoke_hits;
                }
                ++used; pos=ej_next(j,pos);
                if (flags&8) { last=true; break; }
            }
            if (!last) return -RELIEFOS_EIO;
        } else if (type==5) {
            if (!(j->incompat&1)) return -RELIEFOS_EIO;
            if (ej_csum(j) && ej_be32(d+bs-4)!=ej_zero_csum(j->seed,d,bs,bs-4)) return -RELIEFOS_EIO;
            uint32_t n=ej_be32(d+12), size=(j->incompat&2)?8:4;
            if (n<16 || n>bs-(ej_csum(j)?4:0) || (n-16)%size) return -RELIEFOS_EIO;
            for (uint32_t at=16;at<n;at+=size) {
                uint64_t target=ej_be32(d+at);
                if (size==8) target=(target<<32)|ej_be32(d+at+4);
                if (!ej_target_ok(v,target)) return -RELIEFOS_EIO;
                if (pass==EJ_COLLECT) ej_record_revoke(j,target,seq);
                if (pass==EJ_FIND_REVOKE && target==find_block && (int32_t)(seq-find_seq)>=0) *found=true;
            }
        } else if (type==2) {
            if (ej_csum(j)) {
                if (ej_be32(d+16)!=ej_zero_csum(j->seed,d,bs,16)) return -RELIEFOS_EIO;
            } else if ((j->compat&1) && (d[12]!=1 || d[13]!=4 || ej_be32(d+16)!=crc)) return -RELIEFOS_EIO;
            ++seq; crc=~0u; *committed=used; *end_seq=seq; *end_pos=pos;
        } else return pass==EJ_SCAN ? 0 : -RELIEFOS_EIO;
    }
    return 0;
}
int storage_ext4_journal_replay(struct storage_volume *v)
{
    if (!v) return -RELIEFOS_EINVAL;
    struct storage_ext4_journal *j=v->ext4.journal;
    if (!j) return (v->ext4.super_view.feature_incompat&4) ? -RELIEFOS_EIO : 0;
    if (j->active || j->count) return -RELIEFOS_EBUSY;
    if (v->read_only_reason && v->read_only_reason!=STORAGE_EXT4_READ_ONLY_JOURNAL_NEEDS_RECOVERY)
        return -RELIEFOS_EROFS;
    if (!j->start) {
        if (!(v->ext4.super_view.feature_incompat&4)) return 0;
        int ret=ej_recover_flag(v,false); if (ret<0) return ej_fail(v,ret);
        v->read_only_reason=0; return 0;
    }
    uint32_t committed=0,end_seq=0,end_pos=0,a,b,c;
    bool found=false;
    int ret=ej_walk(v,&j->scan,EJ_SCAN,j->maxlen-j->first,&committed,&end_seq,&end_pos,0,0,&found);
    if (ret<0) return ej_fail(v,ret);
    storage_memzero(j->revokes,sizeof(j->revokes)); j->revoke_overflow=false;
    ret=ej_walk(v,&j->scan,EJ_COLLECT,committed,&a,&b,&c,0,0,&found);
    if (!ret) ret=ej_walk(v,&j->scan,EJ_REPLAY,committed,&a,&b,&c,0,0,&found);
    if (!ret) ret=storage_ext4_device_flush(v);
    if (!ret) ret=ej_super_write(v,0,end_seq,end_pos);
    if (!ret) ret=storage_ext4_device_flush(v);
    if (!ret) ret=ej_recover_flag(v,false);
    if (ret<0) return ej_fail(v,ret);
    j->sequence=end_seq; j->head=end_pos; j->start=0;
    ++v->mount_generation; storage_ext4_cache_invalidate(v);
    v->read_only_reason=0; return 0;
}
