====================
USB Printer Class
====================

ReliefNT binds alternate-zero USB Printer Class 1.0/1.1 interfaces with
subclass 1 and protocol 1 (unidirectional) or 2 (bidirectional). The bulk-OUT
endpoint is required. Protocol 2 also requires a bulk-IN endpoint. Interfaces
are published with Linux usblp device numbering, using character major 180 and
minors 0 through 15 at ``/dev/usb/lpN``. The current character interface is
intended for the CUPS byte-stream backend.

Writes preserve POSIX byte-count behavior. A zero-length write returns zero,
short transfers return the accepted byte count, and errors after partial output
return that count. Nonblocking descriptors report ``EAGAIN`` when the USB host
or printer interface is busy. Blocking operations retry transient host
contention and return ``EINTR`` when an unblocked signal is pending. A removed
device returns ``ENODEV`` to new and existing file descriptions. Device nodes
disappear during deferred device inventory refresh, and state remains allocated
until open files close.

The implementation does not include USBDEVFS, IEEE 1284.4, alternate-setting
selection, status ioctls, or model-specific rendering. Reads are available only
for bidirectional interfaces. ReliefOS supplies a CUPS backend for the
byte-stream interface. Printing over a USB printer needs a matching CUPS model
or PPD. Network IPP Everywhere and DNS-SD discovery are provided by the
ReliefOS CUPS and Avahi packages.

Host regressions are in ``tools/test_usb_printer.py`` and the xHCI class and
lifecycle suites. No physical printer or VMware USB printer pass-through has
been validated.
