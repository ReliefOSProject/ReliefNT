/* SPDX-License-Identifier: Apache-2.0 */
#include <asm/acpi.h>
#include <asm/processor.h>
#include <asm/reboot.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/irqflags.h>
#include <linux/reboot.h>
#include <linux/smp.h>

void native_machine_shutdown(void)
{
    local_irq_disable();
    smp_send_stop();
}

static void native_machine_halt(void)
{
    machine_shutdown();
    stop_this_cpu(NULL);
}

static void native_machine_power_off(void)
{
    if (!reboot_force) machine_shutdown();
    do_kernel_power_off();
    stop_this_cpu(NULL);
}

/** @brief Pulse the 8042 reset line only after its input buffer clears. */
static void kbd_reboot(void)
{
    if (reboot_type != BOOT_KBD && !acpi_legacy_8042_present()) return;
    for (unsigned int attempt = 0; attempt < 10; ++attempt) {
        unsigned int remaining = 65536;
        while (inb(0x64) & 2) {
            if (!--remaining) return;
            cpu_relax();
        }
        outb(0xfe, 0x64);
        udelay(50);
    }
}

static void cf9_reboot(void)
{
    u8 code = reboot_mode == REBOOT_WARM ? 0x06 : 0x0e;
    u8 base = inb(0xcf9) & ~code;
    outb(base | 2, 0xcf9);
    udelay(50);
    outb(base | code, 0xcf9);
    udelay(50);
}

static void native_machine_emergency_restart(void)
{
    const struct { u16 limit; u64 address; } __attribute__((packed)) empty_idt = {0};
    local_irq_disable();
    if (reboot_type == BOOT_CF9_FORCE) cf9_reboot();
    if (reboot_type == BOOT_ACPI) acpi_reboot();
    if (reboot_type != BOOT_TRIPLE) {
        kbd_reboot();
        if (reboot_type == BOOT_ACPI) acpi_reboot();
        if (reboot_type == BOOT_CF9_SAFE || (reboot_default && reboot_type == BOOT_ACPI))
            cf9_reboot();
    }
    /* No usable firmware or chipset reset. An empty IDT forces a triple fault. */
    __asm__ volatile("lidt %0; int3" : : "m"(empty_idt) : "memory");
    x86_64_halt();
}

static void native_machine_restart(char *cmd)
{
    if (!reboot_force) machine_shutdown();
    do_kernel_restart(cmd);
    machine_emergency_restart();
}

struct machine_ops machine_ops = {
    .shutdown = native_machine_shutdown,
    .halt = native_machine_halt,
    .power_off = native_machine_power_off,
    .restart = native_machine_restart,
    .emergency_restart = native_machine_emergency_restart,
};

void machine_shutdown(void) { machine_ops.shutdown(); }
void machine_halt(void) { machine_ops.halt(); }
void machine_power_off(void) { machine_ops.power_off(); }
void machine_restart(char *cmd) { machine_ops.restart(cmd); }
void machine_emergency_restart(void) { machine_ops.emergency_restart(); }
