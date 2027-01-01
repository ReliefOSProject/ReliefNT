/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/array_size.h>
#include "../../drivers/hid/i2c-hid/i2c-hid-core.c"

#define FINGER_DESCRIPTOR \
    0x05,0x0d, 0x09,0x22, 0xa1,0x02, 0xa4, \
    0x09,0x42, 0x09,0x47, 0x15,0x00, 0x25,0x01, 0x75,0x01, 0x95,0x02, 0x81,0x02, \
    0x95,0x06, 0x81,0x03, \
    0x09,0x51, 0x25,0x0f, 0x75,0x08, 0x95,0x01, 0x81,0x02, \
    0x05,0x01, 0x09,0x30, 0x26,0xff,0x0f, 0x35,0x00, 0x46,0x4c,0x04, \
    0x55,0x0e, 0x65,0x11, 0x75,0x10, 0x81,0x02, \
    0x09,0x31, 0x46,0x58,0x02, 0x81,0x02, 0xb4, 0xc0

/* Two contacts per report, four contacts per hybrid frame. The non-touchpad
 * application and the feature Report IDs exercise separate HID bit offsets. */
static const uint8_t descriptor[] = {
    0x05,0x01, 0x09,0x02, 0xa1,0x01, 0x85,0x01,
    0x09,0x30, 0x75,0x08, 0x95,0x01, 0x81,0x06, 0xc0,
    0x05,0x0d, 0x09,0x05, 0xa1,0x01, 0x85,0x05,
    FINGER_DESCRIPTOR, FINGER_DESCRIPTOR,
    0x09,0x54, 0x15,0x00, 0x25,0x04, 0x75,0x08, 0x95,0x01, 0x81,0x02,
    0x09,0x56, 0x26,0xff,0x7f, 0x75,0x10, 0x81,0x02,
    0x05,0x09, 0x19,0x01, 0x29,0x01, 0x25,0x01, 0x75,0x01, 0x81,0x02,
    0x75,0x07, 0x81,0x03,
    0x05,0x0d, 0x85,0x13, 0x09,0x55, 0x09,0x59, 0x25,0x04,
    0x75,0x08, 0x95,0x02, 0xb1,0x02, 0xc0,
    0x09,0x0e, 0xa1,0x01, 0x85,0x21, 0x09,0x52, 0x09,0x53, 0x25,0x0f,
    0x75,0x04, 0x95,0x02, 0xb1,0x02, 0xc0,
};

static const uint8_t hid_descriptor[30] = {
    30,0, 0,1, sizeof(descriptor) & 0xff, sizeof(descriptor) >> 8, 0x22,0,
    0x23,0, 19,0, 0,0, 0,0, 0x24,0, 0x25,0, 0xcb,0x06, 0x92,0x7e, 0x01,0,
};

struct transaction {
    const u8 *out;
    const u8 *in;
    size_t out_len;
    size_t in_len;
    int error;
};

static const struct transaction *pending;
static size_t remaining;
static struct i2c_hid transport;
static struct i2c_adapter adapter;
static struct i2c_client client = {.adapter = &adapter, .addr = 0x2c};
static struct hid_device hid = {.driver_data = &client};
static u8 input[19];
static bool acknowledge_reset;
static unsigned int reports;
static bool input_locked, recovery_queued;
static unsigned long recovery_delay;
static unsigned int recovery_calls, recovery_warnings;
static int recovery_error;
struct workqueue_struct *system_wq;

#define WRITE(bytes) {.out = bytes, .out_len = sizeof(bytes)}
#define READ(bytes) {.in = bytes, .in_len = sizeof(bytes)}
#define EXCHANGE(out_bytes, in_bytes) \
    {.out = out_bytes, .out_len = sizeof(out_bytes), .in = in_bytes, .in_len = sizeof(in_bytes)}
#define SCRIPT(sequence) do { pending = sequence; remaining = ARRAY_SIZE(sequence); } while (0)

int i2c_transfer(struct i2c_adapter *bus, struct i2c_msg *msgs, int count)
{
    assert(bus == &adapter && remaining);
    const struct transaction *step = pending++;
    --remaining;
    assert(count == (step->out_len != 0) + (step->in_len != 0));
    for (int i = 0; i < count; ++i)
        assert(msgs[i].addr == 0x2c);
    if (step->out_len) {
        assert(!msgs[0].flags && msgs[0].len == step->out_len);
        assert(!memcmp(msgs[0].buf, step->out, step->out_len));
    }
    if (step->in_len) {
        struct i2c_msg *read = &msgs[count - 1];
        assert(read->flags == I2C_M_RD && read->len == step->in_len);
        memcpy(read->buf, step->in, step->in_len);
    }
    return step->error ? step->error : count;
}

void *kernel_malloc(size_t size) { return malloc(size); }
void kernel_free(void *ptr) { free(ptr); }

void mutex_lock(struct mutex *lock)
{
    if (lock == &transport.input_lock) {
        assert(!input_locked);
        input_locked = true;
    } else {
        assert(lock == &transport.reset_lock);
    }
}

void mutex_unlock(struct mutex *lock)
{
    if (lock == &transport.input_lock) {
        assert(input_locked);
        input_locked = false;
    } else {
        assert(lock == &transport.reset_lock);
    }
}

bool queue_delayed_work_on(int cpu, struct workqueue_struct *wq, struct delayed_work *work,
                           unsigned long delay)
{
    assert(cpu == WORK_CPU_UNBOUND && wq == system_wq);
    assert(work == &transport.recovery_work && input_locked && !recovery_queued);
    recovery_queued = true;
    recovery_delay = delay;
    return true;
}

bool cancel_delayed_work_sync(struct delayed_work *work)
{
    assert(work == &transport.recovery_work && !input_locked);
    bool pending = recovery_queued;
    recovery_queued = false;
    return pending;
}

int hid_reset_resume(struct hid_device *device)
{
    assert(device == &hid && input_locked);
    ++recovery_calls;
    return recovery_error;
}

int dev_err_probe(const struct device *dev, int err, const char *fmt, ...)
{
    assert(dev == &client.dev && fmt && err < 0);
    return err;
}

void _dev_warn(const struct device *dev, const char *fmt, ...)
{
    assert(dev == &client.dev && strstr(fmt, "reset recovery failed"));
    ++recovery_warnings;
}

void msleep(unsigned int ms) { assert(ms == 60); }
void complete(struct completion *done) { ++done->done; }

unsigned long wait_for_completion_timeout(struct completion *done, unsigned long timeout)
{
    assert(done == &transport.wait && timeout == msecs_to_jiffies(1000));
    if (acknowledge_reset) {
        assert(i2c_hid_irq(0, &transport) == IRQ_HANDLED);
        assert(done->done == 1);
    }
    return done->done;
}

int hid_parse_report(struct hid_device *device, const u8 *bytes, unsigned int size)
{
    assert(device == &hid && size == sizeof(descriptor));
    assert(!memcmp(bytes, descriptor, size));
    return 0;
}

int hid_input_report(struct hid_device *device, enum hid_report_type type, u8 *data,
                     u32 size, int interrupt)
{
    static const u8 expected[] = {5, 0xaa, 0x55};
    assert(device == &hid && type == HID_INPUT_REPORT && interrupt);
    assert(size == sizeof(expected) && !memcmp(data, expected, size));
    ++reports;
    return 0;
}

static void check_reset_and_descriptor(void)
{
    static const u8 read_hid[] = {0x20, 0};
    static const u8 power[] = {0x24, 0, 0, 8};
    static const u8 sleep[] = {0x24, 0, 1, 8};
    static const u8 reset[] = {0x24, 0, 0, 1};
    static const u8 ack[sizeof(input)] = {0};
    static const u8 read_report[] = {0x22, 0};
    static const struct transaction success[] = {
        EXCHANGE(read_hid, hid_descriptor), WRITE(power), WRITE(reset),
        READ(ack), WRITE(power), EXCHANGE(read_report, descriptor),
    };
    static const struct transaction timeout[] = {WRITE(power), WRITE(reset), WRITE(sleep)};

    SCRIPT(success);
    assert(!i2c_hid_fetch_hid_descriptor(&transport));
    assert(transport.bufsize == sizeof(input));
    assert(le16_to_cpu(transport.hdesc.wVendorID) == 0x06cb);
    assert(le16_to_cpu(transport.hdesc.wProductID) == 0x7e92);
    acknowledge_reset = true;
    assert(!i2c_hid_parse(&hid) && !remaining);
    assert(!test_bit(I2C_HID_RESET_PENDING, &transport.flags));

    SCRIPT(timeout);
    acknowledge_reset = false;
    assert(i2c_hid_parse(&hid) == -ETIMEDOUT && !remaining);
    assert(!test_bit(I2C_HID_RESET_PENDING, &transport.flags));
}

static void check_feature_and_input_reports(void)
{
    static const u8 get_mode[] = {0x24, 0, 0x3f, 2, 0x21, 0x25, 0};
    static const u8 set_mode[] = {0x24, 0, 0x3f, 3, 0x21, 0x25, 0, 4, 0, 0x21, 3};
    static const u8 mode_response[] = {4, 0, 0x21, 0};
    static const u8 invalid_response[] = {5, 0, 0x21, 0};
    static const u8 report[sizeof(input)] = {5, 0, 5, 0xaa, 0x55};
    static const u8 invalid_report[sizeof(input)] = {20, 0};
    static const struct transaction transfers[] = {
        EXCHANGE(get_mode, mode_response), WRITE(set_mode),
        EXCHANGE(get_mode, invalid_response), READ(report), READ(report), READ(invalid_report),
        {.out = set_mode, .out_len = sizeof(set_mode), .error = -ETIMEDOUT},
    };
    u8 mode[2] = {0x21, 0};

    SCRIPT(transfers);
    assert(i2c_hid_raw_request(&hid, 0x21, mode, sizeof(mode), HID_FEATURE_REPORT, HID_REQ_GET_REPORT) == 2);
    assert(mode[0] == 0x21 && mode[1] == 0);
    mode[1] = 3;
    assert(i2c_hid_raw_request(&hid, 0x21, mode, sizeof(mode), HID_FEATURE_REPORT, HID_REQ_SET_REPORT) == 2);
    assert(i2c_hid_get_report(&transport, HID_FEATURE_REPORT, 0x21, mode, sizeof(mode)) == -EPROTO);
    assert(!i2c_hid_get_input(&transport) && reports == 0);
    assert(!i2c_hid_open(&hid));
    assert(!i2c_hid_get_input(&transport) && reports == 1);
    assert(i2c_hid_get_input(&transport) == -EPROTO && reports == 1);
    i2c_hid_close(&hid);
    assert(i2c_hid_raw_request(&hid, 0x21, mode, sizeof(mode), HID_FEATURE_REPORT, HID_REQ_SET_REPORT) == -ETIMEDOUT);
    assert(!remaining);
}

static void run_recovery(unsigned int delay)
{
    assert(recovery_queued && recovery_delay == msecs_to_jiffies(delay));
    recovery_queued = false;
    i2c_hid_recover(&transport.recovery_work.work);
}

static void check_runtime_recovery(void)
{
    static const u8 reset[sizeof(input)] = {0};
    static const u8 report[sizeof(input)] = {5, 0, 5, 0xaa, 0x55};
    static const struct transaction spontaneous[] = {
        READ(reset), READ(reset), READ(report), READ(report),
    };
    static const struct transaction unplugged[] = {
        {.in = report, .in_len = sizeof(report), .error = -ETIMEDOUT},
        READ(reset),
    };
    unsigned int before = reports;
    transport.ready = true;
    assert(!i2c_hid_open(&hid));

    SCRIPT(spontaneous);
    assert(i2c_hid_irq(0, &transport) == IRQ_HANDLED);
    assert(i2c_hid_irq(0, &transport) == IRQ_HANDLED);
    assert(i2c_hid_irq(0, &transport) == IRQ_HANDLED && reports == before);
    recovery_error = -ETIMEDOUT;
    run_recovery(0);
    assert(recovery_calls == 1 && transport.recovering);
    recovery_error = 0;
    run_recovery(100);
    assert(recovery_calls == 2 && !transport.recovering && !recovery_queued);
    assert(i2c_hid_irq(0, &transport) == IRQ_HANDLED && reports == before + 1);
    assert(!remaining);

    SCRIPT(unplugged);
    assert(i2c_hid_irq(0, &transport) == IRQ_HANDLED);
    recovery_error = -ETIMEDOUT;
    run_recovery(100);
    run_recovery(100);
    run_recovery(200);
    run_recovery(400);
    run_recovery(800);
    assert(recovery_calls == 7 && recovery_warnings == 1);
    assert(!transport.recovering && !recovery_queued);

    assert(i2c_hid_irq(0, &transport) == IRQ_HANDLED && recovery_queued);
    i2c_hid_cancel_recovery(&transport);
    assert(!transport.ready && !recovery_queued && !remaining);
    i2c_hid_close(&hid);
}

int main(void)
{
    transport = (struct i2c_hid){
        .client = &client, .hid = &hid, .wHIDDescRegister = 0x20, .inbuf = input,
    };
    i2c_set_clientdata(&client, &transport);
    check_reset_and_descriptor();
    check_feature_and_input_reports();
    check_runtime_recovery();
    puts("I2C HID descriptor, reset, feature transfer, IRQ input and recovery passed");
}
