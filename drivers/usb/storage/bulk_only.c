/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <reliefnt/console.h>
#include <linux/errno.h>

/** @brief Encode an unaligned BOT little-endian word. */
static void bot_put32(uint8_t *p, uint32_t value)
{
    p[0]=(uint8_t)value; p[1]=(uint8_t)(value>>8);
    p[2]=(uint8_t)(value>>16); p[3]=(uint8_t)(value>>24);
}

/** @brief Decode an unaligned BOT little-endian word. */
static uint32_t bot_get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1]<<8 |
        (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24;
}

/** @brief Reset the class then clear IN and OUT halts in required order. */
static void bot_reset(struct usb_storage *storage)
{
    struct usb_device *device=storage->device;
    int reset = usb_control_msg(device, usb_sndctrlpipe(device, 0), 0xff,
                                USB_TYPE_CLASS | USB_RECIP_INTERFACE, 0,
                                storage->interface_number, NULL, 0, USB_CTRL_SET_TIMEOUT);
    int clear_in = usb_clear_halt(device, storage->pipe_in);
    int clear_out = usb_clear_halt(device, storage->pipe_out);
    /* A failed recovery leaves command synchronization indeterminate. */
    if(reset || clear_in || clear_out) {
        storage->broken=true;
        console_warn("[usb] storage bot-reset interface=%u reset=%d clear-in=%d clear-out=%d\n",
                     storage->interface_number,reset,clear_in,clear_out);
    }
}

/** @brief Issue the CBW, data and CSW once; never replay a write. */
int usb_bot_command(struct usb_storage *storage, uint8_t lun, const uint8_t *cdb,
                    uint8_t cdb_length, void *data, uint32_t length, bool input,
                    uint32_t *actual)
{
    if(!storage || !cdb || !cdb_length || cdb_length>16 || lun>=16 ||
       (length && !data) || !actual)return -EINVAL;
    *actual=0;
    if(usb_storage_gone(storage))return -ENODEV;
    if(storage->broken)return -EIO;
    struct usb_device *device=storage->device;
    uint8_t cbw[31]={0},csw[13]={0};
    uint32_t tag = ++storage->tag;
    int transferred = 0;
    bot_put32(cbw,0x43425355u); bot_put32(cbw+4,tag);
    bot_put32(cbw+8,length); cbw[12]=input ? 0x80u : 0;
    cbw[13]=lun; cbw[14]=cdb_length;
    for(uint8_t i=0;i<cdb_length;++i)cbw[15+i]=cdb[i];
    int rc=usb_bulk_msg(device, storage->pipe_out, cbw, sizeof(cbw), &transferred, 30000);
    if(rc || transferred!=sizeof(cbw)) {
        if(rc!=-ENODEV && !usb_storage_gone(storage))bot_reset(storage);
        return rc ? rc : -EPROTO;
    }
    uint32_t data_actual=0;
    if(length) {
        unsigned int pipe = input ? storage->pipe_in : storage->pipe_out;
        int bytes = 0;
        rc = usb_bulk_msg(device, pipe, data, length, &bytes, 30000);
        data_actual = (u32)bytes;
        if (data_actual > length) {
            if(!usb_storage_gone(storage))bot_reset(storage);
            return -EPROTO;
        }
        if(rc==-EPIPE) {
            rc=usb_clear_halt(device, pipe);
            if(rc) {
                if(rc!=-ENODEV && !usb_storage_gone(storage))bot_reset(storage);
                return rc;
            }
        } else if(rc) {
            if(rc!=-ENODEV && !usb_storage_gone(storage))bot_reset(storage);
            return rc;
        }
    }
    *actual=data_actual;
    transferred=0;
    rc=usb_bulk_msg(device, storage->pipe_in, csw, sizeof(csw), &transferred, 30000);
    /* Some USB disks append a zero-length packet after their data. Linux
     * retries that empty status read once before applying BOT stall recovery. */
    if(!rc && !transferred)
        rc=usb_bulk_msg(device, storage->pipe_in, csw, sizeof(csw), &transferred, 30000);
    if(rc && rc!=-ENODEV && !usb_storage_gone(storage)) {
        int clear=usb_clear_halt(device, storage->pipe_in);
        if(!clear) {
            transferred=0;
            rc=usb_bulk_msg(device, storage->pipe_in, csw, sizeof(csw), &transferred, 30000);
        } else rc=clear;
    }
    if(rc) {
        if(rc!=-ENODEV && !usb_storage_gone(storage))bot_reset(storage);
        return rc;
    }
    uint32_t residue=bot_get32(csw+8);
    if(transferred!=sizeof(csw) || bot_get32(csw)!=0x53425355u ||
       bot_get32(csw+4)!=tag || csw[12]>=2 || residue>length) {
        console_warn("[usb] storage bot-status lun=%u opcode=%02x requested=%u data=%u csw=%u signature=%08x tag=%u expected=%u residue=%u status=%u\n",
            lun,cdb[0],length,data_actual,transferred,bot_get32(csw),
            bot_get32(csw+4),tag,residue,csw[12]);
        if(!usb_storage_gone(storage))bot_reset(storage);
        return -EPROTO;
    }
    /* Like Linux usb-storage, retain the larger of the host and device
     * residuals. A device may report zero residue after a valid short IN. */
    uint32_t reported=length-residue;
    if(reported!=data_actual)
        console_info("[usb] storage bot-length lun=%u opcode=%02x requested=%u data=%u residue=%u\n",
            lun,cdb[0],length,data_actual,residue);
    *actual=data_actual<reported ? data_actual : reported;
    if(csw[12]==1)return 1;
    return 0;
}
