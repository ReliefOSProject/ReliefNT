/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_REBOOT_H
#define _LINUX_REBOOT_H
#include <linux/notifier.h>
#include <uapi/linux/reboot.h>

#define SYS_DOWN 1
#define SYS_RESTART SYS_DOWN
#define SYS_HALT 2
#define SYS_POWER_OFF 3

enum reboot_mode {
    REBOOT_UNDEFINED = -1, REBOOT_COLD, REBOOT_WARM, REBOOT_HARD, REBOOT_SOFT, REBOOT_GPIO,
};
enum reboot_type {
    BOOT_TRIPLE = 't', BOOT_KBD = 'k', BOOT_BIOS = 'b', BOOT_ACPI = 'a',
    BOOT_EFI = 'e', BOOT_CF9_FORCE = 'p', BOOT_CF9_SAFE = 'q',
};
extern enum reboot_mode reboot_mode, panic_reboot_mode;
extern enum reboot_type reboot_type;
extern int reboot_default, reboot_cpu, reboot_force;

struct device;
int register_reboot_notifier(struct notifier_block *nb);
int unregister_reboot_notifier(struct notifier_block *nb);
int devm_register_reboot_notifier(struct device *dev, struct notifier_block *nb);
int register_restart_handler(struct notifier_block *nb);
int unregister_restart_handler(struct notifier_block *nb);

#define SYS_OFF_PRIO_PLATFORM (-256)
#define SYS_OFF_PRIO_LOW      (-128)
#define SYS_OFF_PRIO_DEFAULT  0
#define SYS_OFF_PRIO_HIGH     192
#define SYS_OFF_PRIO_FIRMWARE 224
enum sys_off_mode {
    SYS_OFF_MODE_POWER_OFF_PREPARE,
    SYS_OFF_MODE_POWER_OFF,
    SYS_OFF_MODE_RESTART_PREPARE,
    SYS_OFF_MODE_RESTART,
};
struct sys_off_handler;
struct sys_off_data {
    int mode;
    void *cb_data;
    const char *cmd;
    struct device *dev;
};

/** @brief Register a blocking prepare callback or an atomic final callback. */
struct sys_off_handler *register_sys_off_handler(enum sys_off_mode mode, int priority,
                                                 int (*callback)(struct sys_off_data *),
                                                 void *cb_data);
void unregister_sys_off_handler(struct sys_off_handler *handler);
int devm_register_sys_off_handler(struct device *dev, enum sys_off_mode mode, int priority,
                                  int (*callback)(struct sys_off_data *), void *cb_data);
int devm_register_power_off_handler(struct device *dev, int (*callback)(struct sys_off_data *),
                                    void *cb_data);
int devm_register_restart_handler(struct device *dev, int (*callback)(struct sys_off_data *),
                                  void *cb_data);
int register_platform_power_off(void (*power_off)(void));
void unregister_platform_power_off(void (*power_off)(void));

void machine_restart(char *cmd);
void machine_halt(void);
void machine_power_off(void);
void machine_shutdown(void);
void machine_emergency_restart(void);
void migrate_to_reboot_cpu(void);
void do_kernel_power_off(void);
void do_kernel_restart(char *cmd);
void kernel_restart_prepare(char *cmd);
void kernel_restart(char *cmd);
void kernel_halt(void);
void kernel_power_off(void);
bool kernel_can_power_off(void);
void emergency_restart(void);
void ctrl_alt_del(void);
#endif
