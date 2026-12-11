/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <unistd.h>

enum { PAGE = 4096, MIB = 1024 * 1024, LAZY_PAGES = 8 * MIB / PAGE };

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "MADV_FREE line %d: %s (errno %d)\n", __LINE__, #condition, errno); \
        return 1; \
    } \
} while (0)

static int check_arguments(void)
{
    unsigned char *p = mmap(NULL, 4 * PAGE, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED);
    p[0] = 0x51;
    p[PAGE] = 0x62;
    CHECK(madvise(p, 2 * PAGE - 1, MADV_FREE) == 0);
    CHECK(p[0] == 0x51 && p[PAGE] == 0x62);
    CHECK(madvise(p + 1, 0, MADV_FREE) == -1 && errno == EINVAL);
    CHECK(madvise(p, 0, MADV_FREE) == 0);
    CHECK(munmap(p + 2 * PAGE, PAGE) == 0);
    CHECK(madvise(p, 4 * PAGE, MADV_FREE) == -1 && errno == ENOMEM);

    CHECK(mlock(p, PAGE) == 0);
    CHECK(madvise(p, PAGE, MADV_FREE) == -1 && errno == EINVAL);
    CHECK(munlock(p, PAGE) == 0);

    int fd = memfd_create("madvise-free", MFD_CLOEXEC);
    CHECK(fd >= 0 && ftruncate(fd, PAGE) == 0);
    unsigned char *file = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    CHECK(file != MAP_FAILED);
    file[0] = 0x73;
    CHECK(madvise(file, PAGE, MADV_FREE) == -1 && errno == EINVAL);
    CHECK(file[0] == 0x73 && munmap(file, PAGE) == 0 && close(fd) == 0);

    void *shared = mmap(NULL, PAGE, PROT_READ | PROT_WRITE,
                        MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(shared != MAP_FAILED);
    CHECK(madvise(shared, PAGE, MADV_FREE) == -1 && errno == EINVAL);
    CHECK(munmap(shared, PAGE) == 0);

    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        if (p[PAGE] != 0x62) _exit(1);
        p[PAGE] = 0x84;
        _exit(p[PAGE] != 0x84);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(p[PAGE] == 0x62 && munmap(p, 4 * PAGE) == 0);
    return 0;
}

static int check_pressure(void)
{
    const size_t bytes = LAZY_PAGES * PAGE;
    unsigned char *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED);
    for (size_t i = 0; i < bytes; i += PAGE) p[i] = 0x55;
    CHECK(madvise(p, bytes, MADV_FREE) == 0);

    /* A CPU store and a kernel copyout both cancel the advice. */
    p[0] = 0x11;
    int pipefd[2];
    CHECK(pipe(pipefd) == 0 && write(pipefd[1], "x", 1) == 1);
    CHECK(read(pipefd[0], p + PAGE, 1) == 1);
    CHECK(close(pipefd[0]) == 0 && close(pipefd[1]) == 0);
    CHECK(mprotect(p + 2 * PAGE, PAGE, PROT_NONE) == 0);

    struct sysinfo info;
    CHECK(sysinfo(&info) == 0);
    size_t limit = info.totalram * (size_t)info.mem_unit;
    CHECK(limit >= bytes);
    volatile unsigned char *load = mmap(NULL, limit, PROT_READ | PROT_WRITE,
                                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(load != MAP_FAILED);
    unsigned char resident[LAZY_PAGES];
    size_t reclaimed = 0;
    for (size_t off = 0; off < limit && !reclaimed; off += PAGE) {
        load[off] = 0x88;
        if (off % MIB != 0) continue;
        CHECK(mincore(p, bytes, resident) == 0);
        for (size_t i = 2; i < LAZY_PAGES; ++i)
            reclaimed += !(resident[i] & 1);
    }
    CHECK(reclaimed && (resident[0] & 1) && (resident[1] & 1));
    CHECK(munmap((void *)load, limit) == 0);
    CHECK(p[0] == 0x11 && p[PAGE] == 'x');
    CHECK(mprotect(p + 2 * PAGE, PAGE, PROT_READ | PROT_WRITE) == 0);
    for (size_t i = 2; i < LAZY_PAGES; ++i)
        if (!(resident[i] & 1)) CHECK(p[i * PAGE] == 0);
    printf("MADV_FREE pressure: %zu pages discarded and refaulted as zero\n", reclaimed);
    CHECK(munmap(p, bytes) == 0);
    return 0;
}

int main(void)
{
    int init = getpid() == 1;
    int status = check_arguments();
    if (!status && init) status = check_pressure();
    if (!status) puts("MADV_FREE PASS");
    fflush(NULL);
    if (init) reboot(RB_POWER_OFF);
    return status;
}
