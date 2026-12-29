/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_PCI_IDS_H
#define RELIEFNT_LINUX_PCI_IDS_H

/* PCI-SIG storage class codes. The 24-bit forms include the programming interface. */
#define PCI_BASE_CLASS_STORAGE       0x01
#define PCI_CLASS_STORAGE_SCSI       0x0100
#define PCI_CLASS_STORAGE_IDE        0x0101
#define PCI_CLASS_STORAGE_FLOPPY     0x0102
#define PCI_CLASS_STORAGE_IPI        0x0103
#define PCI_CLASS_STORAGE_RAID       0x0104
#define PCI_CLASS_STORAGE_SATA       0x0106
#define PCI_CLASS_STORAGE_SATA_AHCI  0x010601
#define PCI_CLASS_STORAGE_SAS        0x0107
#define PCI_CLASS_STORAGE_EXPRESS    0x010802
#define PCI_CLASS_STORAGE_OTHER      0x0180

#endif
