/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static unsigned checks, failures;
#define CHECK(condition) do { ++checks; if (!(condition)) {     printf("[splice-probe] FAIL line=%d %s errno=%d\n", __LINE__, #condition, errno);     ++failures; return; } } while (0)
#define ERROR(expression, expected) do { errno = 0; long result = (expression);     CHECK(result == -1 && errno == (expected)); } while (0)

/** @brief Invoke the raw native ABI without libc pointer-size annotations. */
static long vsp(int fd, const struct iovec *vectors, unsigned long count, unsigned long flags)
{ return syscall(SYS_vmsplice, fd, vectors, count, flags); }

/** @brief Count unread data without consuming either endpoint. */
static int available(int fd)
{ int count = -1; return ioctl(fd, FIONREAD, &count) ? -1 : count; }

/** @brief Allocate a private test mapping whose original frames may be pinned. */
static unsigned char *mapping(size_t size)
{
    void *memory = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) { perror("mmap"); exit(1); }
    return memory;
}

/** @brief Check Linux flag, zero-count, descriptor, offset and iovec precedence. */
static void abi_errors(void)
{
    int p[2], q[2];
    CHECK(pipe2(p, O_NONBLOCK) == 0 && pipe2(q, O_NONBLOCK) == 0);
    CHECK(syscall(SYS_splice, -1, (void *)1, -1, (void *)1, 0, ~0u) == 0);
    ERROR(syscall(SYS_tee, -1, -1, 0, ~0u), EINVAL);
    CHECK(tee(-1, -1, 0, 0) == 0);
    ERROR(vsp(-1, NULL, 0, 0), EBADF);
    ERROR(vsp(-1, NULL, 0, 16), EINVAL);
    CHECK(vsp(p[1], (void *)1, 0, 0) == 0);
    ERROR(vsp(p[1], (void *)1, 1025, 0), EINVAL);
    ERROR(vsp(p[1], (void *)1, 1, 0), EFAULT);
    ERROR(splice(p[0], (void *)1, q[1], NULL, 1, 0), ESPIPE);
    ERROR(splice(p[1], NULL, q[0], NULL, 1, 0), EBADF);
    ERROR(tee(p[0], p[1], 1, 0), EINVAL);
    ERROR(splice(p[0], NULL, p[1], NULL, 1, 0), EINVAL);
    ERROR(tee(p[0], q[1], 1, SPLICE_F_NONBLOCK), EAGAIN);
    unsigned char *bytes = mapping(8192);
    struct iovec vector = {bytes, 1};
    ERROR(vsp(p[0], &vector, 1, SPLICE_F_NONBLOCK), EAGAIN);
    vector.iov_len = UINT64_MAX;
    ERROR(vsp(p[1], &vector, 1, 0), EINVAL);
    vector = (struct iovec){(void *)(uintptr_t)(UINT64_MAX - 4), 16};
    ERROR(vsp(p[1], &vector, 1, 0), EFAULT);
    vector = (struct iovec){bytes + 1, 13};
    CHECK(vsp(p[1], &vector, 1, SPLICE_F_GIFT | SPLICE_F_NONBLOCK) == 13);
    CHECK(read(p[0], bytes + 100, 13) == 13);
    CHECK(syscall(SYS_tee, p[0], q[1], 0, 1ULL << 32) == 0);
    close(p[1]);
    CHECK(tee(p[0], q[1], 8, SPLICE_F_NONBLOCK) == 0);
    close(p[0]); close(q[0]); close(q[1]); munmap(bytes, 8192);
    puts("[splice-probe] PASS ABI errors and precedence");
}

/** @brief Verify Linux page-slot fullness after a partial read and a shared tail. */
static void page_slots(void)
{
    int p[2], q[2]; char bytes[4096] = {0}, out[4096];
    CHECK(pipe2(p, O_NONBLOCK) == 0 && pipe2(q, O_NONBLOCK) == 0);
    CHECK(fcntl(p[1], F_SETPIPE_SZ, 4096) == 4096);
    CHECK(write(p[1], bytes, 3000) == 3000 && read(p[0], out, 2000) == 2000);
    CHECK(available(p[0]) == 1000);
    ERROR(write(p[1], bytes, 2000), EAGAIN);
    struct pollfd writable = {p[1], POLLOUT, 0};
    CHECK(poll(&writable, 1, 0) == 0);
    CHECK(read(p[0], out, sizeof(out)) == 1000);
    CHECK(write(p[1], "ABC", 3) == 3 && tee(p[0], q[1], 3, 0) == 3);
    CHECK(write(q[1], "q", 1) == 1);
    CHECK(read(q[0], out, sizeof(out)) == 4 && !memcmp(out, "ABCq", 4));
    CHECK(read(p[0], out, sizeof(out)) == 3 && !memcmp(out, "ABC", 3));
    close(p[0]); close(p[1]); close(q[0]); close(q[1]);
    puts("[splice-probe] PASS page slots and shared-tail isolation");
}

/** @brief Keep page aliases live through tee, partial moves, unmap and source close. */
static void page_lifetime(void)
{
    int p[2], q[2], r[2];
    CHECK(pipe2(p, O_NONBLOCK) == 0 && pipe2(q, O_NONBLOCK) == 0 && pipe2(r, O_NONBLOCK) == 0);
    CHECK(fcntl(p[1], F_SETPIPE_SZ, 8192) == 8192);
    unsigned char *bytes = mapping(8192), expected[8158], out[8192];
    for (unsigned i = 0; i < 8192; ++i) bytes[i] = (unsigned char)(i * 17u + 23u);
    memcpy(expected, bytes + 17, sizeof(expected));
    struct iovec vectors[] = {{bytes + 17, 4079}, {bytes + 4096, 4079}};
    CHECK(vsp(p[1], vectors, 2, SPLICE_F_NONBLOCK) == sizeof(expected));
    CHECK(tee(p[0], q[1], sizeof(expected), 0) == sizeof(expected));
    CHECK(splice(p[0], NULL, r[1], NULL, 37, 0) == 37);
    CHECK(munmap(bytes, 8192) == 0);
    close(p[1]); close(p[0]);
    CHECK(read(q[0], out, sizeof(out)) == sizeof(expected) && !memcmp(out, expected, sizeof(expected)));
    CHECK(read(r[0], out, sizeof(out)) == 37 && !memcmp(out, expected, 37));
    close(q[0]); close(q[1]); close(r[0]); close(r[1]);
    puts("[splice-probe] PASS pin lifetime, tee, partial move, unmap and close");
}

/** @brief Keep a pinned frame stable when fork and subsequent private writes trigger COW. */
static void fork_lifetime(void)
{
    int p[2], control[2];
    CHECK(pipe(p) == 0 && pipe(control) == 0);
    unsigned char *bytes = mapping(4096); memset(bytes, 'A', 4096);
    struct iovec vector = {bytes, 4096};
    CHECK(vsp(p[1], &vector, 1, 0) == 4096);
    pid_t child = fork(); CHECK(child >= 0);
    if (!child) { char command; close(control[1]);
        int ok = read(control[0], &command, 1) == 1 && bytes[0] == 'A'; _exit(ok ? 0 : 1); }
    close(control[0]); bytes[0] = 'B';
    CHECK(write(control[1], "x", 1) == 1); close(control[1]);
    int status; CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    char out[4096]; CHECK(read(p[0], out, sizeof(out)) == sizeof(out) && out[0] == 'A');
    close(p[0]); close(p[1]); munmap(bytes, 4096);
    puts("[splice-probe] PASS fork COW and stable pinned frame");
}

/** @brief Check partial pin faults and atomic consumption of faulting output slices. */
static void vector_faults(void)
{
    int p[2]; CHECK(pipe2(p, O_NONBLOCK) == 0);
    unsigned char *bytes = mapping(8192), out[8192]; memset(bytes, 0x5a, 8192);
    CHECK(mprotect(bytes + 4096, 4096, PROT_NONE) == 0);
    struct iovec vector = {bytes, 8192};
    CHECK(vsp(p[1], &vector, 1, SPLICE_F_NONBLOCK) == 4096);
    CHECK(read(p[0], out, sizeof(out)) == 4096);
    CHECK(write(p[1], out, 8192) == 8192);
    CHECK(vsp(p[0], &vector, 1, SPLICE_F_NONBLOCK) == 4096 && available(p[0]) == 4096);
    CHECK(read(p[0], out, sizeof(out)) == 4096);
    CHECK(write(p[1], out, 4096) == 4096);
    struct iovec split[] = {{bytes, 2048}, {bytes + 4096, 2048}};
    ERROR(vsp(p[0], split, 2, SPLICE_F_NONBLOCK), EFAULT);
    CHECK(available(p[0]) == 4096);
    close(p[0]); close(p[1]); munmap(bytes, 8192);
    puts("[splice-probe] PASS vector faults and committed page boundaries");
}

/** @brief Exercise regular-file offsets, append rejection, EOF and device endpoints. */
static void file_offsets(void)
{
    int p[2]; CHECK(pipe2(p, O_NONBLOCK) == 0);
    char path[] = "/tmp/reliefnt-splice-XXXXXX";
    int file = mkstemp(path); CHECK(file >= 0); unlink(path);
    unsigned char data[8192], out[8192];
    for (unsigned i = 0; i < sizeof(data); ++i) data[i] = (unsigned char)(i * 7u + 5u);
    CHECK(write(file, data, sizeof(data)) == sizeof(data) && lseek(file, 9, SEEK_SET) == 9);
    loff_t input = 17;
    long copied = splice(file, &input, p[1], NULL, 7000, SPLICE_F_NONBLOCK);
    CHECK(copied > 0 && copied <= 7000 && input == 17 + copied && lseek(file, 0, SEEK_CUR) == 9);
    CHECK(read(p[0], out, sizeof(out)) == copied && !memcmp(out, data + 17, copied));
    CHECK(write(p[1], data, 4096) == 4096);
    loff_t output = 21;
    copied = splice(p[0], NULL, file, &output, 4096, SPLICE_F_NONBLOCK);
    CHECK(copied == 4096 && output == 4117 && lseek(file, 0, SEEK_CUR) == 9);
    CHECK(pread(file, out, copied, 21) == copied && !memcmp(out, data, copied));
    CHECK(write(p[1], data, 37) == 37 && fcntl(file, F_SETFL, O_APPEND) == 0);
    ERROR(splice(p[0], NULL, file, NULL, 37, 0), EINVAL);
    CHECK(available(p[0]) == 37 && fcntl(file, F_SETFL, 0) == 0);
    loff_t *readonly = (loff_t *)mapping(4096); *readonly = 0;
    CHECK(mprotect(readonly, 4096, PROT_READ) == 0);
    ERROR(splice(p[0], NULL, file, readonly, 37, 0), EFAULT);
    CHECK(available(p[0]) == 0 && pread(file, out, 37, 0) == 37 && !memcmp(data, out, 37));
    munmap(readonly, 4096);
    input = -1; ERROR(splice(file, &input, p[1], NULL, 1, 0), EINVAL);
    input = 8192; CHECK(splice(file, &input, p[1], NULL, 1, 0) == 0);
    int zero = open("/dev/zero", O_RDONLY), null = open("/dev/null", O_WRONLY);
    CHECK(zero >= 0 && null >= 0);
    CHECK(splice(zero, NULL, p[1], NULL, 13, 0) == 13);
    CHECK(splice(p[0], NULL, null, NULL, 13, 0) == 13);
    input = 19; output = 23;
    CHECK(splice(zero, &input, p[1], NULL, 13, 0) == 13 && input == 19);
    CHECK(splice(p[0], NULL, null, &output, 13, 0) == 13 && output == 23);
    CHECK(vsp(file, NULL, 0, 0) == 0);
    struct iovec vector = {data, 1}; ERROR(vsp(file, &vector, 1, 0), EBADF);
    close(zero); close(null); close(file); close(p[0]); close(p[1]);
    puts("[splice-probe] PASS files, explicit offsets, append, publication faults, EOF and devices");
}

/** @brief Preserve anonymous file offsets, contents and seals through both splice directions. */
static void anonymous_files(void)
{
    int file = memfd_create("splice-probe", MFD_ALLOW_SEALING), p[2];
    CHECK(file >= 0 && pipe(p) == 0);
    unsigned char data[4096], out[4096];
    memset(data, 0x76, sizeof(data));
    CHECK(write(p[1], data, sizeof(data)) == sizeof(data));
    loff_t offset = 17;
    CHECK(splice(p[0], NULL, file, &offset, sizeof(data), 0) == sizeof(data));
    CHECK(offset == 4113 && lseek(file, 0, SEEK_CUR) == 0);
    offset = 17;
    CHECK(splice(file, &offset, p[1], NULL, sizeof(data), 0) == sizeof(data));
    CHECK(offset == 4113 && read(p[0], out, sizeof(out)) == sizeof(out));
    CHECK(!memcmp(data, out, sizeof(out)));
    CHECK(fcntl(file, F_ADD_SEALS, F_SEAL_GROW) == 0);
    CHECK(write(p[1], data, sizeof(data)) == sizeof(data));
    offset = 4113;
    ERROR(splice(p[0], NULL, file, &offset, sizeof(data), 0), EPERM);
    CHECK(offset == 4113 && available(p[0]) == sizeof(data));
    CHECK(fcntl(file, F_ADD_SEALS, F_SEAL_WRITE) == 0);
    offset = 0;
    ERROR(splice(p[0], NULL, file, &offset, sizeof(data), 0), EPERM);
    CHECK(offset == 0 && available(p[0]) == sizeof(data));
    close(file); close(p[0]); close(p[1]);
    puts("[splice-probe] PASS memfd offsets, sparse data and inode seals");
}

/** @brief Match zero/full/null endpoint support and reject unsupported device directions. */
static void device_directions(void)
{
    int p[2];
    CHECK(pipe2(p, O_NONBLOCK) == 0);
    int zero = open("/dev/zero", O_WRONLY), full = open("/dev/full", O_RDWR);
    int null = open("/dev/null", O_RDONLY);
    CHECK(zero >= 0 && full >= 0 && null >= 0);
    CHECK(splice(full, NULL, p[1], NULL, 19, 0) == 19);
    CHECK(splice(p[0], NULL, zero, NULL, 19, 0) == 19);
    CHECK(write(p[1], "x", 1) == 1);
    ERROR(splice(p[0], NULL, full, NULL, 1, 0), EINVAL);
    CHECK(available(p[0]) == 1);
    ERROR(splice(null, NULL, p[1], NULL, 1, 0), EINVAL);
    close(zero); close(full); close(null); close(p[0]); close(p[1]);
    puts("[splice-probe] PASS zero/full/null supported directions");
}

/** @brief Transfer data in both directions between UNIX streams and pipes. */
static void socket_paths(void)
{
    int p[2], sockets[2]; char bytes[4096], out[4096]; memset(bytes, 0x6c, sizeof(bytes));
    CHECK(pipe2(p, O_NONBLOCK) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    CHECK(write(sockets[1], bytes, sizeof(bytes)) == sizeof(bytes));
    CHECK(splice(sockets[0], NULL, p[1], NULL, sizeof(bytes), SPLICE_F_NONBLOCK) == sizeof(bytes));
    CHECK(read(p[0], out, sizeof(out)) == sizeof(out) && !memcmp(out, bytes, sizeof(out)));
    CHECK(write(p[1], bytes, sizeof(bytes)) == sizeof(bytes));
    CHECK(splice(p[0], NULL, sockets[0], NULL, sizeof(bytes), SPLICE_F_NONBLOCK) == sizeof(bytes));
    CHECK(read(sockets[1], out, sizeof(out)) == sizeof(out) && !memcmp(out, bytes, sizeof(out)));
    ERROR(splice(sockets[0], NULL, p[1], NULL, 1, SPLICE_F_NONBLOCK), EAGAIN);
    loff_t offset = 0; ERROR(splice(sockets[0], &offset, p[1], NULL, 1, SPLICE_F_NONBLOCK), EINVAL);
    close(sockets[0]); close(sockets[1]); close(p[0]); close(p[1]);
    puts("[splice-probe] PASS UNIX socket input and output");
}

/** @brief Send exact data through both TCP splice directions over the loopback device. */
static void tcp_paths(void)
{
    int control = socket(AF_INET, SOCK_DGRAM, 0); CHECK(control >= 0);
    struct ifreq interface = {0}; strcpy(interface.ifr_name, "lo");
    CHECK(ioctl(control, SIOCGIFFLAGS, &interface) == 0);
    if (!(interface.ifr_flags & IFF_UP)) {
        interface.ifr_flags |= IFF_UP; CHECK(ioctl(control, SIOCSIFFLAGS, &interface) == 0);
    }
    close(control);
    int listener = socket(AF_INET, SOCK_STREAM, 0), client = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(listener >= 0 && client >= 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(bind(listener, (void *)&address, sizeof(address)) == 0 && listen(listener, 1) == 0);
    socklen_t size = sizeof(address); CHECK(getsockname(listener, (void *)&address, &size) == 0);
    CHECK(connect(client, (void *)&address, size) == 0);
    int server = accept(listener, NULL, NULL), p[2]; CHECK(server >= 0 && pipe(p) == 0);
    unsigned char bytes[4096], out[4096]; memset(bytes, 0x92, sizeof(bytes));
    CHECK(write(client, bytes, sizeof(bytes)) == sizeof(bytes));
    size_t copied = 0;
    while (copied < sizeof(bytes)) {
        ssize_t count = splice(server, NULL, p[1], NULL, sizeof(bytes) - copied, 0); CHECK(count > 0);
        CHECK(read(p[0], out + copied, count) == count); copied += count;
    }
    CHECK(!memcmp(bytes, out, sizeof(out)) && write(p[1], bytes, sizeof(bytes)) == sizeof(bytes));
    CHECK(splice(p[0], NULL, server, NULL, sizeof(bytes), SPLICE_F_MORE) == sizeof(bytes));
    CHECK(recv(client, out, sizeof(out), MSG_WAITALL) == sizeof(out) && !memcmp(bytes, out, sizeof(out)));
    CHECK(fcntl(server, F_SETFL, O_NONBLOCK) == 0);
    ERROR(splice(server, NULL, p[1], NULL, 1, 0), EAGAIN);
    CHECK(shutdown(client, SHUT_WR) == 0 && splice(server, NULL, p[1], NULL, 1, 0) == 0);
    close(client); close(server); close(listener); close(p[0]); close(p[1]);
    puts("[splice-probe] PASS TCP loopback, both directions, nonblocking and EOF");
}

/** @brief Preserve multi-page UNIX messages and multi-slot UDP datagrams on output. */
static void packet_paths(void)
{
    unsigned char *bytes = mapping(8192), out[8192];
    for (unsigned i = 0; i < 8192; ++i) bytes[i] = (unsigned char)(i * 13u + i / 4096u);
    int types[] = {SOCK_DGRAM, SOCK_SEQPACKET};
    for (unsigned i = 0; i < 2; ++i) {
        int sockets[2], p[2];
        CHECK(socketpair(AF_UNIX, types[i] | SOCK_NONBLOCK, 0, sockets) == 0);
        CHECK(pipe2(p, O_NONBLOCK) == 0 && fcntl(p[1], F_SETPIPE_SZ, 8192) == 8192);
        CHECK(write(p[1], bytes, 8192) == 8192);
        CHECK(splice(p[0], NULL, sockets[0], NULL, 8192, 0) == 8192);
        CHECK(recv(sockets[1], out, sizeof(out), MSG_DONTWAIT) == 8192);
        CHECK(!memcmp(out, bytes, 8192) && available(p[0]) == 0);
        ERROR(recv(sockets[1], out, sizeof(out), MSG_DONTWAIT), EAGAIN);
        CHECK(send(sockets[1], bytes, 8192, 0) == 8192);
        CHECK(splice(sockets[0], NULL, p[1], NULL, 8192, SPLICE_F_NONBLOCK) == 8192);
        CHECK(read(p[0], out, sizeof(out)) == 8192 && !memcmp(out, bytes, 8192));
        CHECK(fcntl(p[1], F_SETPIPE_SZ, 4096) == 4096);
        CHECK(send(sockets[1], bytes, 8192, 0) == 8192);
        CHECK(splice(sockets[0], NULL, p[1], NULL, 8192, SPLICE_F_NONBLOCK) == 4096);
        CHECK(read(p[0], out, sizeof(out)) == 4096 && !memcmp(out, bytes, 4096));
        ERROR(recv(sockets[0], out, sizeof(out), MSG_DONTWAIT), EAGAIN);
        close(sockets[0]); close(sockets[1]); close(p[0]); close(p[1]);
    }
    int sender = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    int receiver = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0), p[2];
    CHECK(sender >= 0 && receiver >= 0 && pipe(p) == 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(bind(receiver, (void *)&address, sizeof(address)) == 0);
    socklen_t size = sizeof(address);
    CHECK(getsockname(receiver, (void *)&address, &size) == 0);
    CHECK(connect(sender, (void *)&address, size) == 0);
    struct iovec vectors[] = {{bytes, 600}, {bytes + 4096, 600}};
    CHECK(vsp(p[1], vectors, 2, 0) == 1200);
    CHECK(splice(p[0], NULL, sender, NULL, 1200, 0) == 1200);
    struct pollfd packet = {receiver, POLLIN, 0};
    CHECK(poll(&packet, 1, 2000) == 1);
    CHECK(recv(receiver, out, sizeof(out), MSG_DONTWAIT) == 1200);
    CHECK(!memcmp(out, bytes, 600) && !memcmp(out + 600, bytes + 4096, 600));
    ERROR(recv(receiver, out, sizeof(out), MSG_DONTWAIT), EAGAIN);
    size = sizeof(address);
    CHECK(getsockname(sender, (void *)&address, &size) == 0);
    CHECK(connect(receiver, (void *)&address, size) == 0);
    CHECK(send(receiver, bytes, 1200, 0) == 1200);
    CHECK(splice(sender, NULL, p[1], NULL, 1200, 0) == 1200);
    CHECK(read(p[0], out, sizeof(out)) == 1200 && !memcmp(out, bytes, 1200));
    CHECK(send(receiver, bytes, 1200, 0) == 1200);
    CHECK(splice(sender, NULL, p[1], NULL, 17, 0) == 17);
    CHECK(read(p[0], out, sizeof(out)) == 17 && !memcmp(out, bytes, 17));
    ERROR(recv(sender, out, sizeof(out), MSG_DONTWAIT), EAGAIN);
    close(sender); close(receiver); close(p[0]); close(p[1]);
    munmap(bytes, 8192);
    puts("[splice-probe] PASS UNIX/UDP packet input, output, message boundaries and truncation");
}

/** @brief Use named FIFO endpoints through unlink while preserving shared pages. */
static void named_fifo(void)
{
    char directory[] = "/tmp/reliefnt-splice-fifo-XXXXXX", path[128];
    CHECK(mkdtemp(directory) != NULL); snprintf(path, sizeof(path), "%s/data", directory);
    CHECK(mkfifo(path, 0600) == 0);
    int reader = open(path, O_RDONLY | O_NONBLOCK), writer = open(path, O_WRONLY | O_NONBLOCK), p[2];
    CHECK(reader >= 0 && writer >= 0 && pipe2(p, O_NONBLOCK) == 0);
    CHECK(unlink(path) == 0 && rmdir(directory) == 0);
    unsigned char *bytes = mapping(4096), out[4096]; memset(bytes, 0x34, 4096);
    struct iovec vector = {bytes, 4096};
    CHECK(vsp(writer, &vector, 1, 0) == 4096 && tee(reader, p[1], 4096, 0) == 4096);
    CHECK(munmap(bytes, 4096) == 0); close(writer); close(reader);
    CHECK(read(p[0], out, 4096) == 4096 && out[0] == 0x34 && out[4095] == 0x34);
    close(p[0]); close(p[1]);
    puts("[splice-probe] PASS named FIFO, unlink, tee and retained pages");
}

/** @brief Keep pages published by a process alive after its complete MM teardown. */
static void exiting_producer(void)
{
    int p[2]; CHECK(pipe(p) == 0);
    pid_t child = fork(); CHECK(child >= 0);
    if (!child) {
        close(p[0]); unsigned char *bytes = mapping(8192); memset(bytes, 0x63, 8192);
        struct iovec vector = {bytes, 8192}; _exit(vsp(p[1], &vector, 1, 0) == 8192 ? 0 : 1);
    }
    close(p[1]); int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    unsigned char out[8192];
    CHECK(read(p[0], out, sizeof(out)) == sizeof(out));
    for (unsigned i = 0; i < sizeof(out); ++i) CHECK(out[i] == 0x63);
    CHECK(read(p[0], out, 1) == 0); close(p[0]);
    puts("[splice-probe] PASS pinned pages after producer exit");
}

static volatile sig_atomic_t signals_seen;
/** @brief Record a caught interruption without modifying pipe data. */
static void caught(int signal) { (void)signal; ++signals_seen; }

/** @brief Follow socket OFD nonblocking policy, interruption and restart on a full sender. */
static void socket_backpressure(void)
{
    for (unsigned restart = 0; restart < 2; ++restart) {
        int sockets[2], p[2], ready[2], done[2];
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0 && pipe(p) == 0);
        CHECK(pipe(ready) == 0 && pipe(done) == 0);
        unsigned char bytes[4096] = {0};
        unsigned filled = 0;
        for (;;) {
            ssize_t result = send(sockets[0], bytes, sizeof(bytes), MSG_DONTWAIT);
            if (result < 0) { CHECK(errno == EAGAIN); break; }
            CHECK(result > 0 && filled < 16 * 1024 * 1024);
            filled += (unsigned)result;
        }
        CHECK(write(p[1], "x", 1) == 1 && fcntl(sockets[0], F_SETFL, O_NONBLOCK) == 0);
        ERROR(splice(p[0], NULL, sockets[0], NULL, 1, 0), EAGAIN);
        CHECK(available(p[0]) == 1 && fcntl(sockets[0], F_SETFL, 0) == 0);
        struct sigaction action = {.sa_handler = caught, .sa_flags = restart ? SA_RESTART : 0};
        sigemptyset(&action.sa_mask);
        CHECK(sigaction(SIGUSR1, &action, NULL) == 0);
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            close(ready[0]); close(done[0]);
            if (write(ready[1], "r", 1) != 1) _exit(2);
            errno = 0;
            long result = splice(p[0], NULL, sockets[0], NULL, 1, SPLICE_F_NONBLOCK);
            int report[] = {(int)result, errno, signals_seen};
            if (write(done[1], report, sizeof(report)) != sizeof(report)) _exit(3);
            _exit(0);
        }
        close(ready[1]); close(done[1]);
        char byte;
        CHECK(read(ready[0], &byte, 1) == 1);
        struct pollfd completion = {done[0], POLLIN, 0};
        CHECK(poll(&completion, 1, 40) == 0 && kill(child, SIGUSR1) == 0);
        if (restart) {
            CHECK(poll(&completion, 1, 40) == 0);
            while (filled) {
                size_t length = filled < sizeof(bytes) ? filled : sizeof(bytes);
                ssize_t result = read(sockets[1], bytes, length);
                CHECK(result > 0);
                filled -= (unsigned)result;
            }
        }
        CHECK(poll(&completion, 1, 2000) == 1);
        int report[3], status;
        CHECK(read(done[0], report, sizeof(report)) == sizeof(report));
        CHECK(restart ? report[0] == 1 : (report[0] == -1 && report[1] == EINTR));
        CHECK(report[2] == 1 && available(p[0]) == (restart ? 0 : 1));
        CHECK(!(fcntl(sockets[0], F_GETFL) & O_NONBLOCK));
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
        close(sockets[0]); close(sockets[1]); close(p[0]); close(p[1]);
        close(ready[0]); close(done[0]);
    }
    puts("[splice-probe] PASS socket OFD nonblocking, full sender EINTR and SA_RESTART");
}

/** @brief Verify each splice-family operation sleeps, interrupts and restarts on the real entry. */
static void blocking_signals(void)
{
    struct sigaction action = {.sa_handler = caught}; sigemptyset(&action.sa_mask);
    for (unsigned kind = 0; kind < 3; ++kind) for (unsigned restart = 0; restart < 2; ++restart) {
        int source[2], target[2], ready[2], done[2];
        CHECK(pipe(source) == 0 && pipe(target) == 0 && pipe(ready) == 0 && pipe(done) == 0);
        action.sa_flags = restart ? SA_RESTART : 0;
        CHECK(sigaction(SIGUSR1, &action, NULL) == 0);
        pid_t child = fork(); CHECK(child >= 0);
        if (!child) {
            close(ready[0]); close(done[0]);
            char byte = 0; struct iovec vector = {&byte, 1};
            if (write(ready[1], "r", 1) != 1) _exit(2);
            errno = 0;
            long result = kind == 0 ? splice(source[0], NULL, target[1], NULL, 1, 0) :
                kind == 1 ? tee(source[0], target[1], 1, 0) : vsp(source[0], &vector, 1, 0);
            int report[3] = {(int)result, errno, signals_seen};
            if (write(done[1], report, sizeof(report)) != sizeof(report)) _exit(3);
            _exit(0);
        }
        close(ready[1]); close(done[1]); char byte;
        CHECK(read(ready[0], &byte, 1) == 1);
        struct pollfd completion = {done[0], POLLIN, 0};
        CHECK(poll(&completion, 1, 40) == 0 && kill(child, SIGUSR1) == 0);
        if (restart) {
            CHECK(poll(&completion, 1, 40) == 0);
            CHECK(write(source[1], "x", 1) == 1);
        }
        CHECK(poll(&completion, 1, 2000) == 1);
        int report[3], status;
        CHECK(read(done[0], report, sizeof(report)) == sizeof(report));
        CHECK(restart ? report[0] == 1 : (report[0] == -1 && report[1] == EINTR));
        CHECK(report[2] == 1 && waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
        close(source[0]); close(source[1]); close(target[0]); close(target[1]); close(ready[0]); close(done[0]);
    }
    puts("[splice-probe] PASS blocking, EINTR and SA_RESTART across all three calls");
}

/** @brief Check full-pipe writes, interruption, restart and vmsplice's flag-only nonblocking policy. */
static void blocking_writers(void)
{
    struct sigaction action = {.sa_handler = caught};
    sigemptyset(&action.sa_mask);
    for (unsigned kind = 0; kind < 3; ++kind) {
        for (unsigned restart = 0; restart < 2; ++restart) {
            int source[2], target[2], ready[2], done[2];
            unsigned char data[4096] = {0};
            CHECK(pipe(source) == 0 && pipe(target) == 0);
            CHECK(pipe(ready) == 0 && pipe(done) == 0);
            CHECK(fcntl(target[1], F_SETPIPE_SZ, 4096) == 4096);
            CHECK(write(target[1], data, sizeof(data)) == sizeof(data));
            CHECK(write(source[1], "s", 1) == 1);
            if (kind == 2) CHECK(fcntl(target[1], F_SETFL, O_NONBLOCK) == 0);
            action.sa_flags = restart ? SA_RESTART : 0;
            CHECK(sigaction(SIGUSR1, &action, NULL) == 0);
            pid_t child = fork();
            CHECK(child >= 0);
            if (!child) {
                close(ready[0]);
                close(done[0]);
                struct iovec vector = {data, 1};
                if (write(ready[1], "r", 1) != 1) _exit(2);
                errno = 0;
                long result;
                if (kind == 0) result = splice(source[0], NULL, target[1], NULL, 1, 0);
                else if (kind == 1) result = tee(source[0], target[1], 1, 0);
                else result = vsp(target[1], &vector, 1, 0);
                int report[] = {(int)result, errno, signals_seen};
                if (write(done[1], report, sizeof(report)) != sizeof(report)) _exit(3);
                _exit(0);
            }
            close(ready[1]);
            close(done[1]);
            char byte;
            CHECK(read(ready[0], &byte, 1) == 1);
            struct pollfd completion = {done[0], POLLIN, 0};
            CHECK(poll(&completion, 1, 40) == 0 && kill(child, SIGUSR1) == 0);
            if (restart) {
                CHECK(poll(&completion, 1, 40) == 0);
                CHECK(read(target[0], data, sizeof(data)) == sizeof(data));
            }
            CHECK(poll(&completion, 1, 2000) == 1);
            int report[3], status;
            CHECK(read(done[0], report, sizeof(report)) == sizeof(report));
            CHECK(restart ? report[0] == 1 : (report[0] == -1 && report[1] == EINTR));
            CHECK(report[2] == 1);
            CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
            CHECK(available(target[0]) == (restart ? 1 : 4096));
            CHECK(available(source[0]) == ((restart && kind == 0) ? 0 : 1));
            close(source[0]); close(source[1]); close(target[0]); close(target[1]);
            close(ready[0]); close(done[0]);
        }
    }
    puts("[splice-probe] PASS full-pipe waits, EINTR, SA_RESTART and vmsplice O_NONBLOCK");
}

/** @brief Require EPIPE and one SIGPIPE when page publication has no readers. */
static void broken_readers(void)
{
    struct sigaction action = {.sa_handler = caught}, previous;
    sigemptyset(&action.sa_mask);
    CHECK(sigaction(SIGPIPE, &action, &previous) == 0);
    unsigned char *bytes = mapping(4096);
    struct iovec vector = {bytes, 1};
    for (unsigned kind = 0; kind < 3; ++kind) {
        int source[2], target[2];
        CHECK(pipe(source) == 0 && pipe(target) == 0);
        CHECK(write(source[1], "s", 1) == 1 && close(target[0]) == 0);
        sig_atomic_t before = signals_seen;
        if (kind == 0) ERROR(splice(source[0], NULL, target[1], NULL, 1, 0), EPIPE);
        else if (kind == 1) ERROR(tee(source[0], target[1], 1, 0), EPIPE);
        else ERROR(vsp(target[1], &vector, 1, 0), EPIPE);
        CHECK(signals_seen == before + 1 && available(source[0]) == 1);
        close(source[0]); close(source[1]); close(target[1]);
    }
    CHECK(sigaction(SIGPIPE, &previous, NULL) == 0 && munmap(bytes, 4096) == 0);
    signals_seen = 0;
    puts("[splice-probe] PASS broken readers and SIGPIPE");
}

/** @brief Exercise preexisting COW, read-only pins and shared mapping visibility. */
static void mapping_modes(void)
{
    int p[2], control[2];
    CHECK(pipe(p) == 0 && pipe(control) == 0);
    unsigned char *bytes = mapping(4096), out[4096];
    memset(bytes, 'A', 4096);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(control[1]);
        char command;
        int ok = read(control[0], &command, 1) == 1 && bytes[0] == 'A';
        _exit(ok ? 0 : 1);
    }
    close(control[0]);
    struct iovec vector = {bytes, 4096};
    CHECK(vsp(p[1], &vector, 1, 0) == 4096);
    bytes[0] = 'B';
    CHECK(read(p[0], out, sizeof(out)) == sizeof(out) && out[0] == 'A');
    CHECK(write(control[1], "x", 1) == 1 && close(control[1]) == 0);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(mprotect(bytes, 4096, PROT_READ) == 0);
    CHECK(vsp(p[1], &vector, 1, 0) == 4096);
    CHECK(read(p[0], out, sizeof(out)) == sizeof(out) && out[0] == 'B');
    CHECK(munmap(bytes, 4096) == 0);
    bytes = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(bytes != MAP_FAILED);
    memset(bytes, 'C', 4096);
    vector.iov_base = bytes;
    CHECK(vsp(p[1], &vector, 1, 0) == 4096);
    bytes[0] = 'D';
    CHECK(read(p[0], out, sizeof(out)) == sizeof(out) && out[0] == 'D');
    CHECK(munmap(bytes, 4096) == 0);
    close(p[0]); close(p[1]);
    puts("[splice-probe] PASS preexisting COW, read-only pins and shared mappings");
}

/** @brief Require the ordered inode notifications from one completed operation. */
static void notification_batch(int fd, const int *watches, const uint32_t *masks, unsigned count)
{
    _Alignas(struct inotify_event) unsigned char events[512];
    ssize_t length = read(fd, events, sizeof(events));
    CHECK(length > 0);
    size_t position = 0;
    unsigned index = 0;
    while (position < (size_t)length) {
        const struct inotify_event *event = (void *)(events + position);
        CHECK(index < count && event->wd == watches[index] && event->mask == masks[index]);
        position += sizeof(*event) + event->len;
        ++index;
    }
    CHECK(index == count && position == (size_t)length);
    ERROR(read(fd, events, sizeof(events)), EAGAIN);
}

/** @brief Check completion notifications including tee ordering and offset publication faults. */
static void inode_notifications(void)
{
    char directory[] = "/tmp/reliefnt-splice-notify-XXXXXX", paths[2][128];
    CHECK(mkdtemp(directory) != NULL);
    int notify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC), endpoints[2], watches[2];
    CHECK(notify >= 0);
    for (unsigned i = 0; i < 2; ++i) {
        snprintf(paths[i], sizeof(paths[i]), "%s/fifo%u", directory, i);
        CHECK(mkfifo(paths[i], 0600) == 0);
        endpoints[i] = open(paths[i], O_RDWR | O_NONBLOCK);
        CHECK(endpoints[i] >= 0);
        watches[i] = inotify_add_watch(notify, paths[i], IN_ACCESS | IN_MODIFY);
        CHECK(watches[i] >= 0);
    }
    unsigned char *bytes = mapping(4096);
    bytes[0] = 'q';
    struct iovec vector = {bytes, 1};
    CHECK(vsp(endpoints[0], &vector, 1, 0) == 1);
    notification_batch(notify, watches, (uint32_t[]){IN_MODIFY}, 1);
    CHECK(tee(endpoints[0], endpoints[1], 1, 0) == 1);
    notification_batch(notify, watches, (uint32_t[]){IN_ACCESS, IN_MODIFY}, 2);
    CHECK(splice(endpoints[0], NULL, endpoints[1], NULL, 1, 0) == 1);
    notification_batch(notify, (int[]){watches[1], watches[0]}, (uint32_t[]){IN_MODIFY, IN_ACCESS}, 2);
    vector.iov_len = 2;
    CHECK(vsp(endpoints[1], &vector, 1, 0) == 2);
    notification_batch(notify, watches + 1, (uint32_t[]){IN_MODIFY}, 1);
    /* O_RDWR selects publication, so use a separate read-only description. */
    int reader = open(paths[1], O_RDONLY | O_NONBLOCK);
    CHECK(reader >= 0 && vsp(reader, &vector, 1, 0) == 2);
    notification_batch(notify, watches + 1, (uint32_t[]){IN_ACCESS}, 1);
    close(reader);
    char file_path[128];
    snprintf(file_path, sizeof(file_path), "%s/file", directory);
    int file = open(file_path, O_CREAT | O_RDWR, 0600);
    CHECK(file >= 0);
    int file_watch = inotify_add_watch(notify, file_path, IN_ACCESS | IN_MODIFY);
    CHECK(file_watch >= 0);
    loff_t *offset = (loff_t *)mapping(4096);
    *offset = 0;
    CHECK(mprotect(offset, 4096, PROT_READ) == 0);
    ERROR(splice(endpoints[1], NULL, file, offset, 2, 0), EFAULT);
    notification_batch(notify, (int[]){file_watch, watches[1]}, (uint32_t[]){IN_MODIFY, IN_ACCESS}, 2);
    CHECK(munmap(offset, 4096) == 0 && munmap(bytes, 4096) == 0);
    close(file); close(notify);
    CHECK(unlink(file_path) == 0);
    for (unsigned i = 0; i < 2; ++i) {
        close(endpoints[i]);
        CHECK(unlink(paths[i]) == 0);
    }
    CHECK(rmdir(directory) == 0);
    puts("[splice-probe] PASS inode notifications and offset publication faults");
}

struct reuse_call { int input, output, ready, done; };
/** @brief Enter a blocking splice while another thread reuses its numeric input descriptor. */
static void *reuse_worker(void *argument)
{
    struct reuse_call *call = argument; char marker = 'r';
    if (write(call->ready, &marker, 1) != 1) return NULL;
    long result = splice(call->input, NULL, call->output, NULL, 1, 0);
    (void)write(call->done, &result, sizeof(result));
    return NULL;
}

/** @brief Require an admitted call to continue through its original open-file description. */
static void descriptor_reuse(void)
{
    int p[2], q[2], replacement[2], ready[2], done[2];
    CHECK(pipe(p) == 0 && pipe(q) == 0 && pipe(replacement) == 0 && pipe(ready) == 0 && pipe(done) == 0);
    struct reuse_call call = {p[0], q[1], ready[1], done[1]}; pthread_t worker;
    CHECK(pthread_create(&worker, NULL, reuse_worker, &call) == 0);
    char byte; CHECK(read(ready[0], &byte, 1) == 1);
    struct pollfd completion = {done[0], POLLIN, 0}; CHECK(poll(&completion, 1, 60) == 0);
    CHECK(close(p[0]) == 0 && dup2(replacement[0], p[0]) == p[0]);
    CHECK(write(p[1], "o", 1) == 1);
    CHECK(poll(&completion, 1, 2000) == 1);
    long result; CHECK(read(done[0], &result, sizeof(result)) == sizeof(result) && result == 1);
    CHECK(pthread_join(worker, NULL) == 0 && read(q[0], &byte, 1) == 1 && byte == 'o');
    close(p[0]); close(p[1]); close(q[0]); close(q[1]); close(replacement[0]); close(replacement[1]);
    close(ready[0]); close(ready[1]); close(done[0]); close(done[1]);
    puts("[splice-probe] PASS blocked OFD identity through close and FD reuse");
}

/** @brief Generate deterministic randomized operations independently of libc rand. */
static uint32_t next_random(uint32_t *state)
{ *state = *state * 1664525u + 1013904223u; return *state; }

/** @brief Compare mixed ordinary, splice, tee and vmsplice operations against byte queues. */
static void randomized_queues(void)
{
    int pipes[3][2]; unsigned used[3] = {0}; unsigned char model[3][8192], data[8192], out[8192];
    uint32_t random = 0x8192;
    for (unsigned i = 0; i < 3; ++i) {
        CHECK(pipe2(pipes[i], O_NONBLOCK) == 0 && fcntl(pipes[i][1], F_SETPIPE_SZ, 8192) == 8192);
    }
    for (unsigned iteration = 0; iteration < 512; ++iteration) {
        unsigned operation = next_random(&random) % 5, source = next_random(&random) % 3;
        unsigned target = (source + 1 + next_random(&random) % 2) % 3;
        unsigned count = 1 + next_random(&random) % 6000;
        for (unsigned i = 0; i < count; ++i) data[i] = (unsigned char)(iteration * 31 + i);
        errno = 0; long result;
        if (operation == 0) result = write(pipes[target][1], data, count);
        else if (operation == 1) result = read(pipes[source][0], out, count);
        else if (operation == 2) result = tee(pipes[source][0], pipes[target][1], count, SPLICE_F_NONBLOCK);
        else if (operation == 3) result = splice(pipes[source][0], NULL, pipes[target][1], NULL, count, SPLICE_F_NONBLOCK);
        else {
            unsigned char *page = mapping(8192); memcpy(page + 7, data, count);
            struct iovec vector = {page + 7, count};
            result = vsp(pipes[target][1], &vector, 1, SPLICE_F_NONBLOCK);
            CHECK(munmap(page, 8192) == 0);
        }
        if (result < 0) CHECK(errno == EAGAIN);
        else {
            CHECK(result > 0 && result <= count);
            if (operation == 0 || operation == 4) {
                CHECK(used[target] + (unsigned long)result <= sizeof(model[target]));
                memcpy(model[target] + used[target], data, result); used[target] += result;
            } else {
                CHECK((unsigned long)result <= used[source]);
                if (operation == 1) CHECK(!memcmp(out, model[source], result));
                else {
                    CHECK(used[target] + (unsigned long)result <= sizeof(model[target]));
                    memcpy(model[target] + used[target], model[source], result); used[target] += result;
                }
                if (operation != 2) {
                    used[source] -= result; memmove(model[source], model[source] + result, used[source]);
                }
            }
        }
        for (unsigned i = 0; i < 3; ++i) CHECK(available(pipes[i][0]) == (int)used[i]);
    }
    for (unsigned i = 0; i < 3; ++i) {
        if (used[i]) CHECK(read(pipes[i][0], out, sizeof(out)) == used[i] && !memcmp(out, model[i], used[i]));
        close(pipes[i][0]); close(pipes[i][1]);
    }
    puts("[splice-probe] PASS 512 mixed-operation queue model steps");
}

/** @brief Measure repeated pinned-page publication and consumption with exact data checks. */
static void throughput(void)
{
    int p[2]; CHECK(pipe(p) == 0);
    unsigned char *bytes = mapping(8192), out[8192]; memset(bytes, 0x7d, 8192);
    struct iovec vector = {bytes, 8192}; struct timespec start, end;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
    for (unsigned i = 0; i < 1024; ++i) {
        CHECK(vsp(p[1], &vector, 1, 0) == 8192);
        CHECK(read(p[0], out, 8192) == 8192 && out[0] == 0x7d && out[8191] == 0x7d);
    }
    CHECK(clock_gettime(CLOCK_MONOTONIC, &end) == 0);
    uint64_t ns = (uint64_t)(end.tv_sec - start.tv_sec) * 1000000000ULL + end.tv_nsec - start.tv_nsec;
    printf("[splice-probe] BENCH bytes=8388608 ns=%llu MiB_per_s=%.2f\n", (unsigned long long)ns, 8e9 / (double)ns);
    close(p[0]); close(p[1]); munmap(bytes, 8192);
}

/** @brief Run the identical native ABI contract on Linux and ReliefNT. */
int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0); signal(SIGPIPE, SIG_IGN); alarm(30);
    abi_errors(); page_slots(); page_lifetime(); fork_lifetime(); vector_faults();
    file_offsets(); anonymous_files(); device_directions();
    socket_paths(); socket_backpressure(); tcp_paths(); packet_paths(); named_fifo(); exiting_producer();
    blocking_signals(); blocking_writers(); broken_readers(); mapping_modes();
    inode_notifications(); descriptor_reuse(); randomized_queues(); throughput();
    printf("[splice-probe] DONE checks=%u failures=%u\n", checks, failures);
    return failures ? 1 : 0;
}
