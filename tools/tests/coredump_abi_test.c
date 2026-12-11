/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <assert.h>
#include <elf.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/procfs.h>
#include <sys/reboot.h>
#include <sys/reg.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static const uint64_t marker = UINT64_C(0x874521fa50c47800);
static const uintptr_t mapping = UINT64_C(0x630000000000);
static const uintptr_t excluded = UINT64_C(0x620000000000);
static const uintptr_t invalid = UINT64_C(0x123);

static void *worker(void *unused)
{
    (void)unused;
    for (;;) pause();
    return NULL;
}

static __attribute__((noinline)) void crash(rlim_t limit, int dumpable, int threads)
{
    const struct rlimit core = {limit, limit};
    assert(setrlimit(RLIMIT_CORE, &core) == 0);
    assert(prctl(PR_SET_DUMPABLE, dumpable, 0, 0, 0) == 0);
    uint64_t *area = mmap((void *)mapping, 8192, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(area == (void *)mapping);
    *area = marker;
    uint64_t *hidden = mmap((void *)excluded, 3 * 4096, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(hidden == (void *)excluded);
    hidden[0] = hidden[512] = hidden[1024] = marker;
    assert(madvise(hidden, 3 * 4096, MADV_DONTDUMP) == 0);
    assert(madvise(hidden + 512, 4096, MADV_DODUMP) == 0);
    if (threads) {
        pthread_t thread;
        assert(pthread_create(&thread, NULL, worker, NULL) == 0);
    }
    uintptr_t address = invalid;
    __asm__ volatile("movq $42, (%0)" : : "r"(address) : "memory");
    assert(0);
}

static void run_crash(rlim_t limit, int dumpable, int threads, int expected_core)
{
    pid_t child = fork();
    assert(child >= 0);
    if (!child) crash(limit, dumpable, threads);
    siginfo_t info;
    assert(waitid(P_PID, child, &info, WEXITED | WNOWAIT) == 0);
    if (info.si_status != SIGSEGV || info.si_code != (expected_core ? CLD_DUMPED : CLD_KILLED))
        dprintf(STDERR_FILENO, "unexpected waitid status=%d code=%d expected_core=%d\n",
                info.si_status, info.si_code, expected_core);
    assert(info.si_status == SIGSEGV && info.si_code == (expected_core ? CLD_DUMPED : CLD_KILLED));
    int state;
    assert(waitpid(child, &state, 0) == child && WIFSIGNALED(state) && WTERMSIG(state) == SIGSEGV);
    assert(!!WCOREDUMP(state) == expected_core);
}

static uint64_t check_notes(int fd, const Elf64_Phdr *segment, unsigned expected_threads)
{
    unsigned registers = 0, siginfo = 0, files = 0;
    uint64_t stack = 0;
    uint64_t offset = segment->p_offset, end = offset + segment->p_filesz;
    while (offset < end) {
        Elf64_Nhdr note;
        assert(pread(fd, &note, sizeof(note), offset) == sizeof(note));
        offset += sizeof(note) + ((note.n_namesz + 3) & ~3u);
        if (note.n_type == NT_PRSTATUS) {
            struct elf_prstatus status;
            assert(note.n_descsz == sizeof(status));
            assert(pread(fd, &status, sizeof(status), offset) == sizeof(status));
            assert(status.pr_pid > 0 && status.pr_cursig == SIGSEGV && status.pr_fpvalid);
            if (registers == 0) {
                assert(status.pr_reg[RIP] != 0);
                stack = status.pr_reg[RSP];
            }
            ++registers;
        } else if (note.n_type == NT_SIGINFO) {
            siginfo_t signal;
            assert(note.n_descsz == sizeof(signal));
            assert(pread(fd, &signal, sizeof(signal), offset) == sizeof(signal));
            assert(signal.si_signo == SIGSEGV && signal.si_code == SEGV_MAPERR);
            assert((uintptr_t)signal.si_addr == invalid);
            ++siginfo;
        } else if (note.n_type == NT_FILE) {
            uint64_t mappings;
            assert(pread(fd, &mappings, sizeof(mappings), offset) == sizeof(mappings));
            assert(mappings > 0);
            ++files;
        }
        offset += (note.n_descsz + 3) & ~3u;
    }
    assert(offset == end && registers == expected_threads && siginfo == 1 && files == 1);
    return stack;
}

static void check_core(unsigned threads)
{
    int fd = open("core", O_RDONLY | O_NOFOLLOW);
    assert(fd >= 0);
    struct stat stat;
    assert(fstat(fd, &stat) == 0);
    assert(S_ISREG(stat.st_mode) && (stat.st_mode & 0777) == 0600 && stat.st_nlink == 1);
    Elf64_Ehdr ehdr;
    assert(pread(fd, &ehdr, sizeof(ehdr), 0) == sizeof(ehdr));
    assert(!memcmp(ehdr.e_ident, ELFMAG, SELFMAG));
    assert(ehdr.e_type == ET_CORE && ehdr.e_machine == EM_X86_64 && ehdr.e_phnum > 1);
    assert(ehdr.e_phentsize == sizeof(Elf64_Phdr));
    unsigned found = 0, omitted = 0, restored = 0, stack_found = 0;
    uint64_t stack = 0;
    for (unsigned i = 0; i < ehdr.e_phnum; ++i) {
        Elf64_Phdr hdr;
        assert(pread(fd, &hdr, sizeof(hdr), ehdr.e_phoff + i * sizeof(hdr)) == sizeof(hdr));
        assert(hdr.p_offset + hdr.p_filesz <= (uint64_t)stat.st_size);
        if (hdr.p_type == PT_NOTE) stack = check_notes(fd, &hdr, threads);
        if (hdr.p_type == PT_LOAD && stack >= hdr.p_vaddr && stack - hdr.p_vaddr < hdr.p_filesz)
            ++stack_found;
        if (hdr.p_type == PT_LOAD && hdr.p_vaddr == mapping) {
            uint64_t saved;
            assert(hdr.p_filesz == 8192 && hdr.p_memsz == 8192);
            assert(pread(fd, &saved, sizeof(saved), hdr.p_offset) == sizeof(saved));
            assert(saved == marker);
            assert(pread(fd, &saved, sizeof(saved), hdr.p_offset + 4096) == sizeof(saved));
            assert(saved == 0);
            ++found;
        }
        if (hdr.p_type == PT_LOAD && (hdr.p_vaddr == excluded || hdr.p_vaddr == excluded + 8192)) {
            assert(hdr.p_memsz == 4096 && hdr.p_filesz == 0);
            ++omitted;
        }
        if (hdr.p_type == PT_LOAD && hdr.p_vaddr == excluded + 4096) {
            uint64_t saved;
            assert(hdr.p_memsz == 4096 && hdr.p_filesz == 4096);
            assert(pread(fd, &saved, sizeof(saved), hdr.p_offset) == sizeof(saved) && saved == marker);
            ++restored;
        }
    }
    assert(found == 1 && stack_found == 1 && omitted == 2 && restored == 1);
    close(fd);
}

int main(void)
{
    if (getpid() == 1 && access("/dev/console", F_OK))
        (void)mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    umask(022);
    assert(chdir("/tmp") == 0);
    run_crash(0, 1, 0, 0);
    assert(access("core", F_OK) == -1);
    run_crash(RLIM_INFINITY, 0, 0, 0);
    assert(access("core", F_OK) == -1);
    assert(symlink("core-target", "core") == 0);
    run_crash(RLIM_INFINITY, 1, 1, 1);
    assert(access("core-target", F_OK) == -1);
    check_core(2);
    assert(unlink("core") == 0);
    if (!access("/dev/vda", F_OK)) {
        assert(mount("/dev/vda", "/run", "ext4", 0, NULL) == 0);
        assert(chdir("/run") == 0);
        run_crash(RLIM_INFINITY, 1, 0, 1);
        check_core(1);
        sync();
        assert(chdir("/") == 0 && umount("/run") == 0);
        dprintf(STDOUT_FILENO, "PASS ext4 core file persisted\n");
    }
    dprintf(STDOUT_FILENO, "PASS Linux ELF core dump, wait status, limits and thread notes\n");
    if (getpid() == 1) reboot(RB_POWER_OFF);
    return 0;
}
