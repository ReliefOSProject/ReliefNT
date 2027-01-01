/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_PSTORE_H
#define RELIEFNT_PSTORE_H

#include <reliefnt/memory_topology.h>

struct ramoops_config {
    struct mm_boot_ram_reservation memory;
    uint32_t record_size;
};

struct vfs_mount;

#ifdef CONFIG_PSTORE
/** @brief Parse early ramoops options. An empty configuration disables storage. */
void pstore_configure(const char *cmdline, struct ramoops_config *config);
/** @brief Import records from the validated, reserved RAM before starting other CPUs. */
void pstore_init(const struct ramoops_config *config);
/** @brief Stage the newest kernel messages under the elected panic owner's control. */
void pstore_panic_begin(void);
/** @brief Append a complete, uncolored panic report line without blocking. */
void pstore_panic_line(const char *line, size_t length);
/** @brief Publish the completed crash record before halting. */
void pstore_panic_commit(void);
/** @brief Build a detached pstore mount backed by the global recovered records. */
int pstore_create_mount(const char *source, uint64_t flags, const char *options,
                        struct vfs_mount **out);
#else
static inline void pstore_configure(const char *cmdline, struct ramoops_config *config)
{ (void)cmdline; *config = (struct ramoops_config){0}; }
static inline void pstore_init(const struct ramoops_config *config) { (void)config; }
static inline void pstore_panic_begin(void) {}
static inline void pstore_panic_line(const char *line, size_t length)
{ (void)line; (void)length; }
static inline void pstore_panic_commit(void) {}
#endif

#endif
