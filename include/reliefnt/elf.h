/*
 * ReliefOS ELF loader interface: declares executable image validation/loading.
 * Describes static images, PIE and dynamic interpreter startup metadata.
 */
#ifndef RELIEFNT_ELF_H
#define RELIEFNT_ELF_H

#include <reliefnt/types.h>
#include <reliefos/fs_abi.h>

struct mm_struct;
struct path;
struct task_struct;

struct elf64_ehdr {
    unsigned char e_ident[16];
    uint16_t e_type, e_machine;
    uint32_t e_version;
    uint64_t e_entry, e_phoff, e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
};

struct elf64_phdr {
    uint32_t p_type, p_flags;
    uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
};

/** Linux auxiliary-vector inputs and entropy for one executable image. */
struct reliefos_dynamic_launch {
    uint64_t main_base, main_entry, main_phdr, interp_base, interp_entry;
    unsigned char random[16];
};

struct elf_image_info {
    bool valid;
    bool dynamic; /* ET_DYN: needs a load bias; PT_INTERP is independent. */
    uint64_t entry;
    uint64_t load_bias;
    uint16_t machine;
    uint16_t phnum;
    uint64_t low_vaddr;
    uint64_t high_vaddr;
    uint64_t program_break;
    uint64_t program_data_size; /* Main ELF data interval used by brk(2). */
    uint64_t phdr_vaddr;
    uint64_t interpreter_entry;
    char interp[RELIEFOS_FS_PATH_LEN];
};

/**
 * @brief Validate an ELF64 image and record its entry point, type, and interpreter metadata.
 */
bool elf64_probe(const void *image, size_t len, struct elf_image_info *out);
/**
 * @brief Map the image's segments into the address space and report its entry/metadata via out.
 */
bool elf64_load_address_space(struct mm_struct *as, const void *image, size_t len,
                              struct elf_image_info *out);
/**
 * @brief Map an executable and PT_INTERP from retained filesystem objects.
 * @param task Staged task owning the new MM, required.
 * @param lookup_task Task providing the graph, credentials and retry scope:
 * the real exec caller, or the unpublished task for a delayed launch.
 * @param image Borrowed main executable path retaining its provider.
 * @param out Receives successful entry/auxiliary-vector metadata.
 * @return Zero or negative executable/provider/permission errno. Caller rolls
 * back partial VMAs on failure. Each lazy ELF VMA owns a shared immutable
 * provider source. Execution/loader ownership is required; no graph/module
 * lock spans I/O. Interpreter operands survive active syscall retries.
 */
int elf64_map_task_image(struct task_struct *task, struct task_struct *lookup_task, const struct path *image,
                          struct elf_image_info *out);
#endif
