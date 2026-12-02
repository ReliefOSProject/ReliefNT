ReliefNT user/kernel boundary
============================

linux/ declares the native x86-64 Linux wire ABI; reliefos/ owns project
extensions. Neither i386 nor x32 is included. A syscall number declaration
does not implement a call. Export only the headers_install whitelist.

Private task state, pointers and helpers remain under include/reliefnt.
Public structures, ioctl values, sizes and flags must match the implemented
wire contract. Never patch libc constants to conceal a divergent kernel.
Declarations, host compilation and guest behavior are separate checks.

The glibc runtime uses /lib64/ld-linux-x86-64.so.2 and libreliefos.so.2.
Applications use the native Linux ABI and the exported ReliefOS headers.

UID/GID and Linux mode bits are independent of desktop roles. O_CREAT/mkdir
mode zero means no permissions. Accounts use passwd/shadow/group/gshadow and
PAM; populated retired private account stores are not silently converted.
See Documentation/userspace-api/abi.rst and descriptors.rst in this repository.
