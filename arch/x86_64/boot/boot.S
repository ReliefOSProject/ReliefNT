/*
 * ReliefOS x86_64 entry assembly: establishes the kernel execution environment.
 * Handles early boot, interrupt stubs, register frames, and user returns.
 */
#include <asm/irq_vectors.h>
.section .multiboot, "a"
.align 8
multiboot2_header:
    .long 0xe85250d6
    .long 0
    .long multiboot2_header_end - multiboot2_header
    .long -(0xe85250d6 + 0 + (multiboot2_header_end - multiboot2_header))

    .align 8
    .short 1
    .short 1
    .long 28
    .long 4
    .long 6
    .long 17
    .long 18
    .long 20

    /* Optional framebuffer request: no preferred geometry, 32 bpp. GRUB
     * hands over its current mode (gfxpayload), which the kernel adopts
     * through the Multiboot2 framebuffer tag before falling back to GOP. */
    .align 8
    .short 5
    .short 1
    .long 20
    .long 0
    .long 0
    .long 32

    .align 8
    .short 7
    .short 1
    .long 8

    .align 8
    .short 9
    .short 1
    .long 12
    .long _start

    .align 8
    .short 0
    .short 0
    .long 8
multiboot2_header_end:

.section .bss, "aw", @nobits
.global boot_via_bios
boot_via_bios:
    .byte 0
.align 16
boot_stack_bottom:
    .skip 65536
boot_stack_top:

.section .head.text, "ax"
/*
 * Kernel entry point: stash the multiboot magic and info pointer, set up the
 * boot stack, then hand control to kernel_main.
 */
.global _start
.type _start, @function
_start:
    mov %eax, %r12d
    mov %rbx, %r13
    cli
    cld
    mov $boot_stack_top, %rsp
    and $-16, %rsp
    xor %rbp, %rbp
    mov %r12d, %edi
    mov %r13, %rsi
    call kernel_main

.halt:
    cli
    hlt
    jmp .halt

.section .text, "ax"

/** @brief Writes one byte to the x86 I/O port in `dx`. */
.global outb
.type outb, @function
outb:
    mov %dil, %al
    mov %si, %dx
    out %al, %dx
    ret

/** @brief Reads one byte from the x86 I/O port in `dx`. */
.global inb
.type inb, @function
inb:
    mov %di, %dx
    in %dx, %al
    ret

/** @brief Writes a 16-bit value to the x86 I/O port in `dx`. */
.global outw
.type outw, @function
outw:
    mov %di, %ax
    mov %si, %dx
    out %ax, %dx
    ret

/** @brief Writes a 32-bit value to the x86 I/O port in `dx`. */
.global outl
.type outl, @function
outl:
    mov %edi, %eax
    mov %si, %dx
    out %eax, %dx
    ret

/** @brief Reads a 16-bit value from the x86 I/O port in `dx`. */
.global inw
.type inw, @function
inw:
    mov %di, %dx
    xor %eax, %eax
    in %dx, %ax
    ret

/**
 * @brief Read a ready repeated-port phase into current kernel CPU memory.
 * @param port SysV rdi: 16-bit port under caller-owned protocol exclusion.
 * @param buffer SysV rsi: stable writable count*2-byte mapping, possibly unaligned.
 * @param count SysV rdx: exact admitted word count; zero performs no I/O.
 * Synchronous privileged PIO; no DMA or saved pointer. Leaves DF clear and
 * preserves callee-saved registers; IRQ/protocol ownership belongs to the caller.
 */
.global insw
.type insw, @function
insw:
    mov %rdi, %r8
    mov %rdx, %rcx
    mov %rsi, %rdi
    mov %r8w, %dx
    cld
    rep insw
    ret

/**
 * @brief Write current kernel CPU bytes through one ready repeated-port phase.
 * @param port SysV rdi: 16-bit port under caller-owned protocol exclusion.
 * @param buffer SysV rsi: stable readable count*2-byte mapping, possibly unaligned.
 * @param count SysV rdx: exact admitted word count; zero performs no I/O.
 * Synchronous privileged PIO; no DMA or saved pointer. Leaves DF clear and
 * preserves callee-saved registers; IRQ/protocol ownership belongs to the caller.
 */
.global outsw
.type outsw, @function
outsw:
    mov %rdx, %rcx
    mov %di, %dx
    cld
    rep outsw
    ret

/** @brief Reads a 32-bit value from the x86 I/O port in `dx`. */
.global inl
.type inl, @function
inl:
    mov %di, %dx
    in %dx, %eax
    ret

/** @brief Disables interrupts and halts the current CPU indefinitely. */
.global x86_64_halt
.type x86_64_halt, @function
x86_64_halt:
    cli
1:
    hlt
    jmp 1b

/** @brief Loads GDTR from the descriptor pointer in `rdi`. */
.global x86_64_lgdt
.type x86_64_lgdt, @function
x86_64_lgdt:
    lgdt (%rdi)
    ret

/** @brief Loads IDTR from the descriptor pointer in `rdi`. */
.global x86_64_lidt
.type x86_64_lidt, @function
x86_64_lidt:
    lidt (%rdi)
    ret

/** @brief Loads TR from the selector in `di`. */
.global x86_64_ltr
.type x86_64_ltr, @function
x86_64_ltr:
    ltr %di
    ret

/** @brief Switches to the page-table root address in `rdi`. */
.global x86_64_load_cr3
.global x86_64_flush_user_tlb
.type x86_64_flush_user_tlb, @function
x86_64_flush_user_tlb:
    mov %cr3, %rax
    mov %rax, %cr3
    ret

.type x86_64_load_cr3, @function
x86_64_load_cr3:
    mov %rdi, %cr3
    ret

/** @brief Returns the faulting virtual address recorded in CR2. */
.global x86_64_read_cr2
.type x86_64_read_cr2, @function
x86_64_read_cr2:
    mov %cr2, %rax
    ret

/** @brief Invalidates the TLB entry for the page address in `rdi`. */
.global x86_64_invlpg
.type x86_64_invlpg, @function
x86_64_invlpg:
    invlpg (%rdi)
    ret

/** @brief Reloads segment registers and returns with the kernel code selector. */
.global x86_64_load_segments
.type x86_64_load_segments, @function
x86_64_load_segments:
    mov $0x10, %ax
    mov %ax, %ds
    mov %ax, %es
    mov %ax, %ss
    mov %ax, %fs
    mov %ax, %gs
    pushq $0x08
    leaq 1f(%rip), %rax
    pushq %rax
    lretq
1:
    ret

/*
 * Drop to ring 3: build an iretq frame that jumps to the entry point in rdi
 * with the user stack in rsi and interrupts enabled.
 */
.global arch_enter_user
.type arch_enter_user, @function
arch_enter_user:
    mov %rdi, %r11
    mov %rsi, %rsp
    pushq $0x1b
    pushq %rsi
    pushfq
    popq %rax
    orq $0x200, %rax
    pushq %rax
    pushq $0x23
    pushq %r11
    iretq

/* Load the task's CR3 and switch to its stack, then pop its trap frame. */
/* The saved CS is at offset 144 in struct trap_frame. All user GPRs have
 * been saved before clearing DR7, including on the native syscall path. */
.macro DISARM_USER_DEBUG
    cmpb $0, arch_user_debug_enabled(%rip)
    je .Ldebug_disarmed\@
    testb $3, 144(%rsp)
    jz .Ldebug_disarmed\@
    mov $0x400, %eax
    mov %rax, %dr7
.Ldebug_disarmed\@:
.endm

/* Call on the live kernel stack, before rsp can point into a task object. */
.macro RESTORE_USER_DEBUG frame
    cmpb $0, arch_user_debug_enabled(%rip)
    je .Ldebug_restored\@
    testb $3, 144(\frame)
    jz .Ldebug_restored\@
    mov %rsp, %r15
    andq $-16, %rsp
    call arch_user_debug_restore
    mov %r15, %rsp
.Ldebug_restored\@:
.endm

.global arch_enter_user_frame
.type arch_enter_user_frame, @function
arch_enter_user_frame:
    mov %rdi, %r14
    mov %rsi, %rdi
    call paging_load_cr3_if_changed
    RESTORE_USER_DEBUG %r14
    mov %r14, %rsp
    jmp trap_restore_frame

.macro ISR_NOERR name vector
.global \name
.type \name, @function
\name:
    mov $\vector, %rdi
    mov $0, %rsi
    mov 0(%rsp), %rdx
    mov 8(%rsp), %rcx
    mov 16(%rsp), %r8
    mov $0, %r9
    sub $8, %rsp
    movq $0, (%rsp)
    test $3, %cl
    jz 2f
    mov 24+8(%rsp), %r9
    mov 32+8(%rsp), %rax
    mov %rax, (%rsp)
2:
    call exception_dispatch
1:
    hlt
    jmp 1b
.endm

.macro ISR_ERR name vector
.global \name
.type \name, @function
\name:
    mov $\vector, %rdi
    mov 0(%rsp), %rsi
    mov 8(%rsp), %rdx
    mov 16(%rsp), %rcx
    mov 24(%rsp), %r8
    mov $0, %r9
    sub $8, %rsp
    movq $0, (%rsp)
    test $3, %cl
    jz 2f
    mov 32+8(%rsp), %r9
    mov 40+8(%rsp), %rax
    mov %rax, (%rsp)
2:
    call exception_dispatch
1:
    hlt
    jmp 1b
.endm

ISR_NOERR isr0_stub 0
ISR_NOERR isr2_stub 2
ISR_NOERR isr1_kernel_stub 1
ISR_NOERR isr3_kernel_stub 3
ISR_NOERR isr4_stub 4
ISR_NOERR isr5_stub 5
ISR_NOERR isr6_stub 6
ISR_NOERR isr7_stub 7
ISR_ERR isr8_stub 8
ISR_NOERR isr9_stub 9
ISR_ERR isr10_stub 10
ISR_ERR isr11_stub 11
ISR_ERR isr12_stub 12
ISR_ERR isr13_kernel_stub 13
ISR_NOERR isr15_stub 15
ISR_NOERR isr16_stub 16
ISR_ERR isr17_stub 17
ISR_NOERR isr18_stub 18
ISR_NOERR isr19_stub 19
ISR_NOERR isr20_stub 20
ISR_ERR isr21_stub 21
ISR_NOERR isr22_stub 22
ISR_NOERR isr23_stub 23
ISR_NOERR isr24_stub 24
ISR_NOERR isr25_stub 25
ISR_NOERR isr26_stub 26
ISR_NOERR isr27_stub 27
ISR_NOERR isr28_stub 28
ISR_ERR isr29_stub 29
ISR_ERR isr30_stub 30
ISR_NOERR isr31_stub 31

/* Page-fault entry: save all registers, dispatch the fault, then switch tasks or resume. */
.global isr14_stub
.type isr14_stub, @function
isr14_stub:
    pushq $14
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rbp
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    DISARM_USER_DEBUG
    mov %rsp, %rdi
    call page_fault_dispatch
    test %rax, %rax
    jz 1f
    mov %rax, %r12
    mov %rax, %rdi
    call sched_task_cr3
    mov %rax, %r13
    mov %r12, %rdi
    call sched_task_frame
    mov %rax, %rdi
    mov %r13, %rsi
    test %rdi, %rdi
    jz 1f
    mov %rdi, %r14
    mov %rsi, %rdi
    call paging_load_cr3_if_changed
    RESTORE_USER_DEBUG %r14
    mov %r14, %rsp
    jmp trap_restore_frame
1:
    RESTORE_USER_DEBUG %rsp
    jmp trap_restore_frame

.macro PUSH_TRAP_FRAME vector error
    pushq $\error
    pushq $\vector
    PUSH_IRQ_REGS
.endm

.macro PUSH_IRQ_REGS
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rbp
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    DISARM_USER_DEBUG
.endm

/* INT3 supplies the next RIP and no error code. Ring 0 retains the fatal entry. */
.global isr3_stub
.type isr3_stub, @function
isr3_stub:
    testb $3, 8(%rsp)
    jz isr3_kernel_stub
    PUSH_TRAP_FRAME 3 0
    cld
    mov %rsp, %rdi
    call breakpoint_dispatch
    jmp .Lrestore_user_exception
.size isr3_stub, .-isr3_stub

/* #DB is the architectural single-step completion used by PTRACE_SINGLESTEP. */
.global isr1_stub
.type isr1_stub, @function
isr1_stub:
    testb $3, 8(%rsp)
    jz isr1_kernel_stub
    PUSH_TRAP_FRAME 1 0
    cld
    mov %rsp, %rdi
    call debug_dispatch
    jmp .Lrestore_user_exception
.size isr1_stub, .-isr1_stub

/**
 * @brief Handle a CPU-delivered vector-13 fault without normal return.
 * @details The processor supplies the #GP error code and interrupt-return
 *          frame, including the old RSP and SS on a privilege transition.
 *          This hardware entry receives no caller-supplied C arguments. For
 *          CPL3 it saves all GPRs and passes the completed trap-frame pointer
 *          as the sole argument to general_protection_dispatch(); CPL0 uses
 *          the existing fatal entry. The path restores the selected task's
 *          saved frame with iretq or enters fatal arch_schedule_failure() if
 *          no valid frame is available.
 * @return No ordinary return; control leaves by restoring a selected frame
 *         or by the noreturn scheduler-failure path.
 */
.global isr13_stub
.type isr13_stub, @function
isr13_stub:
    testb $3, 16(%rsp) /* CS follows the hardware error code and RIP. */
    jz isr13_kernel_stub
    pushq $13
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rbp
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    DISARM_USER_DEBUG
    mov %rsp, %rdi
    call general_protection_dispatch
.Lrestore_user_exception:
    test %rax, %rax
    jz 1f
    mov %rax, %r12
    mov %rax, %rdi
    call sched_task_cr3
    mov %rax, %r13
    mov %r12, %rdi
    call sched_task_frame
    mov %rax, %rdi
    mov %r13, %rsi
    test %rdi, %rdi
    jz 1f
    mov %rdi, %r14
    mov %rsi, %rdi
    call paging_load_cr3_if_changed
    RESTORE_USER_DEBUG %r14
    mov %r14, %rsp
    jmp trap_restore_frame
1:
    /* Never iret to the interrupted user frame if scheduling did not select a
     * replacement or recoverable return frame. */
    mov %rsp, %rdi
    call arch_schedule_failure
.size isr13_stub, .-isr13_stub

.macro IRQ_STUB name vector
.global \name
.type \name, @function
\name:
    pushq $0
    pushq $\vector
    jmp common_interrupt
.endm

.type common_interrupt, @function
common_interrupt:
    PUSH_IRQ_REGS
    mov %rsp, %rdi
    call irq_dispatch
    test %rax, %rax
    jz 1f
    mov %rax, %r12
    mov %rax, %rdi
    call sched_task_cr3
    mov %rax, %r13
    mov %r12, %rdi
    call sched_task_frame
    mov %rax, %rdi
    mov %r13, %rsi
    test %rdi, %rdi
    jz 1f
    mov %rdi, %r14
    mov %rsi, %rdi
    call paging_load_cr3_if_changed
    RESTORE_USER_DEBUG %r14
    mov %r14, %rsp
    jmp trap_restore_frame
1:
    RESTORE_USER_DEBUG %rsp
    jmp trap_restore_frame
.size common_interrupt, .-common_interrupt

IRQ_STUB irq0_stub 0x20
IRQ_STUB irq1_stub 0x21
/* Masked legacy PIC lines can still produce spurious IRQs (notably IRQ7,
 * vector 0x27) while IOAPIC routing is enabled. Keep every legacy vector
 * valid so it cannot turn into a #GP during an iretq into user mode. */
IRQ_STUB irq2_stub 0x22
IRQ_STUB irq3_stub 0x23
IRQ_STUB irq4_stub 0x24
IRQ_STUB irq5_stub 0x25
IRQ_STUB irq6_stub 0x26
IRQ_STUB irq7_stub 0x27
IRQ_STUB irq8_stub 0x28
IRQ_STUB irq9_stub 0x29
IRQ_STUB irq10_stub 0x2a
IRQ_STUB irq11_stub 0x2b
IRQ_STUB irq12_stub 0x2c
IRQ_STUB irq13_stub 0x2d
IRQ_STUB irq14_stub 0x2e
IRQ_STUB irq15_stub 0x2f
IRQ_STUB irq32_stub 0x40
IRQ_STUB irq_membarrier_stub 0x41
IRQ_STUB irq_reschedule_stub 0x42
IRQ_STUB irq_work_stub 0xf6
IRQ_STUB irq_reboot_stub 0xf8
/* Keep each IDT target at a fixed stride across both immediate widths. */
.balign IRQENTRY_ALIGN
.global irq_entries_start
.type irq_entries_start, @function
irq_entries_start:
.set vector_nr, FIRST_DEVICE_VECTOR
.rept FIRST_SYSTEM_VECTOR - FIRST_DEVICE_VECTOR
    pushq $0
    pushq $vector_nr
    jmp common_interrupt
    .balign IRQENTRY_ALIGN, 0xcc
    .set vector_nr, vector_nr + 1
.endr
.size irq_entries_start, .-irq_entries_start
IRQ_STUB irqff_stub 0xff

/* int 0x80 entry: push a trap frame, dispatch the syscall, then switch tasks or resume. */
.global isr80_stub
.type isr80_stub, @function
isr80_stub:
    PUSH_TRAP_FRAME 0x80 0
    mov %rsp, %rdi
    call int80_dispatch
    test %rax, %rax
    jz 1f
    mov %rax, %r12
    mov %rax, %rdi
    call sched_task_cr3
    mov %rax, %r13
    mov %r12, %rdi
    call sched_task_frame
    mov %rax, %rdi
    mov %r13, %rsi
    test %rdi, %rdi
    jz 1f
    mov %rdi, %r14
    mov %rsi, %rdi
    call paging_load_cr3_if_changed
    RESTORE_USER_DEBUG %r14
    mov %r14, %rsp
    jmp trap_restore_frame
1:
    /* A syscall that terminates or replaces the current task must never
     * return through its old frame when no replacement was published. */
    mov %rsp, %rdi
    call arch_schedule_failure

/** @brief Native x86-64 SYSCALL entry. SYSCALL leaves the user stack untouched and
 * records the return RIP/RFLAGS in rcx/r11, so KERNEL_GS_BASE supplies the
 * per-CPU scratch slots and kernel entry stack before a normal trap frame is
 * built. Swap back after the final scratch read: common kernel code must see
 * the same user GS as it does on interrupt/exception entry, and does not
 * access the syscall scratch area. IF stays masked throughout this window.
 * Only rsp/rcx/r11 round-trip through the scratch area; every other
 * register is pushed straight from the live one.  The SysV syscall stub
 * contract clobbers rcx/r11, so their frame slots hold the return RIP/RFLAGS. */
.global x86_64_syscall_entry
.type x86_64_syscall_entry, @function
x86_64_syscall_entry:
    swapgs
    mov %rsp, %gs:0
    mov %rcx, %gs:8
    mov %r11, %gs:16
    mov %gs:24, %rsp
    pushq $0x1b
    pushq %gs:0
    pushq %gs:16
    pushq $0x23
    pushq %gs:8
    swapgs
    pushq $0
    pushq $0x80
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rbp
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    DISARM_USER_DEBUG
    mov %rsp, %rdi
    call int80_dispatch
    test %rax, %rax
    jz 2f
    mov %rax, %r12
    mov %rax, %rdi
    call sched_task_cr3
    mov %rax, %r13
    mov %r12, %rdi
    call sched_task_frame
    mov %rax, %rdi
    mov %r13, %rsi
    test %rdi, %rdi
    jz 2f
    /* Reload CR3 only when the address space changed: without PCID the TLB is
     * not address-space tagged, so a mapping change needs the full non-global
     * flush that paging_load_cr3_if_changed preserves; a return to the same
     * task that mapped nothing keeps its live TLB instead of flushing. */
    mov %rdi, %r14
    mov %rsi, %rdi
    call paging_load_cr3_if_changed
    RESTORE_USER_DEBUG %r14
    mov %r14, %rsp
    jmp trap_restore_frame
2:
    mov %rsp, %rdi
    call arch_schedule_failure

/* Pop a saved trap frame off the stack and return to it with iretq. */
.global trap_restore_frame
.type trap_restore_frame, @function
trap_restore_frame:
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rbp
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
    addq $16, %rsp
    iretq
