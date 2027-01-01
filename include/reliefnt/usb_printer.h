/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_USB_PRINTER_H
#define RELIEFNT_USB_PRINTER_H

#include <reliefnt/storage.h>
#include <reliefnt/usb_device.h>

#define USB_PRINTER_MAX_DEVICES 16u

struct usb_printer;

/** @brief Bind one configured USB Printer Class interface to a Linux usblp node.
 * @param device Stable configured USB device owned by its host controller.
 * @param interface_number Printer interface number.
 * @param in Optional bulk-IN endpoint for bidirectional interfaces.
 * @param out Required bulk-OUT endpoint.
 * @param result Empty output receiving class state on success.
 * @return Zero or negative errno. No registry lock spans host I/O or callbacks.
 */
int usb_printer_probe(struct usb_device *device, uint8_t interface_number,
                      struct usb_endpoint in, struct usb_endpoint out,
                      struct usb_printer **result);

/** @brief Hide a removed printer and stop new opens, retaining open users.
 * @param printer Class state, nullable.
 * @return Zero when idle and unpublished, or -EBUSY while an open file remains.
 */
int usb_printer_disconnect(struct usb_printer *printer);

/** @brief Free class state after successful disconnect and file drain. */
void usb_printer_release(struct usb_printer *printer);

/** @brief Resolve an active lpN basename in the synthetic /dev/usb directory.
 * @param name Basename including the lp prefix.
 * @param out Optional output receiving a copied node identity.
 * @return Zero or -ENOENT/-EINVAL. Execution-owned metadata lookup.
 */
int usb_printer_devfs_lookup(const char *name, struct storage_node *out);

/** @brief Enumerate active lpN device nodes in ascending minor order.
 * @param cursor In/out index, initially zero.
 * @param entry Required directory entry output.
 * @return One entry, zero at end, or a negative errno.
 */
int usb_printer_devfs_readdir(uint64_t *cursor, struct reliefos_dir_entry *entry);

#endif
