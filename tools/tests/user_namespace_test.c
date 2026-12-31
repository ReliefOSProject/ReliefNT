/* SPDX-License-Identifier: Apache-2.0 */
#include <linux/user_namespace.h>
#include <linux/errno.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ALL_CAPS ((UINT64_C(1) << (CAP_LAST_CAP + 1)) - 1)

static unsigned allocations;
static bool fail_allocation;

void *kernel_malloc(size_t size)
{
    if (fail_allocation) return NULL;
    void *memory = malloc(size);
    if (memory) ++allocations;
    return memory;
}

void kernel_free(void *memory)
{
    if (memory) { assert(allocations); --allocations; }
    free(memory);
}

static struct task_struct root = {.cap_effective = ALL_CAPS};

static struct user_namespace *create(const struct task_struct *creator)
{
    struct user_namespace *ns = NULL;
    assert(!user_namespace_create(creator, &ns) && ns);
    return ns;
}

static struct user_namespace_file open_control(struct user_namespace *ns,
                                               const struct task_struct *opener,
                                               enum user_namespace_file_kind kind)
{
    struct user_namespace_file file;
    assert(!user_namespace_file_open(ns, opener, kind, true, &file));
    return file;
}

static int write_text(const struct user_namespace_file *file, const struct task_struct *writer,
                      const char *text)
{
    uint32_t length = strlen(text), written = 99;
    int rc = user_namespace_file_write(file, writer, 0, text, length, &written);
    assert(written == (rc ? 0 : length));
    return rc;
}

static void expect_text(const struct user_namespace_file *file, const char *expected)
{
    char text[128] = {0}; uint32_t count;
    assert(!user_namespace_file_read(file, 0, text, sizeof(text) - 1, &count));
    assert(count == strlen(expected) && !strcmp(text, expected));
    for (uint32_t i = 0; i < count; ++i) {
        char byte;
        uint32_t n;
        assert(!user_namespace_file_read(file, i, &byte, 1, &n) && n == 1);
        assert(byte == expected[i]);
    }
    assert(!user_namespace_file_read(file, count, text, sizeof(text), &count) && !count);
}

/* Missing publication, inverse translation or preserved open references fail here. */
static void test_maps_and_lifetime(void)
{
    struct user_namespace_file initial = open_control(NULL, &root, USER_NAMESPACE_UID_MAP);
    expect_text(&initial, "         0          0 4294967295\n");
    assert(write_text(&initial, &root, "0 0 1\n") == -LINUX_EPERM);
    user_namespace_file_close(&initial);
    assert(user_namespace_id_to_kernel(NULL, false, 1234) == 1234);
    assert(user_namespace_id_from_kernel(NULL, true, UINT32_MAX) == UINT32_MAX);
    assert(user_namespace_may_setgroups(NULL));

    struct user_namespace *ns = create(&root);
    assert(user_namespace_id_to_kernel(ns, false, 0) == UINT32_MAX);
    assert(!user_namespace_may_setgroups(ns));
    struct user_namespace_file uid = open_control(ns, &root, USER_NAMESPACE_UID_MAP);
    struct user_namespace_file gid = open_control(ns, &root, USER_NAMESPACE_GID_MAP);
    expect_text(&uid, "");
    assert(!write_text(&uid, &root, "10 1000 3\n0 500 2\n"));
    assert(user_namespace_id_to_kernel(ns, false, 0) == 500);
    assert(user_namespace_id_to_kernel(ns, false, 1) == 501);
    assert(user_namespace_id_to_kernel(ns, false, 2) == UINT32_MAX);
    assert(user_namespace_id_to_kernel(ns, false, 12) == 1002);
    assert(user_namespace_id_from_kernel(ns, false, 1001) == 11);
    assert(user_namespace_id_from_kernel(ns, false, 502) == UINT32_MAX);
    expect_text(&uid, "        10       1000          3\n         0        500          2\n");
    assert(write_text(&uid, &root, "0 42 1\n") == -LINUX_EPERM);
    assert(!write_text(&gid, &root, "0 900 100\n"));
    assert(user_namespace_may_setgroups(ns));
    assert(user_namespace_id_to_kernel(ns, true, 12) == 912);
    struct user_namespace_file policy = open_control(ns, &root, USER_NAMESPACE_SETGROUPS);
    assert(write_text(&policy, &root, "deny\n") == -LINUX_EPERM);
    expect_text(&policy, "allow\n");
    put_user_ns(ns);
    expect_text(&uid, "        10       1000          3\n         0        500          2\n");
    user_namespace_file_close(&uid);
    user_namespace_file_close(&gid);
    user_namespace_file_close(&policy);
    assert(!allocations);
}

/* Invalid or OOM writes must neither consume the one-shot map nor publish IDs. */
static void test_validation_and_rollback(void)
{
    static const char *invalid[] = {
        "", "\n", "0 0 0", "0 0", "0 0 1x", "0 0 1\nx", "-1 0 1", "+0 0 1",
        "4294967295 0 1", "0 4294967295 1", "4294967294 0 2", "0 4294967294 2",
        "0 0 4294967296", "0 0 1\n0 5 1", "0 0 2\n3 1 1", "0 0 1\n\n",
        "0 0 1\n  ", "0 0 1 2", "0x1 0 1", "0 0 1\rjunk", "0 0 1\n1 1 0",
    };
    struct user_namespace *ns = create(&root);
    struct user_namespace_file file = open_control(ns, &root, USER_NAMESPACE_UID_MAP);
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        assert(write_text(&file, &root, invalid[i]) == -LINUX_EINVAL);
        assert(user_namespace_id_to_kernel(ns, false, 0) == UINT32_MAX);
    }
    const char embedded[] = {0,'0',' ','0',' ','1'};
    uint32_t n = 9;
    assert(user_namespace_file_write(&file, &root, 0, embedded, sizeof(embedded), &n) == -LINUX_EINVAL && !n);
    char page[4096]; memset(page, ' ', sizeof(page));
    assert(user_namespace_file_write(&file, &root, 0, page, sizeof(page), &n) == -LINUX_EINVAL && !n);
    assert(user_namespace_file_write(&file, &root, 1, "0 0 1", 5, &n) == -LINUX_EINVAL && !n);
    fail_allocation = true;
    assert(write_text(&file, &root, "0 0 1") == -LINUX_ENOMEM);
    fail_allocation = false;
    assert(!write_text(&file, &root, "\t0 0 4294967295 \r\n"));
    assert(user_namespace_id_to_kernel(ns, false, 4294967294u) == 4294967294u);
    assert(user_namespace_id_to_kernel(ns, false, UINT32_MAX) == UINT32_MAX);
    user_namespace_file_close(&file); put_user_ns(ns);

    ns = create(&root);
    file = open_control(ns, &root, USER_NAMESPACE_GID_MAP);
    char lines[4096]; size_t length = 0;
    for (unsigned i = 0; i <= 340; ++i) length += sprintf(lines + length, "%u %u 1\n", i, i);
    assert(write_text(&file, &root, lines) == -LINUX_EINVAL);
    char *last = strrchr(lines, '\n');
    *last = 0; last = strrchr(lines, '\n'); last[1] = 0;
    assert(!write_text(&file, &root, lines));
    assert(user_namespace_id_from_kernel(ns, true, 339) == 339);
    assert(user_namespace_id_from_kernel(ns, true, 340) == UINT32_MAX);
    user_namespace_file_close(&file); put_user_ns(ns);
    assert(!allocations);
}

/* Opener credentials, parent authority and irreversible deny prevent ID escalation. */
static void test_owner_authority(void)
{
    struct task_struct owner = {.euid = 1000, .egid = 2000};
    struct user_namespace *ns = create(&owner);
    struct user_namespace_file uid = open_control(ns, &owner, USER_NAMESPACE_UID_MAP);
    struct user_namespace_file gid = open_control(ns, &owner, USER_NAMESPACE_GID_MAP);
    struct user_namespace_file policy = open_control(ns, &owner, USER_NAMESPACE_SETGROUPS);
    assert(write_text(&uid, &root, "0 0 1\n") == -LINUX_EPERM);
    assert(write_text(&uid, &root, "0 1000 2\n") == -LINUX_EPERM);
    assert(write_text(&gid, &owner, "0 2000 1\n") == -LINUX_EPERM);
    assert(write_text(&policy, &owner, " deny\n") == -LINUX_EINVAL);
    assert(write_text(&policy, &owner, "denyxxx") == -LINUX_EINVAL);
    assert(write_text(&policy, &owner, "deny\nxxx") == -LINUX_EINVAL);
    assert(!write_text(&policy, &owner, "deny\n"));
    assert(write_text(&policy, &root, "allow") == -LINUX_EPERM);
    owner.euid = 3000; owner.egid = 4000;
    assert(!write_text(&uid, &owner, "0 1000 1\n"));
    assert(!write_text(&gid, &owner, "0 2000 1\n"));
    assert(!user_namespace_may_setgroups(ns));
    expect_text(&policy, "deny\n");
    struct task_struct member = {.user_ns = ns, .euid = 1000, .egid = 2000, .cap_effective = ALL_CAPS};
    struct user_namespace_file own = open_control(ns, &member, USER_NAMESPACE_UID_MAP);
    expect_text(&own, "         0       1000          1\n");
    struct user_namespace *nested = create(&member);
    struct user_namespace_file inherited = open_control(nested, &member, USER_NAMESPACE_SETGROUPS);
    expect_text(&inherited, "deny\n");
    assert(write_text(&inherited, &member, "allow\n") == -LINUX_EPERM);
    user_namespace_file_close(&inherited); put_user_ns(nested);
    user_namespace_file_close(&own); user_namespace_file_close(&policy);
    user_namespace_file_close(&uid); user_namespace_file_close(&gid); put_user_ns(ns);
    assert(!allocations);

    owner = (struct task_struct){.euid = 1000, .egid = 1000};
    ns = create(&owner);
    struct task_struct unprivileged = {.euid = 2000};
    assert(user_namespace_file_open(ns, &unprivileged, USER_NAMESPACE_SETGROUPS, true, &policy) == -LINUX_EACCES);
    uid = open_control(ns, &root, USER_NAMESPACE_UID_MAP);
    assert(write_text(&uid, &unprivileged, "0 1234 2\n") == -LINUX_EPERM);
    assert(!write_text(&uid, &root, "0 1234 2\n"));
    user_namespace_file_close(&uid); put_user_ns(ns);
    assert(!allocations);
}

/* Parent holes, namespace mismatch and loss of CAP_SETFCAP must reject publication. */
static void test_nested_maps_and_root_guard(void)
{
    struct user_namespace *parent = create(&root);
    struct user_namespace_file file = open_control(parent, &root, USER_NAMESPACE_UID_MAP);
    assert(!write_text(&file, &root, "0 1000 2\n5 2000 3\n"));
    user_namespace_file_close(&file);
    struct task_struct member = {.user_ns = parent, .euid = 1000, .egid = 2000, .cap_effective = ALL_CAPS};
    struct user_namespace *child = create(&member);
    file = open_control(child, &member, USER_NAMESPACE_UID_MAP);
    assert(write_text(&file, &member, "0 1 2\n") == -LINUX_EPERM);
    struct user_namespace_file ancestor = open_control(child, &root, USER_NAMESPACE_UID_MAP);
    assert(write_text(&ancestor, &root, "0 0 1\n") == -LINUX_EPERM);
    user_namespace_file_close(&ancestor);
    assert(!write_text(&file, &member, "0 5 3\n10 0 1\n"));
    assert(user_namespace_id_to_kernel(child, false, 2) == 2002);
    assert(user_namespace_id_from_kernel(child, false, 1000) == 10);
    expect_text(&file, "         0          5          3\n        10          0          1\n");
    struct task_struct own_member = {.user_ns = child, .euid = 2000, .cap_effective = ALL_CAPS};
    struct user_namespace_file own = open_control(child, &own_member, USER_NAMESPACE_UID_MAP);
    expect_text(&own, "         0          5          3\n        10          0          1\n");
    user_namespace_file_close(&own); user_namespace_file_close(&file);
    put_user_ns(child); put_user_ns(parent);

    struct task_struct limited = {.cap_effective = ALL_CAPS & ~(UINT64_C(1) << CAP_SETFCAP)};
    child = create(&limited);
    member = (struct task_struct){.user_ns = child, .cap_effective = ALL_CAPS};
    file = open_control(child, &member, USER_NAMESPACE_UID_MAP);
    assert(write_text(&file, &member, "0 0 1\n") == -LINUX_EPERM);
    assert(write_text(&file, &member, "0 1 1\n") == -LINUX_EPERM);
    user_namespace_file_close(&file);
    file = open_control(child, &limited, USER_NAMESPACE_UID_MAP);
    assert(write_text(&file, &root, "0 0 1\n") == -LINUX_EPERM);
    assert(!write_text(&file, &limited, "0 42 1\n"));
    user_namespace_file_close(&file); put_user_ns(child);
    assert(!allocations);
}

int main(void)
{
    test_maps_and_lifetime();
    test_validation_and_rollback();
    test_owner_authority();
    test_nested_maps_and_root_guard();
    puts("PASS user namespace ID maps, owner/captured authority, deny, nesting, bounds and OOM");
    return 0;
}
