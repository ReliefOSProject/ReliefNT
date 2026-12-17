/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <inttypes.h>
#include <linux/fuse.h>
#include <linux/posix_acl.h>
#include <linux/posix_acl_xattr.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/mman.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>


static void child_ok(pid_t pid)
{
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void append(char marker)
{
    int fd = open("/mnt/append", O_WRONLY | O_APPEND | O_DSYNC);
    assert(fd >= 0);
    char record[32];
    memset(record, marker, sizeof(record));
    for (int i=0; i<80; ++i) assert(write(fd, record, sizeof(record)) == sizeof(record));
    assert(close(fd) == 0);
}

static void check_shared_mapping(void)
{
    long page = sysconf(_SC_PAGESIZE);
    assert(page == 4096);
    int fd = open("/mnt/shared", O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0);
    assert(ftruncate(fd, 2 * page + 2) == 0);
    int readfd = open("/mnt/shared", O_RDONLY);
    assert(readfd >= 0);
    char *a = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    assert(a != MAP_FAILED);
    char *b = mmap(NULL, 3 * page, PROT_READ, MAP_SHARED, readfd, 0);
    assert(b != MAP_FAILED);
    errno = 0;
    assert(mprotect(b, page, PROT_READ | PROT_WRITE) == -1 && errno == EACCES);
    assert(b[0] == 0 && b[2 * page] == 0);
    a[0] = 'm';
    a[page + 1] = 'n';
    a[2 * page + 1] = 'q';
    assert(b[0] == 'm' && b[page + 1] == 'n' && b[2 * page + 1] == 'q');
    char byte = 0;
    assert(pread(readfd, &byte, 1, page + 1) == 1 && byte == 'n');
    assert(pwrite(fd, "x", 1, 1) == 1);
    assert(a[0] == 'm' && b[1] == 'x');
    assert(msync(a, 3 * page, MS_SYNC) == 0);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        assert(b[0] == 'm' && b[1] == 'x');
        a[2] = 'c';
        assert(msync(a, page, MS_SYNC) == 0);
        _exit(0);
    }
    child_ok(pid);
    assert(b[2] == 'c');

    assert(ftruncate(fd, page + 1) == 0);
    assert(b[page + 1] == 0);
    pid = fork();
    assert(pid >= 0);
    if (!pid) {
        volatile char byte_at_eof = b[2 * page];
        (void)byte_at_eof;
        _exit(77);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS);
    assert(ftruncate(fd, 2 * page + 2) == 0);
    assert(b[2 * page + 1] == 0);
    a[2 * page] = 'z';
    assert(munmap(a, 3 * page) == 0);
    assert(munmap(b, 3 * page) == 0);
    assert(close(fd) == 0);
    assert(close(readfd) == 0);
    puts("NTFS shared mapping, cross-process visibility, writeback and truncate passed");
}

/** @brief Verify that hardlinks share file locks and mapped data through namespace changes. */
static void check_hardlink_identity(void)
{
    const char *name = "/mnt/identity-file", *alias_name = "/mnt/identity-alias";
    const char *new_name = "/mnt/identity-replacement";
    int original = open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(original >= 0 && write(original, "a", 1) == 1);
    assert(link(name, alias_name) == 0);
    int alias = open(alias_name, O_RDWR);
    assert(alias >= 0);
    struct flock whole = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    assert(fcntl(original, F_SETLK, &whole) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        struct flock conflict = whole;
        assert(fcntl(alias, F_GETLK, &conflict) == 0);
        assert(conflict.l_type == F_WRLCK && conflict.l_pid == getppid());
        assert(fcntl(alias, F_SETLK, &whole) == -1 && errno == EAGAIN);
        _exit(0);
    }
    child_ok(pid);
    /* Closing either alias drops this process's POSIX locks for the inode. */
    assert(close(alias) == 0);
    alias = open(alias_name, O_RDWR);
    assert(alias >= 0);
    assert(fcntl(original, F_OFD_SETLK, &whole) == 0);
    assert(fcntl(alias, F_OFD_SETLK, &whole) == -1 && errno == EAGAIN);
    assert(flock(original, LOCK_EX | LOCK_NB) == 0);
    assert(flock(alias, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK);

    char *mapping = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, original, 0);
    assert(mapping != MAP_FAILED && mapping[0] == 'a');
    int updated = open(new_name, O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(updated >= 0 && write(updated, "b", 1) == 1);
    assert(rename(new_name, name) == 0 && unlink(alias_name) == 0);
    assert(open(alias_name, O_RDONLY) == -1 && errno == ENOENT);
    int replacement = open(name, O_RDWR);
    assert(replacement >= 0);
    struct stat old_status, replacement_status;
    assert(fstat(alias, &old_status) == 0 && fstat(replacement, &replacement_status) == 0);
    assert(old_status.st_ino != replacement_status.st_ino);
    assert(fcntl(replacement, F_OFD_SETLK, &whole) == 0);
    assert(flock(replacement, LOCK_EX | LOCK_NB) == 0);
    mapping[0] = 'M';
    assert(msync(mapping, 4096, MS_SYNC) == 0);
    char byte;
    assert(pread(alias, &byte, 1, 0) == 1 && byte == 'M');
    assert(pread(replacement, &byte, 1, 0) == 1 && byte == 'b');
    assert(pwrite(alias, "C", 1, 0) == 1 && mapping[0] == 'C');
    int duplicate = dup(original);
    assert(duplicate >= 0 && close(original) == 0);
    assert(fcntl(alias, F_OFD_SETLK, &whole) == -1 && errno == EAGAIN);
    assert(flock(alias, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK);
    assert(munmap(mapping, 4096) == 0 && close(duplicate) == 0);
    assert(fcntl(alias, F_OFD_SETLK, &whole) == 0);
    assert(flock(alias, LOCK_EX | LOCK_NB) == 0);
    assert(close(alias) == 0 && close(updated) == 0 && close(replacement) == 0);
    puts("NTFS hardlink locking and mapping through rename and unlink passed");
}

/** @brief Assert that a descriptor still identifies the original, now unlinked object.
 * @param fd Borrowed descriptor. @param original Attributes before deletion.
 */
static void expect_unlinked(int fd, const struct stat *original)
{
    struct stat st;
    assert(fstat(fd, &st) == 0);
    assert(st.st_dev == original->st_dev && st.st_ino == original->st_ino);
    assert(st.st_mode == original->st_mode && st.st_size == original->st_size);
    assert(st.st_nlink == 0);
}

/** @brief Keep a regular inode alive after its final name is removed.
 * @param directory Parent on the filesystem under test.
 */
static void check_file_lifetime(const char *directory)
{
    int parent = open(directory, O_RDONLY | O_DIRECTORY);
    assert(parent >= 0);
    int file = openat(parent, "lifetime-file", O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(file >= 0 && write(file, "old", 3) == 3 && close(file) == 0);
    assert(linkat(parent, "lifetime-file", parent, "lifetime-link", 0) == 0);
    int retained = openat(parent, "lifetime-file", O_PATH);
    struct stat original, st;
    assert(retained >= 0 && fstat(retained, &original) == 0 && original.st_nlink == 2);
    assert(unlinkat(parent, "lifetime-file", 0) == 0);
    assert(fstat(retained, &st) == 0 && st.st_ino == original.st_ino && st.st_nlink == 1);
    assert(unlinkat(parent, "lifetime-link", 0) == 0);
    assert(fstatat(parent, "lifetime-link", &st, 0) == -1 && errno == ENOENT);

    for (unsigned int attempt = 0; attempt < 64; ++attempt) {
        file = openat(parent, "lifetime-file", O_CREAT | O_EXCL | O_WRONLY, 0600);
        assert(file >= 0 && write(file, "new data", 8) == 8);
        assert(fstat(file, &st) == 0 && st.st_ino != original.st_ino);
        assert(close(file) == 0 && unlinkat(parent, "lifetime-file", 0) == 0);
        expect_unlinked(retained, &original);
    }
    assert(close(retained) == 0 && close(parent) == 0);
    puts("NTFS unlinked O_PATH file retains inode, attributes and link count");
}

/** @brief Keep a symlink or empty directory alive after its name is removed.
 * @param directory Parent on the filesystem under test.
 * @param is_dir True for a directory instead of a symbolic link.
 */
static void check_nonregular_lifetime(const char *directory, int is_dir)
{
    int parent = open(directory, O_RDONLY | O_DIRECTORY);
    assert(parent >= 0);
    const char *name = is_dir ? "lifetime-dir" : "lifetime-symlink";
    const char target[] = "unlinked-target";
    if (is_dir) assert(mkdirat(parent, name, 0700) == 0);
    else assert(symlinkat(target, parent, name) == 0);
    int retained = openat(parent, name, O_PATH | O_NOFOLLOW);
    struct stat original, replacement;
    assert(retained >= 0 && fstat(retained, &original) == 0);
    assert(unlinkat(parent, name, is_dir ? AT_REMOVEDIR : 0) == 0);
    assert(fstatat(parent, name, &replacement, AT_SYMLINK_NOFOLLOW) == -1 && errno == ENOENT);
    if (is_dir) assert(mkdirat(parent, name, 0700) == 0);
    else assert(symlinkat("replacement-target", parent, name) == 0);
    assert(fstatat(parent, name, &replacement, AT_SYMLINK_NOFOLLOW) == 0);
    assert(replacement.st_ino != original.st_ino);
    if (is_dir) {
        struct stat st;
        /* Directory storage size may change when its final link is removed. */
        assert(fstat(retained, &st) == 0 && st.st_ino == original.st_ino);
        assert(S_ISDIR(st.st_mode) && st.st_nlink == 0);
    } else {
        expect_unlinked(retained, &original);
        char body[sizeof(target)];
        assert(readlinkat(retained, "", body, sizeof(body)) == sizeof(target) - 1);
        assert(!memcmp(body, target, sizeof(target) - 1));
    }
    assert(unlinkat(parent, name, is_dir ? AT_REMOVEDIR : 0) == 0);
    assert(close(retained) == 0 && close(parent) == 0);
    puts(is_dir ? "NTFS unlinked O_PATH directory retains inode"
                : "NTFS unlinked O_PATH symlink retains inode and target");
}

/** @brief Hold a detached descendant and check that both removed ancestors remain traversable.
 * @param directory Parent on the filesystem under test.
 */
static void check_nested_lifetime(const char *directory)
{
    int root = open(directory, O_RDONLY | O_DIRECTORY);
    assert(root >= 0 && mkdirat(root, "nested", 0700) == 0);
    int ancestor = openat(root, "nested", O_RDONLY | O_DIRECTORY);
    assert(ancestor >= 0 && mkdirat(ancestor, "parent", 0700) == 0);
    int parent = openat(ancestor, "parent", O_RDONLY | O_DIRECTORY);
    assert(parent >= 0 && mkdirat(parent, "child", 0700) == 0);
    int child = openat(parent, "child", O_PATH | O_DIRECTORY);
    assert(child >= 0);
    struct stat first, second, found;
    assert(fstat(ancestor, &first) == 0 && fstat(parent, &second) == 0);
    assert(unlinkat(parent, "child", AT_REMOVEDIR) == 0);
    assert(unlinkat(ancestor, "parent", AT_REMOVEDIR) == 0);
    assert(unlinkat(root, "nested", AT_REMOVEDIR) == 0);
    assert(close(parent) == 0 && close(ancestor) == 0);
    assert(mkdirat(root, "nested", 0700) == 0);
    assert(fstatat(child, "..", &found, 0) == 0);
    assert(found.st_ino == second.st_ino && found.st_nlink == 0);
    assert(fstatat(child, "../..", &found, 0) == 0);
    assert(found.st_ino == first.st_ino && found.st_nlink == 0);
    assert(close(child) == 0);
    assert(unlinkat(root, "nested", AT_REMOVEDIR) == 0 && close(root) == 0);
    puts("NTFS removed directory ancestors remain reachable through a held descendant");
}

/** @brief Replacing a regular file must not expose an absent or incomplete destination.
 * @param directory Parent on the filesystem under test.
 */
static void check_concurrent_replace(const char *directory)
{
    int parent = open(directory, O_RDONLY | O_DIRECTORY);
    assert(parent >= 0);
    const char name[] = "replace-active", pending[] = "replace-pending";
    int fd = openat(parent, name, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(fd >= 0 && write(fd, "A", 1) == 1 && close(fd) == 0);
    int ready[2];
    assert(pipe(ready) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(close(ready[0]) == 0 && write(ready[1], "R", 1) == 1);
        assert(close(ready[1]) == 0);
        for (unsigned int i = 0; i < 512; ++i) {
            int reader = openat(parent, name, O_RDONLY);
            char value;
            assert(reader >= 0 && read(reader, &value, 1) == 1);
            assert((value == 'A' || value == 'B') && close(reader) == 0);
        }
        _exit(0);
    }
    char signal;
    assert(close(ready[1]) == 0 && read(ready[0], &signal, 1) == 1);
    assert(close(ready[0]) == 0);
    for (unsigned int i = 0; i < 256; ++i) {
        fd = openat(parent, pending, O_CREAT | O_EXCL | O_WRONLY, 0600);
        assert(fd >= 0 && write(fd, i % 2 ? "A" : "B", 1) == 1 && close(fd) == 0);
        assert(renameat(parent, pending, parent, name) == 0);
    }
    child_ok(child);
    assert(unlinkat(parent, name, 0) == 0 && close(parent) == 0);
    puts("NTFS concurrent rename and open retain a valid destination");
}

/** @brief Exercise one rename syscall without any userland copy or fallback. */
static void check_rename_replace(void)
{
    assert(rename("/mnt/rename-source", "/mnt/rename-target") == 0);
}

/** @brief Make the named test syscall once, without a userspace fallback.
 * @param operation Name read from the disposable NTFS fixture.
 */
static void run_crash_mutation(const char *operation)
{
    if (!strcmp(operation, "setup") || !strcmp(operation, "mkdir"))
        assert(mkdir("/mnt/empty-dir", 0755) == 0);
    else if (!strcmp(operation, "rmdir"))
        assert(rmdir("/mnt/empty-dir") == 0);
    else if (!strcmp(operation, "unlink"))
        assert(unlink("/mnt/victim") == 0);
    else if (!strcmp(operation, "symlink"))
        assert(symlink("seed.txt", "/mnt/test-link") == 0);
    else if (!strcmp(operation, "link"))
        assert(link("/mnt/seed.txt", "/mnt/test-link") == 0);
    else if (!strcmp(operation, "truncate"))
        assert(truncate("/mnt/victim", 12345) == 0);
    else
        abort();
}

/** @brief Verify the recovered directory or link and its public Linux identity. */
static void check_crash_mutation(void)
{
    struct stat directory, entry, seed;
    if (lstat("/mnt/empty-dir", &directory) == 0)
        assert(S_ISDIR(directory.st_mode));
    else
        assert(errno == ENOENT);
    if (lstat("/mnt/test-link", &entry) == 0) {
        assert(stat("/mnt/seed.txt", &seed) == 0);
        if (S_ISLNK(entry.st_mode)) {
            char target[32];
            assert(readlink("/mnt/test-link", target, sizeof(target)) == 8);
            assert(memcmp(target, "seed.txt", 8) == 0 && seed.st_nlink == 1);
        } else {
            assert(S_ISREG(entry.st_mode) && entry.st_ino == seed.st_ino);
            assert(entry.st_nlink == 2 && seed.st_nlink == 2);
        }
    } else {
        assert(errno == ENOENT && stat("/mnt/seed.txt", &seed) == 0);
        assert(seed.st_nlink == 1);
    }
}

/** @brief Unlink an allocated file held by the fixture across daemon shutdown.
 * @param fd Inherited writable regular-file descriptor, kept open by the caller.
 */
static void check_orphan_setup(int fd)
{
    struct statvfs before, after;
    assert(fsync(fd) == 0 && fstatvfs(fd, &before) == 0 && before.f_frsize);
    const char bytes[65536] = {0x41};
    for (unsigned int block = 0; block < 16; ++block)
        assert(write(fd, bytes, sizeof(bytes)) == sizeof(bytes));
    assert(fsync(fd) == 0 && fstatvfs(fd, &after) == 0);
    assert(after.f_bfree < before.f_bfree);
    struct stat original;
    assert(fstat(fd, &original) == 0 && original.st_nlink == 1);
    assert(unlink("/mnt/orphan-held") == 0);
    expect_unlinked(fd, &original);
    char byte = 0;
    assert(pread(fd, &byte, 1, 0) == 1 && byte == bytes[0]);
    assert(syncfs(fd) == 0);
    printf("NTFS_ORPHAN_INODE=%" PRIuMAX "\n", (uintmax_t)original.st_ino);
    printf("NTFS_FREE_BEFORE=%" PRIuMAX "\n", (uintmax_t)before.f_bfree);
}

/** @brief Record the filesystem free space after the fixture remounts the device. */
static void check_orphan_remounted(void)
{
    struct stat st;
    assert(lstat("/mnt/orphan-held", &st) == -1 && errno == ENOENT);
    struct statvfs volume;
    assert(statvfs("/mnt", &volume) == 0 && volume.f_frsize);
    printf("NTFS_FREE_AFTER=%" PRIuMAX "\n", (uintmax_t)volume.f_bfree);
}

/** @brief Verify that exchanged names preserve both held identities across directories. */
static void check_rename_exchange(void)
{
    const char *left = "/mnt/exchange-left", *right = "/mnt/exchange-right";
    assert(mkdir(left, 0700) == 0 && mkdir(right, 0700) == 0);
    int first = open(left, O_RDONLY | O_DIRECTORY);
    int second = open(right, O_RDONLY | O_DIRECTORY);
    assert(first >= 0 && second >= 0);
    assert(mkdirat(first, "held", 0700) == 0);
    int directory = openat(first, "held", O_RDONLY | O_DIRECTORY);
    int file = openat(second, "file", O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(directory >= 0 && file >= 0 && write(file, "R", 1) == 1);
    struct stat a, b, found;
    assert(fstat(directory, &a) == 0 && fstat(file, &b) == 0);
    assert(renameat2(first, "held", second, "file", RENAME_EXCHANGE) == 0);
    assert(fstatat(first, "held", &found, 0) == 0 && found.st_ino == b.st_ino && S_ISREG(found.st_mode));
    assert(fstatat(second, "file", &found, 0) == 0 && found.st_ino == a.st_ino && S_ISDIR(found.st_mode));
    assert(fstat(second, &b) == 0 && fstatat(directory, "..", &found, 0) == 0 && found.st_ino == b.st_ino);
    assert(renameat2(second, "file", AT_FDCWD, right, RENAME_EXCHANGE) == -1 && errno == EINVAL);
    assert(close(directory) == 0 && close(file) == 0);
    assert(unlinkat(first, "held", 0) == 0 && unlinkat(second, "file", AT_REMOVEDIR) == 0);
    assert(close(first) == 0 && close(second) == 0 && rmdir(left) == 0 && rmdir(right) == 0);
}

/** @brief Verify allocation fallback and the selected server's renameat2 behavior.
 * @param product True for the production FUSE daemon with RENAME2.
 */
static void check_ntfs_optional_operations(int product)
{
    const char *source = "/mnt/allocation";
    const char *target = "/mnt/seed.txt";
    const char *unused = "/mnt/allocation-moved";
    int fd = open(source, O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && write(fd, "seed", 4) == 4);
    assert(fallocate(fd, 0, 0, 32768) == -1 && errno == EOPNOTSUPP);
    assert(posix_fallocate(fd, 0, 32768) == 0);
    struct stat metadata;
    char prefix[4];
    assert(fstat(fd, &metadata) == 0 && metadata.st_size == 32768);
    assert(pread(fd, prefix, sizeof(prefix), 0) == sizeof(prefix));
    assert(!memcmp(prefix, "seed", sizeof(prefix)) && close(fd) == 0);
    assert(renameat2(AT_FDCWD, source, AT_FDCWD, target, RENAME_NOREPLACE) == -1 && errno == EEXIST);
    assert(renameat2(AT_FDCWD, source, AT_FDCWD, unused, RENAME_EXCHANGE) == -1 && errno == ENOENT);
    assert(renameat2(AT_FDCWD, source, AT_FDCWD, target, 1u << 31) == -1 && errno == EINVAL);
    if (product) {
        assert(renameat2(AT_FDCWD, source, AT_FDCWD, unused, RENAME_NOREPLACE) == 0);
        check_rename_exchange();
    } else {
        for (int attempt = 0; attempt < 2; ++attempt)
            assert(renameat2(AT_FDCWD, source, AT_FDCWD, unused, RENAME_NOREPLACE) == -1 && errno == EINVAL);
        assert(renameat2(AT_FDCWD, source, AT_FDCWD, target, RENAME_EXCHANGE) == -1 && errno == EINVAL);
        assert(rename(source, unused) == 0);
    }
    assert(unlink(unused) == 0);
    puts("NTFS POSIX allocation fallback and renameat2 behavior passed");
}

static const char metadata_file[] = "/mnt/sparse";
static const char metadata_stream[] = "user.relief_saved";
static const char metadata_value[] = "persistent NTFS stream";

/** @brief Verify a sparse extent and its persistent alternate data stream.
 * @param write_fixture True to create and sync the fixture before checking it.
 */
static void check_persisted_metadata(int write_fixture)
{
    const off_t tail = 8 * 1024 * 1024;
    int fd = open(metadata_file, write_fixture ? O_RDWR | O_CREAT | O_EXCL : O_RDONLY, 0600);
    assert(fd >= 0);
    if (write_fixture) {
        assert(pwrite(fd, "a", 1, 0) == 1 && pwrite(fd, "z", 1, tail) == 1);
        assert(fsetxattr(fd, metadata_stream, metadata_value, sizeof(metadata_value) - 1, XATTR_CREATE) == 0);
        assert(fsync(fd) == 0);
    }
    struct stat statbuf;
    assert(fstat(fd, &statbuf) == 0 && statbuf.st_size == tail + 1);
    assert(statbuf.st_blocks < tail / 512);
    char buffer[32];
    assert(pread(fd, buffer, 1, 0) == 1 && buffer[0] == 'a');
    assert(pread(fd, buffer, 1, tail / 2) == 1 && buffer[0] == 0);
    assert(pread(fd, buffer, 1, tail) == 1 && buffer[0] == 'z');
    assert(fgetxattr(fd, metadata_stream, buffer, sizeof(buffer)) == sizeof(metadata_value) - 1);
    assert(!memcmp(buffer, metadata_value, sizeof(metadata_value) - 1));
    assert(close(fd) == 0);
}

/** @brief Verify compressed NTFS data and its allocation after remount.
 * @param write_fixture True to create and sync the compressed test file. */
static void check_compressed_file(int write_fixture)
{
    const char *attribute = "system.ntfs_attrib";
    const uint32_t compressed = 0x800;
    uint32_t attributes;
    if (write_fixture) {
        assert(mkdir("/mnt/compressed", 0700) == 0);
        assert(getxattr("/mnt/compressed", attribute, &attributes, sizeof(attributes)) == sizeof(attributes));
        attributes |= compressed;
        assert(setxattr("/mnt/compressed", attribute, &attributes, sizeof(attributes), 0) == 0);
    }
    int fd = open("/mnt/compressed/data", write_fixture ? O_WRONLY | O_CREAT | O_EXCL : O_RDONLY, 0600);
    assert(fd >= 0);
    char expected[4096], actual[sizeof(expected)];
    memset(expected, 'R', sizeof(expected));
    for (unsigned block = 0; block < 64; ++block) {
        expected[0] = 'A' + block % 26;
        if (write_fixture) assert(write(fd, expected, sizeof(expected)) == sizeof(expected));
        else {
            assert(read(fd, actual, sizeof(actual)) == sizeof(actual));
            assert(!memcmp(actual, expected, sizeof(actual)));
        }
    }
    if (write_fixture) assert(fsync(fd) == 0);
    else {
        struct stat st;
        assert(read(fd, actual, 1) == 0);
        assert(fgetxattr(fd, attribute, &attributes, sizeof(attributes)) == sizeof(attributes));
        assert(attributes & compressed);
        assert(fstat(fd, &st) == 0 && st.st_size == 64 * (off_t)sizeof(expected));
        assert(st.st_blocks < st.st_size / 512);
    }
    assert(close(fd) == 0);
}

static void check_descriptors(void)
{
    int a = open("/mnt/closerange", O_CREAT | O_RDWR, 0600);
    assert(a >= 0);
    int b = dup(a);
    int c = dup(b);
    assert(b > a && c > b);
    assert(close_range((unsigned)a, (unsigned)c, 0) == 0);
    assert(fcntl(a, F_GETFD) == -1 && errno == EBADF);
    assert(fcntl(b, F_GETFD) == -1 && errno == EBADF);
    assert(fcntl(c, F_GETFD) == -1 && errno == EBADF);

    int input = open("/mnt/seed.txt", O_RDONLY);
    int output = open("/mnt/close-copy", O_CREAT | O_EXCL | O_WRONLY | O_DSYNC, 0600);
    assert(input >= 0 && output >= 0);
    assert(sendfile(output, input, NULL, 27) == 27);
    assert(close(input) == 0 && close(output) == 0);
}

static void check_exec(void)
{
    int writer = open("/mnt/exec-probe", O_WRONLY);
    assert(writer >= 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        execl("/mnt/exec-probe", "/mnt/exec-probe", "exec-child", (char *)NULL);
        _exit(errno == ETXTBSY ? 0 : 77);
    }
    child_ok(pid);
    assert(close(writer) == 0);

    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        execl("/mnt/exec-probe", "/mnt/exec-probe", "exec-child", (char *)NULL);
        perror("exec NTFS");
        _exit(78);
    }
    child_ok(pid);
}

static int disconnected(void)
{
    return errno == ENOTCONN || errno == ENODEV || errno == EIO;
}

/** @brief Check persistence and descriptor failure around a daemon crash.
 * @param after_exit True after terminating and reaping the daemon.
 */
static void check_daemon_recovery(int after_exit)
{
    const int fd = 6; /* The fixture keeps the same OFD open across both probes. */
    if (!after_exit) {
        const char saved[] = "synced before daemon exit\n";
        assert(write(fd, saved, sizeof(saved) - 1) == sizeof(saved) - 1);
        assert(fsync(fd) == 0 && syncfs(fd) == 0);
        return;
    }
    char byte;
    assert(pread(fd, &byte, 1, 0) == -1 && disconnected());
    assert(pwrite(fd, "x", 1, 0) == -1 && disconnected());
    assert(fsync(fd) == -1 && disconnected());
    assert(syncfs(fd) == -1 && disconnected());
}

static void check_usb_removal(const char *device)
{
    int fd = open("/mnt/hotplug", O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0);
    assert(write(fd, "before removal\n", 15) == 15);
    assert(fsync(fd) == 0 && syncfs(fd) == 0);
    puts("NTFS_USB_REMOVE");
    fflush(stdout);
    for (unsigned attempt = 0; attempt < 500 && access(device, F_OK) == 0; ++attempt)
        usleep(20000);
    assert(access(device, F_OK) == -1 && errno == ENOENT);
    char byte;
    assert(pread(fd, &byte, 1, 0) == -1 && disconnected());
    assert(fsync(fd) == -1 && disconnected());
    assert(syncfs(fd) == -1 && disconnected());
    int rc = close(fd);
    assert(rc == 0 || (rc == -1 && disconnected()));
    assert(umount("/mnt") == 0);
    puts("NTFS_USB_REATTACH");
}

static void become_user(uid_t id)
{
    assert(setgroups(0, NULL) == 0);
    assert(setgid(id) == 0);
    assert(setuid(id) == 0);
}

static void check_permissions(void)
{
    const char *path = "/mnt/permission-file";
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    assert(fd >= 0 && write(fd, "x", 1) == 1);
    const struct {
        struct posix_acl_xattr_header header;
        struct posix_acl_xattr_entry entries[5];
    } acl = {
        {POSIX_ACL_XATTR_VERSION},
        {{ACL_USER_OBJ, 6, ACL_UNDEFINED_ID}, {ACL_USER, 6, 1000},
         {ACL_GROUP_OBJ, 0, ACL_UNDEFINED_ID}, {ACL_MASK, 6, ACL_UNDEFINED_ID},
         {ACL_OTHER, 0, ACL_UNDEFINED_ID}},
    };
    const char *acl_name = "system.posix_acl_access";
    assert(fsetxattr(fd, acl_name, &acl, sizeof(acl), 0) == 0);
    assert(fgetxattr(fd, acl_name, NULL, 0) == sizeof(acl));
    assert(close(fd) == 0);

    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        become_user(1000);
        int granted = open(path, O_RDWR);
        assert(granted >= 0 && close(granted) == 0);
        assert(utimensat(AT_FDCWD, path, NULL, 0) == 0);
        const struct timespec explicit_times[2] = {{1, 0}, {1, 0}};
        assert(utimensat(AT_FDCWD, path, explicit_times, 0) == -1 && errno == EPERM);
        _exit(0);
    }
    child_ok(pid);

    pid = fork();
    assert(pid >= 0);
    if (!pid) {
        become_user(1001);
        assert(open(path, O_RDONLY) == -1 && errno == EACCES);
        assert(utimensat(AT_FDCWD, path, NULL, 0) == -1 && errno == EACCES);
        _exit(0);
    }
    child_ok(pid);
    pid = fork();
    assert(pid >= 0);
    if (!pid) {
        assert(setgroups(0, NULL) == 0);
        assert(setresgid(1001, 1000, 1000) == 0);
        assert(setresuid(1001, 1000, 1000) == 0);
        assert(access(path, R_OK) == -1 && errno == EACCES);
        assert(faccessat(AT_FDCWD, path, R_OK, AT_EACCESS) == 0);
        _exit(0);
    }
    child_ok(pid);
    puts("NTFS mapped POSIX ACL and non-owner timestamp permissions passed");
}

/** @brief Read one full request into the caller's protocol buffer.
 * @param fd Daemon descriptor. @param packet Writable FUSE_MIN_READ_BUFFER bytes.
 * @return Validated request header.
 */
static struct fuse_in_header read_packet(int fd, unsigned char *packet)
{
    struct pollfd ready = {.fd = fd, .events = POLLIN};
    assert(poll(&ready, 1, 3000) == 1 && (ready.revents & POLLIN));
    ssize_t bytes = read(fd, packet, FUSE_MIN_READ_BUFFER);
    struct fuse_in_header header;
    assert(bytes >= (ssize_t)sizeof(header));
    memcpy(&header, packet, sizeof(header));
    assert(header.len == bytes);
    return header;
}

static struct fuse_in_header read_request(int fd, uint32_t opcode, uint64_t *target)
{
    unsigned char packet[FUSE_MIN_READ_BUFFER];
    struct fuse_in_header header = read_packet(fd, packet);
    assert(!opcode || header.opcode == opcode);
    if (target) {
        struct fuse_interrupt_in input;
        assert(header.len == sizeof(header) + sizeof(input));
        memcpy(&input, packet + sizeof(header), sizeof(input));
        *target = input.unique;
    }
    return header;
}

static void reply_error(int fd, uint64_t unique, int error)
{
    const struct fuse_out_header reply = {.len = sizeof(reply), .error = -error, .unique = unique};
    assert(write(fd, &reply, sizeof(reply)) == sizeof(reply));
}

/** @brief Reply to one fixture request with an optional typed payload.
 * @param fd Borrowed daemon descriptor. @param unique Wire request ID.
 * @param payload Borrowed payload or NULL. @param size Number of payload bytes.
 */
static void reply_data(int fd, uint64_t unique, const void *payload, size_t size)
{
    unsigned char frame[FUSE_MIN_READ_BUFFER];
    const struct fuse_out_header reply = {.len = sizeof(reply) + size, .unique = unique};
    assert(reply.len <= sizeof(frame));
    memcpy(frame, &reply, sizeof(reply));
    if (size) memcpy(frame + sizeof(reply), payload, size);
    assert(write(fd, frame, reply.len) == reply.len);
}

/** @brief Start a synthetic daemon with a mounted FUSE 7.23 endpoint.
 * @param flags Linux VFS mount flags. @param max_read Mount's read limit.
 * @param max_write Daemon's advertised write limit. @return Owned descriptor.
 */
static int open_probe_daemon(unsigned long flags, unsigned int max_read, unsigned int max_write)
{
    int fd = open("/dev/fuse", O_RDWR | O_NONBLOCK);
    assert(fd >= 0);
    char options[100];
    snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=0,group_id=0,max_read=%u",
             fd, max_read);
    assert(mount("probe", "/mnt", "fuse", flags, options) == 0);
    struct fuse_in_header init = read_request(fd, FUSE_INIT, NULL);
    const struct fuse_init_out parameters = {.major = 7, .minor = 23, .max_write = max_write};
    reply_data(fd, init.unique, &parameters, sizeof(parameters));
    return fd;
}

/** @brief Deliver an unsolicited inode notification via the daemon's writev path.
 * @param fd Borrowed daemon descriptor. @param node Node identifier to invalidate.
 * @param offset Negative for metadata only. @param length Invalid byte count.
 * @param error Expected writev errno, zero for successful delivery.
 */
static void notify_inode(int fd, uint64_t node, int64_t offset, int64_t length, int error)
{
    const struct fuse_notify_inval_inode_out payload = {.ino = node, .off = offset, .len = length};
    const struct fuse_out_header header = {
        .len = sizeof(header) + sizeof(payload), .error = FUSE_NOTIFY_INVAL_INODE,
    };
    struct iovec vectors[] = {{(void *)&header, sizeof(header)}, {(void *)&payload, sizeof(payload)}};
    ssize_t sent = writev(fd, vectors, 2);
    if (error) assert(sent == -1 && errno == error);
    else assert(sent == header.len);
}

/** @brief Check split requests, invalidation, error progress and writeback errors. */
static void check_sync_errors(void)
{
    int fd = open_probe_daemon(0, 1024, 1024);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        int file = open("/mnt/file", O_RDWR);
        assert(file >= 0);
        assert(umount("/mnt/file") == -1 && errno == EINVAL);
        char pages[12288];
        assert(pread(file, pages, sizeof(pages), 0) == sizeof(pages));
        assert(pages[0] == 'A' && pages[4096] == 'B' && pages[8192] == 'C');
        const struct iovec iov[] = {{pages, 8192}, {pages + 8192, 4096}};
        assert(writev(file, iov, 2) == 8192);
        assert(lseek(file, 0, SEEK_CUR) == 8192);
        assert(write(file, pages + 8192, 4096) == -1 && errno == ENOSPC);
        assert(lseek(file, 0, SEEK_CUR) == 8192);
        assert(write(file, pages + 8192, 4096) == 4096);
        assert(pwrite(file, pages, 8192, 0) == 4096);
        assert(lseek(file, 0, SEEK_CUR) == 12288);

        int staging = open("/tmp/fuse-sendfile", O_RDWR | O_CREAT | O_EXCL, 0600);
        assert(staging >= 0);
        off_t position = 0;
        assert(sendfile(staging, file, &position, 8192) == 4096);
        assert(position == 4096 && lseek(staging, 0, SEEK_CUR) == 4096);
        assert(lseek(file, 0, SEEK_CUR) == 12288);
        assert(pwrite(staging, pages + 4096, 4096, 4096) == 4096);
        assert(lseek(file, 0, SEEK_SET) == 0);
        position = 0;
        assert(sendfile(file, staging, &position, 8192) == 4096);
        assert(position == 4096 && lseek(file, 0, SEEK_CUR) == 4096);
        assert(lseek(staging, 0, SEEK_CUR) == 4096);
        assert(close(staging) == 0 && unlink("/tmp/fuse-sendfile") == 0);

        int synchronous = open("/mnt/file", O_WRONLY | O_DSYNC);
        assert(synchronous >= 0);
        assert(pwrite(synchronous, pages, 8192, 0) == 4096);
        assert(pwrite(synchronous, pages, 4096, 0) == -1 && errno == EAGAIN);
        assert(close(synchronous) == 0);
        assert(fsync(file) == -1 && errno == EIO);
        assert(fdatasync(file) == 0);

        int duplicate = dup(file);
        assert(duplicate >= 0);
        volatile char *mapping = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
        assert(mapping != MAP_FAILED && mapping[0] == 'A' && mapping[4096] == 'B');
        assert(fsync(duplicate) == 0 && mapping[0] == 'A' && mapping[4096] == 'B');
        assert(fsync(duplicate) == 0 && mapping[0] == 'V' && mapping[4096] == 'B');
        mapping[0] = 'M';
        assert(close(file) == -1 && errno == ENOSPC);
        assert(fsync(duplicate) == -1 && errno == ENOSPC);
        assert(fsync(duplicate) == 0);
        assert(munmap((void *)mapping, 8192) == 0);
        /* Exit will queue asynchronous FLUSH and RELEASE. */
        _exit(0);
    }
    const struct fuse_attr regular = {
        .ino = 2, .mode = S_IFREG | 0644, .size = 12288, .nlink = 1, .blksize = 4096,
    };
    const unsigned int offsets[] = {0, 4096, 8192, 8192, 8192, 0, 4096, 0, 4096, 0, 4096, 0};
    const int errors[] = {0, 0, EAGAIN, ENOSPC, 0, 0, EAGAIN, 0, EAGAIN, 0, EAGAIN, 0};
    const int sync_errors[] = {0, EAGAIN, EIO, 0, 0, 0, 0};
    unsigned int synced = 0, writes = 0, reads = 0, cached_reads = 0;
    while (synced < sizeof(sync_errors) / sizeof(sync_errors[0])) {
        unsigned char packet[FUSE_MIN_READ_BUFFER];
        struct fuse_in_header request = read_packet(fd, packet);
        switch (request.opcode) {
        case FUSE_ACCESS:
            reply_data(fd, request.unique, NULL, 0);
            break;
        case FUSE_LOOKUP: {
            const struct fuse_entry_out entry = {.nodeid = 2, .generation = 1, .attr = regular};
            reply_data(fd, request.unique, &entry, sizeof(entry));
            break;
        }
        case FUSE_GETATTR: {
            struct fuse_attr_out metadata = {.attr = regular};
            if (request.nodeid == FUSE_ROOT_ID) {
                metadata.attr.ino = FUSE_ROOT_ID;
                metadata.attr.mode = S_IFDIR | 0755;
            }
            reply_data(fd, request.unique, &metadata, sizeof(metadata));
            break;
        }
        case FUSE_OPEN: {
            const struct fuse_open_out opened = {.fh = 13};
            reply_data(fd, request.unique, &opened, sizeof(opened));
            break;
        }
        case FUSE_FSYNC:
            if (synced == 4) {
                cached_reads = reads;
                notify_inode(fd, UINT64_MAX, 0, 1, ENOENT);
                notify_inode(fd, 2, -1, 0, 0);
            }
            if (synced == 5) {
                assert(reads == cached_reads);
                notify_inode(fd, 2, 0, 1, 0);
            }
            if (synced == 6) assert(reads == cached_reads + 1);
            reply_error(fd, request.unique, sync_errors[synced++]);
            break;
        case FUSE_READ: {
            struct fuse_read_in input;
            memcpy(&input, packet + sizeof(request), sizeof(input));
            char page[4096];
            assert(input.size == sizeof(page) && input.offset <= 8192 && input.offset % 4096 == 0);
            if (reads++ == 4) {
                assert(input.offset == 4096);
                reply_error(fd, request.unique, EAGAIN);
                break;
            }
            memset(page, synced == 6 && input.offset == 0 ? 'V' : 'A' + input.offset / 4096,
                   sizeof(page));
            reply_data(fd, request.unique, page, sizeof(page));
            break;
        }
        case FUSE_WRITE: {
            struct fuse_write_in input;
            memcpy(&input, packet + sizeof(request), sizeof(input));
            const struct fuse_write_out written = {.size = 4096};
            unsigned int next = writes++;
            assert(input.size == written.size);
            int error;
            if (next < sizeof(offsets) / sizeof(offsets[0])) {
                assert(!(input.write_flags & FUSE_WRITE_CACHE) && input.offset == offsets[next]);
                assert(packet[sizeof(request) + sizeof(input)] == 'A' + input.offset / 4096);
                error = errors[next];
            } else {
                assert(input.write_flags & FUSE_WRITE_CACHE);
                assert(input.offset == 0 && packet[sizeof(request) + sizeof(input)] == 'M');
                error = next == sizeof(offsets) / sizeof(offsets[0]) ? ENOSPC : 0;
            }
            if (error) reply_error(fd, request.unique, error);
            else reply_data(fd, request.unique, &written, sizeof(written));
            break;
        }
        case FUSE_FLUSH:
        case FUSE_RELEASE:
            reply_data(fd, request.unique, NULL, 0);
            break;
        default:
            fprintf(stderr, "Unexpected sync fixture opcode %u\n", request.opcode);
            abort();
        }
    }
    child_ok(pid);
    assert(writes == sizeof(offsets) / sizeof(offsets[0]) + 2);
    assert(close(fd) == 0 && umount("/mnt") == 0);
    puts("FUSE inode notifications, close and sync writeback error propagation and retry passed");
}

static const char full_volume_file[] = "/mnt/space-test";
static const char full_volume_reserve[] = "/mnt/space-reserve";
static const char full_volume_mapped[] = "/mnt/space-mapped";
static const char full_volume_marker[] = "written after ENOSPC\n";

/** @brief Fill the disposable NTFS volume and check recovery from a real ENOSPC. */
static void check_full_volume(void)
{
    char buffer[256 * 1024];
    memset(buffer, 'F', sizeof(buffer));
    int reserve = open(full_volume_reserve, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(reserve >= 0);
    for (unsigned int i = 0; i < 32; ++i) {
        size_t offset = 0;
        while (offset < sizeof(buffer)) {
            ssize_t bytes = write(reserve, buffer + offset, sizeof(buffer) - offset);
            assert(bytes > 0);
            offset += bytes;
        }
    }
    assert(fsync(reserve) == 0 && close(reserve) == 0);

    int mapped_fd = open(full_volume_mapped, O_RDWR | O_CREAT | O_EXCL, 0600);
    struct stat info;
    assert(mapped_fd >= 0 && ftruncate(mapped_fd, 4096) == 0);
    assert(fstat(mapped_fd, &info) == 0 && info.st_blocks == 0);
    char *mapping = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, mapped_fd, 0);
    assert(mapping != MAP_FAILED && mapping[0] == 0);

    int fd = open(full_volume_file, O_RDWR | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0);
    off_t offset = 0;
    size_t request = sizeof(buffer);
    for (;;) {
        ssize_t bytes = write(fd, buffer, request);
        if (bytes < 0) {
            assert(errno == ENOSPC);
            assert(lseek(fd, 0, SEEK_CUR) == offset);
            if (request == 4096) break;
            request = 4096;
        } else {
            assert(bytes > 0 && (size_t)bytes <= request);
            offset += bytes;
            assert(lseek(fd, 0, SEEK_CUR) == offset);
            assert(offset < 128 * 1024 * 1024);
        }
    }
    assert(offset > 64 * 1024 * 1024);
    assert(fstat(fd, &info) == 0 && info.st_size == offset);
    char last[4096];
    assert(pread(fd, last, sizeof(last), offset - sizeof(last)) == sizeof(last));
    assert(memcmp(last, buffer, sizeof(last)) == 0);
    assert(fsync(fd) == 0);

    mapping[0] = 'M';
    assert(msync(mapping, 4096, MS_SYNC) == -1 && errno == ENOSPC);
    assert(unlink(full_volume_reserve) == 0);
    assert(write(fd, full_volume_marker, sizeof(full_volume_marker) - 1) ==
           sizeof(full_volume_marker) - 1);
    assert(msync(mapping, 4096, MS_SYNC) == 0);
    assert(munmap(mapping, 4096) == 0);
    assert(close(mapped_fd) == 0);
    /* syncfs maintains its own filesystem-wide writeback error cursor. */
    assert(syncfs(fd) == -1 && errno == ENOSPC);
    assert(syncfs(fd) == 0);
    assert(fsync(fd) == 0 && close(fd) == 0);
    printf("NTFS_FULL_BYTES=%lld\n", (long long)offset);
}

/** @brief Verify the accepted prefix and recovery append after a fresh mount. */
static void check_full_volume_remount(void)
{
    int fd = open(full_volume_file, O_RDONLY);
    assert(fd >= 0);
    struct stat info;
    assert(fstat(fd, &info) == 0 && info.st_size > 64 * 1024 * 1024);
    char tail[4096 + sizeof(full_volume_marker) - 1];
    assert(pread(fd, tail, sizeof(tail), info.st_size - sizeof(tail)) == sizeof(tail));
    for (unsigned int i = 0; i < 4096; ++i) assert(tail[i] == 'F');
    assert(memcmp(tail + 4096, full_volume_marker, sizeof(full_volume_marker) - 1) == 0);
    assert(close(fd) == 0);
}

static volatile sig_atomic_t caught_signal;

/** @brief Record that the client handled the interrupting signal.
 * @param signal_number Delivered signal number.
 */
static void mark_signal(int signal_number)
{ caught_signal = signal_number; }

/** @brief Verify that a caught signal preserves the daemon's final result.
 * @param fd Borrowed live daemon endpoint.
 */
static void check_caught_interrupt(int fd)
{
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        struct sigaction action = {.sa_handler = mark_signal};
        assert(sigemptyset(&action.sa_mask) == 0);
        assert(sigaction(SIGUSR1, &action, NULL) == 0);
        struct stat info;
        assert(stat("/mnt", &info) == -1 && errno == EIO);
        assert(caught_signal == SIGUSR1);
        _exit(0);
    }
    struct fuse_in_header pending = read_request(fd, FUSE_GETATTR, NULL);
    assert(kill(pid, SIGUSR1) == 0);
    uint64_t target;
    (void)read_request(fd, FUSE_INTERRUPT, &target);
    assert(target == pending.unique && waitpid(pid, NULL, WNOHANG) == 0);
    reply_error(fd, pending.unique, EIO);
    child_ok(pid);
}

static void check_interrupts(void)
{
    int fd = open_probe_daemon(MS_RDONLY, 65536, 4096);

    check_caught_interrupt(fd);
    for (int attempt = 0; attempt < 2; ++attempt) {
        pid_t pid = fork();
        assert(pid >= 0);
        if (!pid) {
            struct stat info;
            (void)stat("/mnt", &info);
            _exit(1);
        }
        struct fuse_in_header pending = read_request(fd, FUSE_GETATTR, NULL);
        assert(kill(pid, SIGKILL) == 0);
        int status;
        assert(waitpid(pid, &status, 0) == pid);
        assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
        if (attempt == 0) {
            uint64_t target;
            struct fuse_in_header first = read_request(fd, FUSE_INTERRUPT, &target);
            assert(target == pending.unique && first.unique == (pending.unique | 1));
            reply_error(fd, first.unique, EAGAIN);
            struct fuse_in_header retry = read_request(fd, FUSE_INTERRUPT, &target);
            assert(target == pending.unique && retry.unique == first.unique);
            reply_error(fd, retry.unique, ENOSYS);
        } else {
            char packet[FUSE_MIN_READ_BUFFER];
            assert(read(fd, packet, sizeof(packet)) == -1 && errno == EAGAIN);
        }
        reply_error(fd, pending.unique, EINTR);
    }
    assert(close(fd) == 0 && umount("/mnt") == 0);
    puts("FUSE interrupted request, retry and ENOSYS passed");
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "exec-child")) return 0;
    if (argc == 2 && !strcmp(argv[1], "rename-replace")) {
        check_rename_replace();
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "crash-mutation")) {
        run_crash_mutation(argv[2]);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "crash-mutation-check")) {
        check_crash_mutation();
        return 0;
    }
    if (argc == 3) {
        if (!strcmp(argv[1], "file-lifetime")) check_file_lifetime(argv[2]);
        else if (!strcmp(argv[1], "symlink-lifetime")) check_nonregular_lifetime(argv[2], 0);
        else if (!strcmp(argv[1], "dir-lifetime")) check_nonregular_lifetime(argv[2], 1);
        else if (!strcmp(argv[1], "nested-lifetime")) check_nested_lifetime(argv[2]);
        else if (!strcmp(argv[1], "concurrent-replace")) check_concurrent_replace(argv[2]);
        else return 2;
        return 0;
    }
    const char *device = getenv("NTFS_DEVICE");
    assert(device);
    if (argc == 2 && !strcmp(argv[1], "usb-removal")) {
        check_usb_removal(device);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "permissions")) {
        check_permissions();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "interrupts")) {
        check_interrupts();
        check_sync_errors();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "full-volume")) {
        check_full_volume();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "full-volume-remount")) {
        check_full_volume_remount();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "crash-write")) {
        check_daemon_recovery(0);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "crash-disconnected")) {
        check_daemon_recovery(1);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "orphan-setup")) {
        check_orphan_setup(6);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "orphan-remounted")) {
        check_orphan_remounted();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "persisted-metadata")) {
        check_persisted_metadata(0);
        check_compressed_file(0);
        return 0;
    }
    check_shared_mapping();
    check_hardlink_identity();
    check_ntfs_optional_operations(getenv("NTFS_TEST_RELIEFOS") != NULL);
    check_persisted_metadata(1);
    check_compressed_file(1);
    check_descriptors();
    check_exec();
    int raw = open(device, O_RDWR);
    assert(raw >= 0);
    assert(pwrite(raw, "x", 1, 0) == -1 && errno == EBUSY);
    assert(close(raw) == 0);
    raw = open(device, O_RDWR | O_EXCL);
    assert(raw == -1 && errno == EBUSY);

    int fd = open("/mnt/append", O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0);
    assert(close(fd) == 0);
    fd = open("/mnt/append", O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd == -1 && errno == EEXIST);

    pid_t first = fork();
    assert(first >= 0);
    if (!first) { append('a'); _exit(0); }
    pid_t second = fork();
    assert(second >= 0);
    if (!second) { append('b'); _exit(0); }
    child_ok(first);
    child_ok(second);

    fd = open("/mnt/append", O_RDONLY);
    assert(fd >= 0);
    assert(umount("/mnt") == -1 && errno == EBUSY);
    char records[5120];
    assert(read(fd, records, sizeof(records)) == sizeof(records));
    assert(read(fd, records, 1) == 0);
    void *mapping = mmap(NULL, sizeof(records), PROT_READ, MAP_PRIVATE, fd, 0);
    assert(mapping != MAP_FAILED);
    assert(!memcmp(mapping, records, sizeof(records)));
    assert(munmap(mapping, sizeof(records)) == 0);
    assert(close(fd) == 0);
    int first_count = 0, second_count = 0;
    for (int i=0; i<160; ++i) {
        char marker = records[i * 32];
        assert(marker == 'a' || marker == 'b');
        if (marker == 'a') ++first_count;
        else ++second_count;
        for (int j=1; j<32; ++j) assert(records[i * 32 + j] == marker);
    }
    assert(first_count == 80 && second_count == 80);
    const char attr[] = "user.relief_test", value[] = "ntfs stream";
    assert(setxattr("/mnt/append", attr, value, sizeof(value), XATTR_CREATE) == 0);
    assert(setxattr("/mnt/append", attr, value, sizeof(value), XATTR_CREATE) == -1 && errno == EEXIST);
    assert(getxattr("/mnt/append", attr, NULL, 0) == sizeof(value));
    assert(getxattr("/mnt/append", attr, records, sizeof(records)) == sizeof(value));
    assert(!memcmp(value, records, sizeof(value)));
    ssize_t length = listxattr("/mnt/append", records, sizeof(records));
    assert(length >= (ssize_t)sizeof(attr));
    int found = 0;
    for (ssize_t i=0; i<length; i+=(ssize_t)strlen(records+i)+1)
        if (!strcmp(records+i,attr)) found = 1;
    assert(found);
    assert(removexattr("/mnt/append", attr) == 0);
    assert(getxattr("/mnt/append", attr, NULL, 0) == -1 && errno == ENODATA);
    puts("NTFS concurrent append, exclusive create, busy unmount, raw exclusion and xattrs passed");
    return 0;
}
