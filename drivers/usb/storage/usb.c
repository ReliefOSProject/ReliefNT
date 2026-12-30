/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"
#include <linux/errno.h>

static void usb_stor_release(struct kref *ref)
{
    struct usb_storage *storage = container_of(ref, struct usb_storage, kref);
    usb_put_intf(storage->intf);
    kfree(storage);
}

/** @brief Release an interface binding or disk reference after its last operation. */
void usb_stor_put(struct usb_storage *storage)
{
    kref_put(&storage->kref, usb_stor_release);
}

static int usb_stor_scan(struct usb_storage *storage)
{
    struct usb_device *device = storage->device;
    u8 max_lun = 0;
    int rc = usb_control_msg(device, usb_rcvctrlpipe(device, 0), 0xfe,
                         USB_DIR_IN | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
                         0, storage->interface_number, &max_lun, 1, USB_CTRL_GET_TIMEOUT);
    if (rc == -EPIPE || rc == 0) max_lun = 0;
    else if (rc < 0) return rc;
    else if (rc != 1 || max_lun >= USB_STORAGE_MAX_LUNS) return -EPROTO;
    int first=0; unsigned found=0;
    for(unsigned i=0;i<=(unsigned)max_lun;++i) {
        bool fatal=false;
        rc=usb_scsi_probe_lun(storage,(uint8_t)i,&fatal);
        if(storage->broken)return -EIO;
        if(fatal)return rc;
        if(!rc) { ++found; continue; }
        if(!first)first=rc;
        if(rc!=-ENOMEDIUM && rc!=-EAGAIN && rc!=-EOPNOTSUPP && rc!=-ENODEV)
            return rc;
        if(usb_storage_gone(storage))return -ENODEV;
    }
    return found ? 0 : (first ? first : -ENODEV);
}

static void usb_stor_disconnect(struct usb_interface *intf)
{
    struct usb_storage *storage = usb_get_intfdata(intf);
    usb_set_intfdata(intf, NULL);
    __atomic_store_n(&storage->detached, true, __ATOMIC_RELEASE);
    for (unsigned int i = 0; i < USB_STORAGE_MAX_LUNS; ++i) {
        struct usb_storage_lun *lun = &storage->luns[i];
        if (!lun->disk) continue;
        del_gendisk(lun->disk);
        put_disk(lun->disk);
        lun->disk = NULL;
    }
    usb_stor_put(storage);
}

static int storage_probe(struct usb_interface *intf, const struct usb_device_id *id)
{
    (void)id;
    struct usb_device *udev = interface_to_usbdev(intf);
    struct usb_endpoint_descriptor *in, *out;
    int ret = usb_find_common_endpoints(intf->cur_altsetting, &in, &out, NULL, NULL);
    if (ret) return ret;
    struct usb_storage *storage = kzalloc(sizeof(*storage), GFP_KERNEL);
    if (!storage) return -ENOMEM;
    kref_init(&storage->kref);
    storage->intf = usb_get_intf(intf);
    storage->device = udev;
    storage->interface_number = intf->cur_altsetting->desc.bInterfaceNumber;
    storage->pipe_in = usb_rcvbulkpipe(udev, usb_endpoint_num(in));
    storage->pipe_out = usb_sndbulkpipe(udev, usb_endpoint_num(out));
    usb_set_intfdata(intf, storage);
    ret = usb_stor_scan(storage);
    if (ret) usb_stor_disconnect(intf);
    return ret;
}

static const struct usb_device_id usb_storage_usb_ids[] = {
    { USB_INTERFACE_INFO(USB_CLASS_MASS_STORAGE, 0x06, 0x50) },
    { }
};
MODULE_DEVICE_TABLE(usb, usb_storage_usb_ids);

static struct usb_driver usb_storage_driver = {
    .name = "usb-storage",
    .id_table = usb_storage_usb_ids,
    .probe = storage_probe,
    .disconnect = usb_stor_disconnect,
};
module_usb_driver(usb_storage_driver);
MODULE_LICENSE("Apache-2.0");
MODULE_DESCRIPTION("USB mass storage bulk-only transport");
