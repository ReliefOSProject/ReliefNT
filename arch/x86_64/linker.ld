/*
 * ReliefOS x86_64 kernel linker script: fixes the kernel image layout.
 * Places boot, text, read-only data, writable data, and relocation sections.
 */
/* The standard ELF route is IA32 protected mode; EFI64 uses header tag 9. */
ENTRY(bios_start)

SECTIONS
{
    . = 128M;

    /* Whole-image bounds for mm.c: everything GRUB loads below is reserved
     * from the physical allocator, including .bss scratch buffers. */
    __kernel_start = .;

    .multiboot ALIGN(8) : {
        KEEP(*(.multiboot))
    }

    .text ALIGN(4K) : {
        KEEP(*(.head.text))
        *(.text .text.* .init.text .ref.text .exit.text)
    }

    .rodata ALIGN(4K) : {
        *(.rodata .rodata.* .init.rodata .ref.rodata)
        *(__ksymtab_strings)
        . = ALIGN(8);
        __start___ksymtab = .;
        KEEP(*(SORT(___ksymtab+*)))
        __stop___ksymtab = .;
        __start___ksymtab_gpl = .;
        KEEP(*(SORT(___ksymtab_gpl+*)))
        __stop___ksymtab_gpl = .;
        . = ALIGN(4);
        __start___kcrctab = .;
        KEEP(*(SORT(___kcrctab+*)))
        __stop___kcrctab = .;
        __start___kcrctab_gpl = .;
        KEEP(*(SORT(___kcrctab_gpl+*)))
        __stop___kcrctab_gpl = .;
        . = ALIGN(8);
        __initcall_start = .;
        KEEP(*(.initcallearly.init))
        __initcall0_start = .;
        KEEP(*(.initcall0.init))
        KEEP(*(.initcall0s.init))
        __initcall1_start = .;
        KEEP(*(.initcall1.init))
        KEEP(*(.initcall1s.init))
        __initcall2_start = .;
        KEEP(*(.initcall2.init))
        KEEP(*(.initcall2s.init))
        __initcall3_start = .;
        KEEP(*(.initcall3.init))
        KEEP(*(.initcall3s.init))
        __initcall4_start = .;
        KEEP(*(.initcall4.init))
        KEEP(*(.initcall4s.init))
        __initcall5_start = .;
        KEEP(*(.initcall5.init))
        KEEP(*(.initcall5s.init))
        KEEP(*(.initcallrootfs.init))
        __initcall6_start = .;
        KEEP(*(.initcall6.init))
        KEEP(*(.initcall6s.init))
        __initcall7_start = .;
        KEEP(*(.initcall7.init))
        KEEP(*(.initcall7s.init))
        __initcall_end = .;
        KEEP(*(.exitcall.exit))
        . = ALIGN(8);
        __start___param = .;
        KEEP(*(__param))
        __stop___param = .;
    }

    .data ALIGN(4K) : {
        *(.data .data.* .init.data .ref.data .exit.data)
    }

    .bss ALIGN(4K) : {
        *(COMMON)
        *(.bss .bss.*)
    }

    __kernel_end = .;

    /* The image is linked at 128M and paging.h keeps the identity hole from
     * 128M to 192M supervisor-only; growing past it would let a user page-table
     * write replace kernel mappings. */
    ASSERT(. <= 192M, "Kernel overflows the supervisor identity hole")

    /DISCARD/ : {
        *(.eh_frame)
        *(.note .note.*)
        *(.comment)
        *(.export_symbol)
    }
}
