#ifndef RELIEFOS_UAPI_LINUX_INPUT_H
#define RELIEFOS_UAPI_LINUX_INPUT_H

#include <stdint.h>
#include <linux/ioctl.h>
#include <linux/input-event-codes.h>

/* Linux evdev event layout for the supported x86_64 ABI. */
struct input_event {
    union {
        struct { int64_t time_sec, time_usec; };
        struct { int64_t tv_sec, tv_usec; } time;
    };
    uint16_t type;
    uint16_t code;
    int32_t value;
};

struct input_id {
    uint16_t bustype;
    uint16_t vendor;
    uint16_t product;
    uint16_t version;
};

struct input_absinfo {
    int32_t value;
    int32_t minimum;
    int32_t maximum;
    int32_t fuzz;
    int32_t flat;
    int32_t resolution;
};

#define input_event_sec time.tv_sec
#define input_event_usec time.tv_usec
#define EV_VERSION 0x010001
#define BUS_USB 0x03
#define BUS_I8042 0x11
#define BUS_I2C 0x18
#define MT_TOOL_FINGER 0
#define MT_TOOL_PEN 1
#define MT_TOOL_PALM 2
#define MT_TOOL_DIAL 10
#define MT_TOOL_MAX 15
#define FF_MAX 0x7f
#define FF_CNT (FF_MAX + 1)

#define EVIOCGREP _IOR('E', 0x03, unsigned int[2])
#define EVIOCSREP _IOW('E', 0x03, unsigned int[2])
#define EVIOCGUNIQ(len) _IOC(_IOC_READ, 'E', 0x08, (len))
#define EVIOCGSND(len) _IOC(_IOC_READ, 'E', 0x1a, (len))
#define EVIOCGSW(len) _IOC(_IOC_READ, 'E', 0x1b, (len))
#define EVIOCGVERSION _IOR('E', 0x01, int)
#define EVIOCGLED(len) _IOC(_IOC_READ, 'E', 0x19, (len))
#define EVIOCGID _IOR('E', 0x02, struct input_id)
#define EVIOCGNAME(len) _IOC(_IOC_READ, 'E', 0x06, (len))
#define EVIOCGPHYS(len) _IOC(_IOC_READ, 'E', 0x07, (len))
#define EVIOCGPROP(len) _IOC(_IOC_READ, 'E', 0x09, (len))
#define EVIOCGMTSLOTS(len) _IOC(_IOC_READ, 'E', 0x0a, (len))
#define EVIOCGBIT(ev, len) _IOC(_IOC_READ, 'E', 0x20 + (ev), (len))
#define EVIOCGKEY(len) _IOC(_IOC_READ, 'E', 0x18, (len))
#define EVIOCGABS(axis) _IOR('E', 0x40 + (axis), struct input_absinfo)
#define EVIOCGRAB _IOW('E', 0x90, int)
#define EVIOCREVOKE _IOW('E', 0x91, int)

#endif
