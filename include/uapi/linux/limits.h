#ifndef RELIEFOS_UAPI_LINUX_LIMITS_H
#define RELIEFOS_UAPI_LINUX_LIMITS_H

/* Linux v6.12 include/uapi/linux/limits.h, native pathname bounds. */
#ifndef NAME_MAX
#define NAME_MAX 255
#endif
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#define LINUX_NAME_MAX NAME_MAX
#define LINUX_PATH_MAX PATH_MAX

#endif
