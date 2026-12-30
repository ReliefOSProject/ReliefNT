#ifndef RELIEFOS_UAPI_PRCTL_H
#define RELIEFOS_UAPI_PRCTL_H

/* linuxuname selector. Linux personality values remain unchanged.
 * SET takes 0 (native) or 1 (Linux) in arg2; arg3..arg5 must be zero.
 * The calling task's uname sysname selection is copied by fork/clone and
 * preserved by exec. It changes no other uname fields or kernel interfaces.
 * No privilege is required; changing one task never changes another task.
 */
#define RELIEFOS_PR_SET_UNAME_LINUX 0x52550001

#endif
