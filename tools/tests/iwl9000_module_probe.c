/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

/** @brief Require one observable module lifecycle result in the guest.
 * @param success True when the operation satisfied its contract.
 * @param operation Stable diagnostic label with no firmware or key material.
 */
static void require(bool success, const char *operation)
{
    if (!success) {
        fprintf(stderr, "[iwl9000-module] FAIL %s errno=%d (%s)\n",
                operation, errno, strerror(errno));
        exit(EXIT_FAILURE);
    }
}

/** @brief Inspect the real kernel module list for the driver under test.
 * @return True when the exact iwl9000 module name is published.
 */
static bool module_present(void)
{
    FILE *stream = fopen("/proc/modules", "r");
    require(stream != NULL, "open module list");
    bool found = false;
    char line[512];
    while (fgets(line, sizeof(line), stream)) {
        if (!strncmp(line, "iwl9000 ", sizeof("iwl9000 ") - 1)) found = true;
    }
    require(!ferror(stream), "read module list");
    require(!fclose(stream), "close module list");
    return found;
}

/** @brief Exercise the actual AC 9462 module without a matching PCI function.
 * @param argc Expected module path argument count.
 * @param argv Read-only staged module path matching the running kernel.
 * @return Zero after repeated load, duplicate-load and unload checks.
 * The surrounding OS test owns the QEMU device inventory. This probe covers
 * symbol resolution and registration cleanup with absent hardware.
 */
int main(int argc, char **argv)
{
    require(argc == 2, "module path argument");
    require(!module_present(), "initial module absence");
    int file = open(argv[1], O_RDONLY | O_CLOEXEC);
    require(file >= 0, "open staged module");
    for (unsigned iteration = 0; iteration < 8; ++iteration) {
        require(!syscall(SYS_finit_module, file, "", 0), "load AC 9462 module");
        require(module_present(), "module publication");
        errno = 0;
        require(syscall(SYS_finit_module, file, "", 0) == -1 && errno == EEXIST,
                "duplicate module errno");
        require(!syscall(SYS_delete_module, "iwl9000", O_NONBLOCK), "unload AC 9462 module");
        require(!module_present(), "module removal");
        errno = 0;
        require(syscall(SYS_delete_module, "iwl9000", O_NONBLOCK) == -1 && errno == ENOENT,
                "absent module errno");
    }
    require(!close(file), "close staged module");
    puts("[wlan-qa] iwl9000 module load/unload passed (8 cycles, hardware absent)");
    return EXIT_SUCCESS;
}
