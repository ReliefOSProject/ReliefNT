/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_I2C_H
#define RELIEFNT_LINUX_I2C_H
#include <linux/acpi.h>
#include <linux/bitmap.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/rtmutex.h>
#include <linux/uuid.h>
#include <uapi/linux/i2c.h>
#include <linux/bits.h>
#ifndef __KERNEL__
typedef unsigned long kernel_ulong_t;
#endif
#include <linux/mod_devicetable.h>

struct i2c_adapter;
struct i2c_client;

#define I2C_MAX_STANDARD_MODE_FREQ 100000
#define I2C_MAX_FAST_MODE_FREQ 400000
#define I2C_MAX_FAST_MODE_PLUS_FREQ 1000000
#define I2C_MAX_TURBO_MODE_FREQ 1400000
#define I2C_MAX_HIGH_SPEED_MODE_FREQ 3400000
#define I2C_MAX_ULTRA_FAST_MODE_FREQ 5000000

struct i2c_timings {
    u32 bus_freq_hz, scl_rise_ns, scl_fall_ns, scl_int_delay_ns;
    u32 sda_fall_ns, sda_hold_ns, digital_filter_width_ns, analog_filter_cutoff_freq_hz;
};

#define I2C_AQ_COMB BIT(0)
#define I2C_AQ_COMB_WRITE_FIRST BIT(1)
#define I2C_AQ_COMB_READ_SECOND BIT(2)
#define I2C_AQ_COMB_SAME_ADDR BIT(3)
#define I2C_AQ_COMB_WRITE_THEN_READ (I2C_AQ_COMB | I2C_AQ_COMB_WRITE_FIRST | \
                                     I2C_AQ_COMB_READ_SECOND | I2C_AQ_COMB_SAME_ADDR)
#define I2C_AQ_NO_CLK_STRETCH BIT(4)
#define I2C_AQ_NO_ZERO_LEN_READ BIT(5)
#define I2C_AQ_NO_ZERO_LEN_WRITE BIT(6)
#define I2C_AQ_NO_ZERO_LEN (I2C_AQ_NO_ZERO_LEN_READ | I2C_AQ_NO_ZERO_LEN_WRITE)
#define I2C_AQ_NO_REP_START BIT(7)
struct i2c_adapter_quirks {
    u64 flags;
    int max_num_msgs;
    u16 max_write_len, max_read_len;
    u16 max_comb_1st_msg_len, max_comb_2nd_msg_len;
};
struct i2c_lock_operations {
    void (*lock_bus)(struct i2c_adapter *, unsigned int);
    int (*trylock_bus)(struct i2c_adapter *, unsigned int);
    void (*unlock_bus)(struct i2c_adapter *, unsigned int);
};
struct i2c_algorithm {
    union {
        int (*xfer)(struct i2c_adapter *adap, struct i2c_msg *msgs, int num);
        int (*master_xfer)(struct i2c_adapter *adap, struct i2c_msg *msgs, int num);
    };
    union {
        int (*xfer_atomic)(struct i2c_adapter *, struct i2c_msg *, int);
        int (*master_xfer_atomic)(struct i2c_adapter *, struct i2c_msg *, int);
    };
    int (*smbus_xfer)(struct i2c_adapter *, u16, unsigned short, char, u8, int,
                      union i2c_smbus_data *);
    int (*smbus_xfer_atomic)(struct i2c_adapter *, u16, unsigned short, char, u8, int,
                             union i2c_smbus_data *);
    u32 (*functionality)(struct i2c_adapter *adap);
};

struct i2c_adapter {
    struct module *owner;
    unsigned int class;
    const struct i2c_algorithm *algo;
    void *algo_data;
    const struct i2c_lock_operations *lock_ops;
    struct rt_mutex bus_lock, mux_lock;
    int timeout, retries;
    struct device dev;
    unsigned long locked_flags;
    int nr;
    char name[48];
    struct completion dev_released;
    struct mutex userspace_clients_lock;
    struct list_head userspace_clients;
    struct i2c_bus_recovery_info *bus_recovery_info;
    const struct i2c_adapter_quirks *quirks;
    struct irq_domain *host_notify_domain;
    struct regulator *bus_regulator;
    struct dentry *debugfs;
    DECLARE_BITMAP(addrs_in_instantiation, 1 << 7);
};

#define I2C_ALF_IS_SUSPENDED 0
#define I2C_ALF_SUSPEND_REPORTED 1
#define I2C_LOCK_ROOT_ADAPTER BIT(0)
#define I2C_LOCK_SEGMENT BIT(1)
static inline void i2c_lock_bus(struct i2c_adapter *adap, unsigned int flags)
{
    adap->lock_ops->lock_bus(adap, flags);
}
static inline int i2c_trylock_bus(struct i2c_adapter *adap, unsigned int flags)
{
    return adap->lock_ops->trylock_bus(adap, flags);
}
static inline void i2c_unlock_bus(struct i2c_adapter *adap, unsigned int flags)
{
    adap->lock_ops->unlock_bus(adap, flags);
}
static inline void i2c_mark_adapter_suspended(struct i2c_adapter *adap)
{
    i2c_lock_bus(adap, I2C_LOCK_ROOT_ADAPTER);
    set_bit(I2C_ALF_IS_SUSPENDED, &adap->locked_flags);
    i2c_unlock_bus(adap, I2C_LOCK_ROOT_ADAPTER);
}
static inline void i2c_mark_adapter_resumed(struct i2c_adapter *adap)
{
    i2c_lock_bus(adap, I2C_LOCK_ROOT_ADAPTER);
    clear_bit(I2C_ALF_IS_SUSPENDED, &adap->locked_flags);
    clear_bit(I2C_ALF_SUSPEND_REPORTED, &adap->locked_flags);
    i2c_unlock_bus(adap, I2C_LOCK_ROOT_ADAPTER);
}

#define I2C_CLASS_HWMON BIT(0)
#define I2C_CLASS_DEPRECATED BIT(8)
#define I2C_CLIENT_SLAVE 0x20
#define I2C_CLIENT_HOST_NOTIFY 0x40
#define I2C_CLIENT_WAKE 0x80
#define I2C_CLIENT_SCCB 0x9000
#define I2C_CLIENT_TEN 0x10
#define I2C_CLIENT_PEC 0x04
struct i2c_client {
    unsigned short flags, addr;
    char name[I2C_NAME_SIZE];
    struct i2c_adapter *adapter;
    struct device dev;
    int init_irq, irq;
    struct list_head detected;
    void *devres_group_id;
};

struct i2c_board_info {
    char type[I2C_NAME_SIZE];
    unsigned short flags, addr;
    const char *dev_name;
    void *platform_data;
    struct device_node *of_node;
    struct fwnode_handle *fwnode;
    const struct software_node *swnode;
    const struct resource *resources;
    unsigned int num_resources;
    int irq;
};
#define I2C_BOARD_INFO(dev_type, dev_addr) .type = dev_type, .addr = (dev_addr)
enum i2c_driver_flags { I2C_DRV_ACPI_WAIVE_D0_PROBE = BIT(0) };
#ifdef CONFIG_ACPI
bool i2c_acpi_waive_d0_probe(struct device *dev);
#else
static inline bool i2c_acpi_waive_d0_probe(struct device *dev) { (void)dev; return false; }
#endif

struct i2c_driver {
    unsigned int class;
    int (*probe)(struct i2c_client *client);
    void (*remove)(struct i2c_client *client);
    void (*shutdown)(struct i2c_client *client);
    struct device_driver driver;
    const struct i2c_device_id *id_table;
    u32 flags;
};

extern const struct bus_type i2c_bus_type;
extern const struct device_type i2c_adapter_type, i2c_client_type;
#define to_i2c_adapter(d) container_of(d, struct i2c_adapter, dev)
#define to_i2c_client(d) container_of(d, struct i2c_client, dev)
#define to_i2c_driver(d) container_of(d, struct i2c_driver, driver)
static inline void *i2c_get_adapdata(const struct i2c_adapter *adap)
{
    return dev_get_drvdata(&adap->dev);
}
static inline void i2c_set_adapdata(struct i2c_adapter *adap, void *data)
{
    dev_set_drvdata(&adap->dev, data);
}
static inline void *i2c_get_clientdata(const struct i2c_client *client)
{
    return dev_get_drvdata(&client->dev);
}
static inline void i2c_set_clientdata(struct i2c_client *client, void *data)
{
    dev_set_drvdata(&client->dev, data);
}
static inline u32 i2c_get_functionality(struct i2c_adapter *adap)
{
    return adap->algo->functionality(adap);
}
static inline int i2c_check_functionality(struct i2c_adapter *adap, u32 mask)
{
    return (mask & i2c_get_functionality(adap)) == mask;
}
struct i2c_adapter *i2c_verify_adapter(struct device *dev);
static inline struct i2c_adapter *i2c_parent_is_i2c_adapter(const struct i2c_adapter *adap)
{
    return adap->dev.parent ? i2c_verify_adapter(adap->dev.parent) : NULL;
}
struct i2c_client *i2c_verify_client(struct device *dev);
const void *i2c_get_match_data(const struct i2c_client *client);
void i2c_parse_fw_timings(struct device *dev, struct i2c_timings *timings, bool use_defaults);
#ifdef CONFIG_ACPI
bool i2c_acpi_get_i2c_resource(struct acpi_resource *res, struct acpi_resource_i2c_serialbus **sb);
int i2c_acpi_client_count(struct acpi_device *adev);
u32 i2c_acpi_find_bus_speed(struct device *dev);
struct i2c_adapter *i2c_acpi_find_adapter_by_handle(acpi_handle handle);
struct i2c_client *i2c_acpi_new_device_by_fwnode(struct fwnode_handle *fwnode, int index,
                                                 struct i2c_board_info *info);
#else
static inline u32 i2c_acpi_find_bus_speed(struct device *dev) { (void)dev; return 0; }
#endif
int devm_i2c_add_adapter(struct device *dev, struct i2c_adapter *adap);
int i2c_add_adapter(struct i2c_adapter *adap);
int i2c_add_numbered_adapter(struct i2c_adapter *adap);
int i2c_handle_smbus_host_notify(struct i2c_adapter *adap, unsigned short addr);
int i2c_for_each_dev(void *data, int (*fn)(struct device *, void *));
void i2c_del_adapter(struct i2c_adapter *adap);
struct i2c_adapter *i2c_get_adapter(int nr);
void i2c_put_adapter(struct i2c_adapter *adap);
struct i2c_client *i2c_new_client_device(struct i2c_adapter *adap,
                                          const struct i2c_board_info *info);
void i2c_unregister_device(struct i2c_client *client);
const struct i2c_device_id *i2c_match_id(const struct i2c_device_id *ids,
                                         const struct i2c_client *client);
const struct i2c_device_id *i2c_client_get_device_id(const struct i2c_client *client);
int i2c_register_driver(struct module *owner, struct i2c_driver *drv);
void i2c_del_driver(struct i2c_driver *drv);
#define i2c_add_driver(drv) i2c_register_driver(THIS_MODULE, drv)
#define module_i2c_driver(drv) module_driver(drv, i2c_add_driver, i2c_del_driver)
static inline int i2c_adapter_id(struct i2c_adapter *adap) { return adap->nr; }
static inline u8 i2c_8bit_addr_from_msg(const struct i2c_msg *msg)
{
    return (msg->addr << 1) | !!(msg->flags & I2C_M_RD);
}
u8 *i2c_get_dma_safe_msg_buf(struct i2c_msg *msg, unsigned int threshold);
void i2c_put_dma_safe_msg_buf(u8 *buf, struct i2c_msg *msg, bool xferred);
s32 i2c_smbus_xfer(struct i2c_adapter *adap, u16 addr, unsigned short flags, char rw,
                   u8 command, int protocol, union i2c_smbus_data *data);
s32 __i2c_smbus_xfer(struct i2c_adapter *adap, u16 addr, unsigned short flags, char rw,
                     u8 command, int protocol, union i2c_smbus_data *data);
u8 i2c_smbus_pec(u8 crc, u8 *p, size_t count);
s32 i2c_smbus_read_byte(const struct i2c_client *client);
s32 i2c_smbus_write_byte(const struct i2c_client *client, u8 value);
s32 i2c_smbus_read_byte_data(const struct i2c_client *client, u8 cmd);
s32 i2c_smbus_write_byte_data(const struct i2c_client *client, u8 cmd, u8 value);
s32 i2c_smbus_read_word_data(const struct i2c_client *client, u8 cmd);
s32 i2c_smbus_write_word_data(const struct i2c_client *client, u8 cmd, u16 value);
static inline s32 i2c_smbus_read_word_swapped(const struct i2c_client *client, u8 cmd)
{
    int value = i2c_smbus_read_word_data(client, cmd);
    return value < 0 ? value : __builtin_bswap16(value);
}
static inline s32 i2c_smbus_write_word_swapped(const struct i2c_client *client, u8 cmd, u16 value)
{
    return i2c_smbus_write_word_data(client, cmd, __builtin_bswap16(value));
}
s32 i2c_smbus_read_block_data(const struct i2c_client *client, u8 cmd, u8 *data);
s32 i2c_smbus_write_block_data(const struct i2c_client *client, u8 cmd, u8 count, const u8 *data);
s32 i2c_smbus_read_i2c_block_data(const struct i2c_client *client, u8 cmd, u8 count, u8 *data);
s32 i2c_smbus_write_i2c_block_data(const struct i2c_client *client, u8 cmd, u8 count, const u8 *data);
s32 i2c_smbus_read_i2c_block_data_or_emulated(const struct i2c_client *client,
                                              u8 cmd, u8 count, u8 *data);
int __i2c_transfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int num);
int i2c_transfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int num);
int i2c_transfer_buffer_flags(const struct i2c_client *client, char *buf, int count, u16 flags);
static inline int i2c_master_send(const struct i2c_client *client, const char *buf, int count)
{
    return i2c_transfer_buffer_flags(client, (char *)buf, count, 0);
}
static inline int i2c_master_send_dmasafe(const struct i2c_client *client, const char *buf, int count)
{
    return i2c_transfer_buffer_flags(client, (char *)buf, count, I2C_M_DMA_SAFE);
}
static inline int i2c_master_recv_dmasafe(const struct i2c_client *client, char *buf, int count)
{
    return i2c_transfer_buffer_flags(client, buf, count, I2C_M_RD | I2C_M_DMA_SAFE);
}
static inline int i2c_master_recv(const struct i2c_client *client, char *buf, int count)
{
    return i2c_transfer_buffer_flags(client, buf, count, I2C_M_RD);
}
#endif
