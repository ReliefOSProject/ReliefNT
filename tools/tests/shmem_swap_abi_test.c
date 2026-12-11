/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <unistd.h>

enum { page_size = 4096, test_pages = 512, test_size = test_pages * page_size };

static const char *activate_swap(void)
{
    int module = open("/virtio_blk.ko", O_RDONLY);
    if (module >= 0) {
        assert(syscall(SYS_finit_module, module, "", 0) == 0);
        assert(close(module) == 0);
        assert(mount("none", "/dev", "devtmpfs", 0, NULL) == 0);
    }
    const char *devices[] = {"/dev/vda", "/dev/sda", "/dev/disk0"};
    for (unsigned attempt = 0; attempt < 40; ++attempt) {
        for (unsigned i = 0; i < sizeof(devices) / sizeof(devices[0]); ++i)
            if (swapon(devices[i], 0) == 0) return devices[i];
        usleep(50000);
    }
    perror("swapon");
    assert(0);
}

static uint64_t pattern(unsigned index)
{
    return UINT64_C(0x123456789876abcd) ^ (UINT64_C(0xa777666555444333) * index);
}

static void *new_mapping(int fd, size_t length)
{
    assert(fd >= 0 && ftruncate(fd, length) == 0);
    void *mapping = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    assert(mapping != MAP_FAILED);
    return mapping;
}

static unsigned count_nonresident(void *mapping, int locked_first)
{
    unsigned char resident[test_pages];
    assert(mincore(mapping, test_size, resident) == 0);
    if (locked_first) assert(resident[0] & 1);
    unsigned result = 0;
    for (unsigned i = 0; i < test_pages; ++i) result += !(resident[i] & 1);
    return result;
}

int main(void)
{
    assert(getpid() == 1);
    const char *device = activate_swap();
    assert(mkdir("/run/shmem", 0755) == 0);
    assert(mount("none", "/run/shmem", "tmpfs", 0, "size=16M") == 0);
    int file = open("/run/shmem/data", O_RDWR | O_CREAT | O_EXCL, 0600);
    int memfd = memfd_create("swap-abi", MFD_CLOEXEC);
    int unmapped = memfd_create("swapoff-abi", MFD_CLOEXEC);
    uint64_t *backing = new_mapping(unmapped, test_size);
#if defined(TEST_SYSV_SHM_SWAP)
    int segment = shmget(IPC_PRIVATE, test_size, IPC_CREAT | 0600);
    assert(segment >= 0);
    uint64_t *extra = shmat(segment, NULL, 0);
    assert(extra != (void *)-1);
#elif defined(TEST_SHARED_ANON_SWAP)
    uint64_t *extra = mmap(NULL, test_size, PROT_READ | PROT_WRITE,
                           MAP_ANONYMOUS | MAP_SHARED, -1, 0);
    assert(extra != MAP_FAILED);
#endif
    uint64_t *disk_map = new_mapping(file, test_size);
    uint64_t *anon_file_map = new_mapping(memfd, test_size);
    assert(unlink("/run/shmem/data") == 0);
    size_t stride = page_size / sizeof(uint64_t);
    for (unsigned i = 0; i < test_pages; ++i) {
        disk_map[i * stride] = pattern(i);
        anon_file_map[i * stride] = pattern(test_pages + i);
        backing[i * stride] = pattern(2 * test_pages + i);
#if defined(TEST_SHARED_ANON_SWAP) || defined(TEST_SYSV_SHM_SWAP)
        extra[i * stride] = pattern(3 * test_pages + i);
#endif
    }
    assert(munmap(backing, test_size) == 0);
    assert(mlock(anon_file_map, page_size) == 0);

    int ready[2], wake[2];
    assert(pipe(ready) == 0 && pipe(wake) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        char byte = 'r';
        assert(write(ready[1], &byte, 1) == 1);
        assert(read(wake[0], &byte, 1) == 1);
        for (unsigned i = 0; i < test_pages; ++i) {
            assert(disk_map[i * stride] == pattern(i));
            assert(anon_file_map[i * stride] == pattern(test_pages + i));
#if defined(TEST_SHARED_ANON_SWAP) || defined(TEST_SYSV_SHM_SWAP)
            assert(extra[i * stride] == pattern(3 * test_pages + i));
#endif
        }
        anon_file_map[17 * stride] = 47;
#if defined(TEST_SHARED_ANON_SWAP) || defined(TEST_SYSV_SHM_SWAP)
        extra[37 * stride] = 51;
#endif
        _exit(0);
    }
    char byte;
    assert(read(ready[0], &byte, 1) == 1);
    struct sysinfo status;
    assert(sysinfo(&status) == 0);
    uint64_t initial_swap = (uint64_t)status.freeswap * status.mem_unit;
    size_t pressure_size = (size_t)status.freeram * status.mem_unit + 20 * 1024 * 1024;
    pressure_size &= ~(size_t)(page_size - 1);
    assert(pressure_size < 180 * 1024 * 1024);
    int filler = memfd_create("pressure", MFD_CLOEXEC);
    volatile unsigned char *pressure = new_mapping(filler, pressure_size);
    dprintf(STDOUT_FILENO, "applying shared pressure across %zu pages\n", pressure_size / page_size);
    for (size_t i = 0; i < pressure_size; i += page_size) pressure[i] = 0x5a;
    assert(sysinfo(&status) == 0 && (uint64_t)status.freeswap * status.mem_unit < initial_swap);
    unsigned swapped = count_nonresident(disk_map, 0) + count_nonresident(anon_file_map, 1);
    dprintf(STDOUT_FILENO, "%u tmpfs and memfd pages became nonresident\n", swapped);
    assert(swapped > 0);
#if defined(TEST_SHARED_ANON_SWAP) || defined(TEST_SYSV_SHM_SWAP)
    unsigned nonresident = count_nonresident(extra, 0);
    dprintf(STDOUT_FILENO, "%u shared anonymous or SysV SHM pages became nonresident\n", nonresident);
    assert(nonresident > 0);
#endif
#ifdef TEST_SYSV_SHM_SWAP
    struct shm_info info;
    assert(shmctl(0, SHM_INFO, (struct shmid_ds *)&info) >= 0 && info.shm_tot == test_pages);
    assert(info.shm_swp >= nonresident && info.shm_rss + info.shm_swp == test_pages);
    assert(shmctl(segment, IPC_RMID, NULL) == 0);
#endif
    assert(munmap((void *)pressure, pressure_size) == 0 && close(filler) == 0);

    assert(write(wake[1], "x", 1) == 1);
    for (unsigned i = 0; i < test_pages / 2; ++i) {
        uint64_t value;
        assert(pread(file, &value, sizeof(value), i * page_size) == sizeof(value));
        assert(value == pattern(i));
    }
    int exit_status = 0;
    assert(waitpid(child, &exit_status, 0) == child);
    if (!WIFEXITED(exit_status) || WEXITSTATUS(exit_status) != 0)
        dprintf(STDERR_FILENO, "alias reader exited with wait status %#x\n", exit_status);
    assert(WIFEXITED(exit_status) && WEXITSTATUS(exit_status) == 0);
    assert(anon_file_map[17 * stride] == 47);
#if defined(TEST_SHARED_ANON_SWAP) || defined(TEST_SYSV_SHM_SWAP)
    assert(extra[37 * stride] == 51);
#endif
    assert(ftruncate(file, test_size - page_size + 1) == 0);
    assert(ftruncate(file, test_size) == 0);
    uint64_t tail;
    assert(pread(file, &tail, sizeof(tail), test_size - page_size) == sizeof(tail));
    assert(tail == (pattern(test_pages - 1) & 255));
    backing = mmap(NULL, test_size, PROT_READ, MAP_SHARED, unmapped, 0);
    assert(backing != MAP_FAILED && count_nonresident(backing, 0) > 0);
    assert(munmap(backing, test_size) == 0);
    assert(swapoff(device) == 0);
    for (unsigned i = 0; i < test_pages; ++i) {
        uint64_t value;
        assert(pread(unmapped, &value, sizeof(value), i * page_size) == sizeof(value));
        assert(value == pattern(2 * test_pages + i));
    }
    assert(anon_file_map[31 * stride] == pattern(test_pages + 31));
#if defined(TEST_SYSV_SHM_SWAP)
    assert(shmdt(extra) == 0);
    assert(shmctl(0, SHM_INFO, (struct shmid_ds *)&info) >= 0 && !info.used_ids);
    dprintf(STDOUT_FILENO, "PASS Linux SysV shared memory swap and IPC_RMID lifetime\n");
#elif defined(TEST_SHARED_ANON_SWAP)
    assert(munmap(extra, test_size) == 0);
    dprintf(STDOUT_FILENO, "PASS Linux shared anonymous swap across forked mappings\n");
#endif
    dprintf(STDOUT_FILENO, "PASS Linux tmpfs and memfd swap, aliases, locked page and truncate\n");
    reboot(RB_POWER_OFF);
    return 0;
}
