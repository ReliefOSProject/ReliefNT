/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "MSYNC FAIL line=%d errno=%d: %s\n", __LINE__, errno, #condition); \
    exit(1); \
} } while (0)

static void check_eof(volatile unsigned char *address)
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        (void)*address;
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    long page = sysconf(_SC_PAGESIZE);
    CHECK(page > 0);
    int fd = open(argv[1], O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && ftruncate(fd, 4 * page + 7) == 0);
    volatile unsigned char *first = mmap(NULL, 6 * page,
        PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    volatile unsigned char *alias = mmap(NULL, 2 * page, PROT_READ, MAP_SHARED, fd, page);
    CHECK(first != MAP_FAILED && alias != MAP_FAILED);
    int retained = dup(fd);
    CHECK(retained >= 0 && close(fd) == 0);
    fd = retained;

    first[page + 5] = 31;
    first[2 * page + 5] = 32;
    CHECK(alias[5] == 31 && alias[page + 5] == 32);
    unsigned char byte;
    CHECK(pread(fd, &byte, 1, page + 5) == 1 && byte == 31);
    CHECK(msync((void *)(first + page), 7, MS_SYNC) == 0);
    CHECK(mprotect((void *)alias, 2 * page, PROT_READ | PROT_WRITE) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        alias[5] = 33;
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(first[page + 5] == 33);
    CHECK(msync((void *)(first + page), page, MS_SYNC | MS_INVALIDATE) == 0);
    first[page + 5] = 37;
    CHECK(msync((void *)(first + page), page, MS_ASYNC) == 0);
    CHECK(fdatasync(fd) == 0);

    byte = 41;
    CHECK(pwrite(fd, &byte, 1, 2 * page + 6) == 1 && alias[page + 6] == byte);
    first[2 * page + 8] = 42;
    CHECK(fsync(fd) == 0);
    volatile unsigned char *copy = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, page);
    CHECK(copy != MAP_FAILED && copy[5] == 37);
    copy[5] = 90;
    CHECK(msync((void *)copy, page, MS_SYNC) == 0 && first[page + 5] == 37);
    CHECK(munmap((void *)copy, page) == 0);

    first[4 * page + 4] = 52;
    CHECK(first[4 * page + 32] == 0);
    first[4 * page + 32] = 53;
    CHECK(msync((void *)(first + 4 * page), page, MS_SYNC) == 0);
    CHECK(lseek(fd, 0, SEEK_END) == 4 * page + 7);
    check_eof(first + 5 * page);
    CHECK(ftruncate(fd, 3 * page + 13) == 0);
    check_eof(first + 4 * page);

    errno = 0;
    CHECK(msync((void *)(first + 1), page, MS_SYNC) == -1 && errno == EINVAL);
    errno = 0;
    CHECK(msync((void *)first, page, MS_SYNC | MS_ASYNC) == -1 && errno == EINVAL);
    CHECK(mlock((void *)(first + page), page) == 0);
    errno = 0;
    CHECK(msync((void *)(first + page), page, MS_INVALIDATE | MS_ASYNC) == -1 && errno == EBUSY);
    CHECK(munlock((void *)(first + page), page) == 0);
    CHECK(munmap((void *)(first + 3 * page), page) == 0);
    errno = 0;
    CHECK(msync((void *)first, 6 * page, MS_SYNC) == -1 && errno == ENOMEM);
    CHECK(munmap((void *)first, 6 * page) == 0 && munmap((void *)alias, 2 * page) == 0);
    CHECK(close(fd) == 0);
    puts("MSYNC PASS shared aliases, fork, repeated writeback, fsync, EOF and errno");
    return 0;
}
