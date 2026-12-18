/* SPDX-License-Identifier: Apache-2.0 */
/* Native Linux ABI probe, also runnable unchanged inside ReliefNT. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/landlock.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/mount.h>
#include <sched.h>
#include <time.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

#define FS_ALL ((LANDLOCK_ACCESS_FS_TRUNCATE << 1) - 1)
#define READ (LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_READ_DIR)
#define MUTATE (LANDLOCK_ACCESS_FS_MAKE_REG | LANDLOCK_ACCESS_FS_REMOVE_FILE)

struct paths { char base[256], a[320], b[320], af[384], bf[384], alias[384], moved[384]; };
static char executable[4096];

/** @brief Assert a native outcome with a stable diagnostic on failure.
 * @param ok Required condition. @param expression Human-readable assertion. */
static void require(bool ok, const char *expression)
{
    if (ok) return;
    fprintf(stderr, "landlock assertion failed: %s errno=%d (%s)\n", expression, errno, strerror(errno));
    exit(1);
}
#define CHECK(expression) require((expression), #expression)

/** @brief Create a native ruleset with the filesystem ABI under test.
 * @param handled Handled filesystem access mask. @return Owned ruleset fd. */
static int policy(unsigned long long handled)
{
    struct landlock_ruleset_attr attr = {.handled_access_fs = handled};
    int fd = (int)syscall(SYS_landlock_create_ruleset, &attr, sizeof(attr.handled_access_fs), 0);
    CHECK(fd >= 0);
    CHECK(fcntl(fd, F_GETFD) & FD_CLOEXEC);
    return fd;
}

/** @brief Grant access to an actual inode identified by a native O_PATH fd.
 * @param fd Mutable ruleset fd. @param name Existing path.
 * @param access Allowed mask within the handled mask. */
static void grant(int fd, const char *name, unsigned long long access)
{
    int parent = open(name, O_PATH | O_CLOEXEC);
    CHECK(parent >= 0);
    struct landlock_path_beneath_attr rule = {.allowed_access = access, .parent_fd = parent};
    CHECK(!syscall(SYS_landlock_add_rule, fd, LANDLOCK_RULE_PATH_BENEATH, &rule, 0));
    CHECK(!close(parent));
}

/** @brief Irreversibly install the policy in this disposable child.
 * @param fd Mutable ruleset, retained for snapshot and repeated-install tests. */
static void restrict_to(int fd)
{
    CHECK(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
    CHECK(!syscall(SYS_landlock_restrict_self, fd, 0));
}

/** @brief Check a path open without retaining a successful descriptor.
 * @param name Existing path. @param flags Open flags.
 * @return Zero on success, otherwise the native errno. */
static int open_error(const char *name, int flags)
{
    int fd = open(name, flags | O_CLOEXEC);
    if (fd < 0) return errno;
    CHECK(!close(fd));
    return 0;
}

/** @brief Check terminal descriptor publication before and after filesystem confinement.
 * @param p Disposable filesystem fixture owned by the parent process. */
static void terminal_test(const struct paths *p)
{
    (void)p;
    int flags = O_RDWR | O_NOCTTY | O_CLOEXEC;
    int before = open("/dev/ptmx", flags);
    CHECK(before >= 0);
    CHECK(isatty(before));
    CHECK(!close(before));
    int ruleset = policy(FS_ALL);
    grant(ruleset, "/dev", READ | LANDLOCK_ACCESS_FS_WRITE_FILE);
    restrict_to(ruleset);
    int after = open("/dev/ptmx", flags);
    CHECK(after >= 0);
    CHECK(isatty(after));
    CHECK(fcntl(after, F_GETFD) & FD_CLOEXEC);
    int duplicate = dup(after);
    CHECK(duplicate >= 0);
    CHECK(!close(after));
    CHECK(isatty(duplicate));
    CHECK(!close(duplicate));
    CHECK(!close(ruleset));
}

/** @brief Exercise default-deny policy and Linux metadata/O_PATH semantics.
 * @param p Dedicated test directory and regular files. */
static void deny_test(const struct paths *p)
{
    int fd = policy(FS_ALL);
    restrict_to(fd);
    CHECK(open_error(p->af, O_RDONLY) == EACCES);
    CHECK(open_error(p->a, O_RDONLY | O_DIRECTORY) == EACCES);
    CHECK(!open_error(p->af, O_PATH));
    struct stat value;
    CHECK(!stat(p->af, &value));
    CHECK(!access(p->af, R_OK));
    CHECK(unlink(p->af) == -1 && errno == EACCES);
    CHECK(mkdir(p->moved, 0700) == -1 && errno == EACCES);
    CHECK(symlink(p->bf, p->alias) == -1 && errno == EACCES);
    CHECK(link(p->af, p->alias) == -1 && errno == EACCES);
}

/** @brief Check inherited read access and independent truncate restrictions.
 * @param p Dedicated test paths. */
static void read_test(const struct paths *p)
{
    int fd = policy(FS_ALL);
    grant(fd, p->a, READ);
    restrict_to(fd);
    CHECK(!open_error(p->af, O_RDONLY));
    CHECK(!open_error(p->a, O_RDONLY | O_DIRECTORY));
    CHECK(open_error(p->bf, O_RDONLY) == EACCES);
    CHECK(open_error(p->af, O_WRONLY) == EACCES);
    CHECK(open_error(p->af, O_RDONLY | O_TRUNC) == EACCES);
    CHECK(truncate(p->af, 0) == -1 && errno == EACCES);
}

/** @brief Verify hardlink aliases use inode identity for exact-file grants.
 * @param p Dedicated test paths. */
static void hardlink_test(const struct paths *p)
{
    CHECK(!link(p->af, p->alias));
    int fd = policy(FS_ALL);
    grant(fd, p->af, LANDLOCK_ACCESS_FS_READ_FILE);
    restrict_to(fd);
    CHECK(!open_error(p->alias, O_RDONLY));
    CHECK(open_error(p->a, O_RDONLY | O_DIRECTORY) == EACCES);
    CHECK(open_error(p->bf, O_RDONLY) == EACCES);
}

/** @brief Verify a symlink under an allowed directory cannot grant its target.
 * @param p Dedicated test paths. */
static void symlink_test(const struct paths *p)
{
    CHECK(!symlink(p->bf, p->alias));
    int fd = policy(FS_ALL);
    grant(fd, p->a, READ);
    restrict_to(fd);
    CHECK(open_error(p->alias, O_RDONLY) == EACCES);
    CHECK(!open_error(p->alias, O_PATH | O_NOFOLLOW));
}

/** @brief Check default REFER denial while same-directory rename stays valid.
 * @param p Dedicated test paths. */
static void implicit_refer_test(const struct paths *p)
{
    int fd = policy(MUTATE);
    grant(fd, p->base, MUTATE);
    restrict_to(fd);
    CHECK(rename(p->af, p->bf) == -1 && errno == EXDEV);
    CHECK(!rename(p->af, p->moved));
}

/** @brief Check explicit REFER grants still reject a permission increase.
 * @param p Dedicated test paths. */
static void amplification_test(const struct paths *p)
{
    int fd = policy(MUTATE | READ | LANDLOCK_ACCESS_FS_REFER);
    grant(fd, p->base, MUTATE | LANDLOCK_ACCESS_FS_REFER);
    grant(fd, p->b, READ);
    restrict_to(fd);
    CHECK(rename(p->af, p->bf) == -1 && errno == EXDEV);
    CHECK(link(p->af, p->alias) == 0);
}

/** @brief Check independently installed layers intersect their grants.
 * @param p Dedicated test paths. */
static void layer_test(const struct paths *p)
{
    int first = policy(FS_ALL), second = policy(FS_ALL);
    grant(first, p->base, READ);
    grant(second, p->a, READ);
    restrict_to(first); restrict_to(second);
    CHECK(!open_error(p->af, O_RDONLY));
    CHECK(open_error(p->bf, O_RDONLY) == EACCES);
}

/** @brief Check modifying a ruleset cannot widen an already installed snapshot.
 * @param p Dedicated test paths. */
static void snapshot_test(const struct paths *p)
{
    int fd = policy(FS_ALL);
    grant(fd, p->a, READ);
    restrict_to(fd);
    grant(fd, p->b, READ);
    CHECK(open_error(p->bf, O_RDONLY) == EACCES);
    restrict_to(fd);
    CHECK(open_error(p->bf, O_RDONLY) == EACCES);
}

/** @brief Check truncate permissions are properties of the open description.
 * @param p Dedicated test paths. */
static void descriptor_test(const struct paths *p)
{
    int before = open(p->af, O_RDWR | O_CLOEXEC);
    CHECK(before >= 0);
    int fd = policy(FS_ALL);
    grant(fd, p->a, LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_WRITE_FILE);
    restrict_to(fd);
    CHECK(!ftruncate(before, 7));
    int after = open(p->af, O_RDWR | O_CLOEXEC);
    CHECK(after >= 0);
    CHECK(ftruncate(after, 0) == -1 && errno == EACCES);
    int alias = dup(after);
    CHECK(alias >= 0);
    CHECK(ftruncate(alias, 0) == -1 && errno == EACCES);
    CHECK(truncate(p->af, 0) == -1 && errno == EACCES);
    CHECK(write(after, "x", 1) == 1);
}

/** @brief Check fork inheritance and a closed mutable ruleset's lifetime.
 * @param p Dedicated test paths. */
static void fork_test(const struct paths *p)
{
    int fd = policy(FS_ALL);
    grant(fd, p->a, READ);
    restrict_to(fd);
    CHECK(!close(fd));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!open_error(p->af, O_RDONLY));
        CHECK(open_error(p->bf, O_RDONLY) == EACCES);
        _exit(0);
    }
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
}

/** @brief Check filesystem, metadata and exec permission inheritance through exec.
 * @param p Disposable paths passed to a fresh copy of this static probe. */
static void exec_test(const struct paths *p)
{
    int fd = policy(FS_ALL);
    grant(fd, p->a, READ);
    grant(fd, executable, LANDLOCK_ACCESS_FS_EXECUTE | LANDLOCK_ACCESS_FS_READ_FILE);
    restrict_to(fd);
    execl(executable, executable, "--exec-check", p->af, p->bf, NULL);
    CHECK(false);
}

/** @brief Check an executable's inode needs the execute permission.
 * @param p Unused case paths. */
static void exec_deny_test(const struct paths *p)
{
    (void)p;
    int fd = policy(FS_ALL);
    grant(fd, executable, LANDLOCK_ACCESS_FS_READ_FILE);
    restrict_to(fd);
    execl(executable, executable, "--exec-check", NULL);
    CHECK(errno == EACCES);
}

/** @brief Check SCM_RIGHTS preserves the original description's truncate rights.
 * @param p Disposable regular file. */
static void transfer_test(const struct paths *p)
{
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair));
    int before = open(p->af, O_RDWR | O_CLOEXEC);
    CHECK(before >= 0);
    int fd = policy(FS_ALL);
    grant(fd, p->a, LANDLOCK_ACCESS_FS_READ_FILE | LANDLOCK_ACCESS_FS_WRITE_FILE);
    restrict_to(fd);
    int after = open(p->af, O_RDWR | O_CLOEXEC);
    CHECK(after >= 0);
    for (int i = 0; i < 2; ++i) {
        union { struct cmsghdr alignment; unsigned char bytes[CMSG_SPACE(sizeof(int))]; } control = {0};
        char byte = 'x';
        struct iovec data = {.iov_base = &byte, .iov_len = 1};
        struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1,
            .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)};
        struct cmsghdr *header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = SOL_SOCKET; header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(sizeof(int));
        int sent = i ? after : before;
        memcpy(CMSG_DATA(header), &sent, sizeof(sent));
        CHECK(sendmsg(pair[0], &message, 0) == 1);
        memset(control.bytes, 0, sizeof(control.bytes));
        CHECK(recvmsg(pair[1], &message, MSG_CMSG_CLOEXEC) == 1);
        header = CMSG_FIRSTHDR(&message);
        CHECK(header && header->cmsg_type == SCM_RIGHTS);
        int received = -1;
        memcpy(&received, CMSG_DATA(header), sizeof(received));
        CHECK(received >= 0);
        int result = ftruncate(received, 3);
        CHECK(i ? result == -1 && errno == EACCES : result == 0);
        CHECK(!close(received));
    }
}

/** @brief Check proc magic links cannot reopen an excluded inode with new rights.
 * @param p Disposable file opened before sandbox installation. */
static void proc_test(const struct paths *p)
{
    int before = open(p->bf, O_RDONLY | O_CLOEXEC);
    CHECK(before >= 0);
    char self[96], other[96];
    snprintf(self, sizeof(self), "/proc/self/fd/%d", before);
    snprintf(other, sizeof(other), "/proc/%ld/fd/1", (long)getppid());
    int fd = policy(FS_ALL);
    restrict_to(fd);
    CHECK(open_error(self, O_RDONLY) == EACCES);
    CHECK(!open_error(self, O_PATH));
    char name[384];
    CHECK(readlink(other, name, sizeof(name)) == -1 && errno == EACCES);
    char byte;
    CHECK(read(before, &byte, 1) == 1);
}

/** @brief Check a restricted caller cannot attach to its unrestricted parent.
 * @param p Unused disposable paths. */
static void ptrace_test(const struct paths *p)
{
    (void)p;
    int fd = policy(FS_ALL);
    restrict_to(fd);
    CHECK(ptrace(PTRACE_ATTACH, getppid(), NULL, NULL) == -1 && errno == EPERM);
}

/** @brief Check the standard sixteen-layer domain limit preserves existing grants.
 * @param p Disposable read-only tree. */
static void limit_test(const struct paths *p)
{
    int fd = policy(FS_ALL);
    grant(fd, p->a, READ);
    for (int i = 0; i < 16; ++i) restrict_to(fd);
    CHECK(syscall(SYS_landlock_restrict_self, fd, 0) == -1 && errno == E2BIG);
    CHECK(!open_error(p->af, O_RDONLY));
    CHECK(open_error(p->bf, O_RDONLY) == EACCES);
}

struct thread_case { const struct paths *paths; int ready[2]; };

/** @brief Verify existing threads retain their domain until independently restricted.
 * @param value Shared test paths and pipe barrier. @return NULL after assertions. */
static void *thread_worker(void *value)
{
    struct thread_case *test = value;
    char byte;
    CHECK(read(test->ready[0], &byte, 1) == 1);
    CHECK(!open_error(test->paths->bf, O_RDONLY));
    int fd = policy(FS_ALL);
    restrict_to(fd);
    CHECK(open_error(test->paths->bf, O_RDONLY) == EACCES);
    return NULL;
}

/** @brief Check per-thread installation and post-install clone inheritance.
 * @param p Disposable allowed/excluded paths. */
static void thread_test(const struct paths *p)
{
    struct thread_case test = {.paths = p};
    CHECK(!pipe2(test.ready, O_CLOEXEC));
    pthread_t worker;
    CHECK(!pthread_create(&worker, NULL, thread_worker, &test));
    int fd = policy(FS_ALL);
    grant(fd, p->a, READ);
    restrict_to(fd);
    CHECK(open_error(p->bf, O_RDONLY) == EACCES);
    CHECK(write(test.ready[1], "x", 1) == 1);
    CHECK(!pthread_join(worker, NULL));
    CHECK(!open_error(p->af, O_RDONLY));
}


/** @brief Check independent creation rights for regular files and special nodes.
 * @param p Dedicated empty names under the allowed directory. */
static void creation_test(const struct paths *p)
{
    int fd = policy(FS_ALL);
    grant(fd, p->a, LANDLOCK_ACCESS_FS_MAKE_SYM | LANDLOCK_ACCESS_FS_MAKE_FIFO);
    restrict_to(fd);
    CHECK(open_error(p->moved, O_CREAT | O_WRONLY) == EACCES);
    CHECK(mkdir(p->moved, 0700) == -1 && errno == EACCES);
    CHECK(!symlink(p->bf, p->alias));
    CHECK(!mkfifo(p->moved, 0600));
}

/** @brief Check replacement removal authorization precedes reparenting checks.
 * @param p Two existing regular files in different directories. */
static void replacement_test(const struct paths *p)
{
    int fd = policy(FS_ALL);
    grant(fd, p->a, FS_ALL);
    grant(fd, p->b, LANDLOCK_ACCESS_FS_MAKE_REG | LANDLOCK_ACCESS_FS_REFER);
    restrict_to(fd);
    CHECK(rename(p->af, p->bf) == -1 && errno == EACCES);
}

/** @brief Check both directions of an exchange and reject amplified access.
 * @param p Two files with different inherited read permissions. */
static void exchange_test(const struct paths *p)
{
    int fd = policy(FS_ALL);
    grant(fd, p->base, FS_ALL & ~READ);
    grant(fd, p->a, READ);
    restrict_to(fd);
    CHECK(syscall(SYS_renameat2, AT_FDCWD, p->af, AT_FDCWD, p->bf, RENAME_EXCHANGE) == -1 && errno == EXDEV);
    CHECK(!syscall(SYS_renameat2, AT_FDCWD, p->af, AT_FDCWD, p->moved, 0));
}

/** @brief Check anonymous temporary files retain inode-based OFD permissions.
 * @param p Directory with full file creation and reparenting access. */
static void tmpfile_test(const struct paths *p)
{
    int fd = policy(FS_ALL);
    grant(fd, p->a, FS_ALL);
    restrict_to(fd);
    int temporary = open(p->a, O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
    CHECK(temporary >= 0);
    CHECK(write(temporary, "temporary", 9) == 9);
    CHECK(!ftruncate(temporary, 3));
    char source[96];
    snprintf(source, sizeof(source), "/proc/self/fd/%d", temporary);
    CHECK(!linkat(AT_FDCWD, source, AT_FDCWD, p->alias, AT_SYMLINK_FOLLOW));
    CHECK(!open_error(p->alias, O_RDONLY));
    CHECK(!close(temporary));
}

/** @brief Check bind aliases do not inherit hidden source-parent permissions.
 * @param p Separate source and alias parents in a disposable mount namespace. */
static void bind_test(const struct paths *p)
{
    if (unshare(CLONE_NEWNS)) {
        CHECK(errno == EPERM);
        puts("landlock native SKIP bind-alias requires CAP_SYS_ADMIN");
        fflush(stdout);
        return;
    }
    CHECK(!mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL));
    int placeholder = open(p->alias, O_CREAT | O_EXCL | O_WRONLY, 0600);
    CHECK(placeholder >= 0 && !close(placeholder));
    CHECK(!mount(p->bf, p->alias, NULL, MS_BIND, NULL));
    int fd = policy(FS_ALL);
    grant(fd, p->b, READ);
    restrict_to(fd);
    CHECK(!open_error(p->bf, O_RDONLY));
    CHECK(open_error(p->alias, O_RDONLY) == EACCES);
    CHECK(umount2(p->alias, MNT_DETACH) == -1 && errno == EPERM);
}

/** @brief Measure open/close cost under zero, one and sixteen policy layers.
 * @param p Test file whose directory is granted read access at every layer. */
static void benchmark(const struct paths *p)
{
    int fd = policy(FS_ALL);
    grant(fd, p->a, READ);
    const int loops = 4000;
    const int layers[] = {0, 1, 16};
    int installed = 0;
    for (size_t phase = 0; phase < sizeof(layers) / sizeof(layers[0]); ++phase) {
        while (installed < layers[phase]) { restrict_to(fd); ++installed; }
        struct timespec start, end;
        CHECK(!clock_gettime(CLOCK_MONOTONIC, &start));
        for (int i = 0; i < loops; ++i) CHECK(!open_error(p->af, O_RDONLY));
        CHECK(!clock_gettime(CLOCK_MONOTONIC, &end));
        long long elapsed = (end.tv_sec - start.tv_sec) * 1000000000LL + end.tv_nsec - start.tv_nsec;
        printf("landlock benchmark layers=%d open_close_ns=%lld iterations=%d\n", installed, elapsed / loops, loops);
    }
    fflush(stdout);
}

/** @brief Exercise a large inode policy and concurrent inherited readers.
 * @param p Dedicated fixture whose mutation rights remain explicitly granted. */
static void large_rules_test(const struct paths *p)
{
    const int count = 1024, loops = 400;
    int ruleset = policy(FS_ALL);
    char name[PATH_MAX];
    for (int i = 0; i < count; ++i) {
        CHECK(snprintf(name, sizeof(name), "%s/rule-%d", p->a, i) < (int)sizeof(name));
        int file = open(name, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
        CHECK(file >= 0 && !close(file));
        grant(ruleset, name, LANDLOCK_ACCESS_FS_READ_FILE);
    }
    grant(ruleset, p->base, FS_ALL & ~READ);
    restrict_to(ruleset);
    CHECK(!close(ruleset));
    CHECK(open_error(p->af, O_RDONLY) == EACCES);
    struct timespec start, end;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &start));
    for (int i = 0; i < loops; ++i) CHECK(!open_error(name, O_RDONLY));
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &end));
    long long elapsed = (end.tv_sec - start.tv_sec) * 1000000000LL + end.tv_nsec - start.tv_nsec;
    printf("landlock benchmark rules=%d open_close_ns=%lld iterations=%d\n", count + 1, elapsed / loops, loops);
    fflush(stdout);
    pid_t readers[4];
    for (size_t i = 0; i < sizeof(readers) / sizeof(readers[0]); ++i) {
        readers[i] = fork();
        CHECK(readers[i] >= 0);
        if (!readers[i]) {
            for (int iteration = 0; iteration < 100; ++iteration) {
                CHECK(!open_error(name, O_RDONLY));
                CHECK(open_error(p->bf, O_RDONLY) == EACCES);
            }
            _exit(0);
        }
    }
    for (size_t i = 0; i < sizeof(readers) / sizeof(readers[0]); ++i) {
        int status;
        CHECK(waitpid(readers[i], &status, 0) == readers[i]);
        CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
    }
    for (int i = 0; i < count; ++i) {
        CHECK(snprintf(name, sizeof(name), "%s/rule-%d", p->a, i) < (int)sizeof(name));
        CHECK(!unlink(name));
    }
}

/** @brief Prepare known files in a uniquely owned test directory.
 * @param p Output path names. */
static void setup(struct paths *p)
{
    const char *temporary = getenv("TMPDIR");
    if (!temporary) temporary = "/tmp";
    CHECK(snprintf(p->base, sizeof(p->base), "%s/landlock-native-XXXXXX", temporary) < (int)sizeof(p->base));
    CHECK(mkdtemp(p->base));
    snprintf(p->a, sizeof(p->a), "%s/a", p->base);
    snprintf(p->b, sizeof(p->b), "%s/b", p->base);
    snprintf(p->af, sizeof(p->af), "%s/file", p->a);
    snprintf(p->bf, sizeof(p->bf), "%s/file", p->b);
    snprintf(p->alias, sizeof(p->alias), "%s/alias", p->a);
    snprintf(p->moved, sizeof(p->moved), "%s/moved", p->a);
    CHECK(!mkdir(p->a, 0700)); CHECK(!mkdir(p->b, 0700));
    int fd = open(p->af, O_CREAT | O_EXCL | O_WRONLY, 0600);
    CHECK(fd >= 0); CHECK(write(fd, "alpha", 5) == 5); CHECK(!close(fd));
    fd = open(p->bf, O_CREAT | O_EXCL | O_WRONLY, 0600);
    CHECK(fd >= 0); CHECK(write(fd, "beta", 4) == 4); CHECK(!close(fd));
}

/** @brief Remove only the known files and directories of this test case.
 * @param p Dedicated owned test paths. */
static void cleanup(const struct paths *p)
{
    unlink(p->af); unlink(p->bf); unlink(p->alias);
    unlink(p->moved); rmdir(p->moved);
    CHECK(!rmdir(p->a)); CHECK(!rmdir(p->b)); CHECK(!rmdir(p->base));
}

/** @brief Run each irreversible native security test in its own child.
 * @return Zero for complete success, one for a failed native assertion. */
int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "--exec-check")) {
        CHECK(!open_error(argv[2], O_RDONLY));
        CHECK(open_error(argv[3], O_RDONLY) == EACCES);
        CHECK(prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1);
        return 0;
    }
    CHECK(readlink("/proc/self/exe", executable, sizeof(executable) - 1) > 0);
    long abi = syscall(SYS_landlock_create_ruleset, NULL, 0, LANDLOCK_CREATE_RULESET_VERSION);
    if (abi < 3) { fprintf(stderr, "Landlock ABI >=3 required, got %ld errno=%d\n", abi, errno); return 1; }
    printf("landlock native ABI=%ld\n", abi);
    const struct { const char *name; void (*run)(const struct paths *); } tests[] = {
        {"terminal-descriptors", terminal_test},
        {"default-deny-metadata-opath", deny_test}, {"read-only-subtree", read_test},
        {"hardlink-inode-identity", hardlink_test}, {"symlink-escape", symlink_test},
        {"implicit-refer", implicit_refer_test}, {"refer-amplification", amplification_test},
        {"layer-intersection", layer_test}, {"immutable-snapshot", snapshot_test},
        {"ofd-truncate", descriptor_test}, {"fork-inheritance", fork_test},
        {"exec-inheritance", exec_test}, {"exec-denial", exec_deny_test},
        {"scm-rights-ofd", transfer_test}, {"proc-magic-links", proc_test},
        {"ptrace-domain", ptrace_test}, {"sixteen-layers", limit_test},
        {"thread-local-domain", thread_test},
        {"creation-rights", creation_test}, {"replacement-rights", replacement_test},
        {"rename-exchange", exchange_test}, {"anonymous-tmpfile", tmpfile_test},
        {"bind-alias", bind_test}, {"open-cost", benchmark},
        {"large-rules-concurrent", large_rules_test},
    };
    unsigned failures = 0;
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
        struct paths p = {0}; setup(&p); fflush(NULL);
        pid_t child = fork(); CHECK(child >= 0);
        if (!child) { tests[i].run(&p); _exit(0); }
        int status = 0; CHECK(waitpid(child, &status, 0) == child);
        bool passed = WIFEXITED(status) && !WEXITSTATUS(status);
        printf("landlock native %s %s\n", passed ? "PASS" : "FAIL", tests[i].name);
        failures += !passed;
        cleanup(&p);
    }
    return failures ? 1 : 0;
}
