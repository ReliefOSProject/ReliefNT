/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_MODULEPARAM_H
#define RELIEFNT_MODULEPARAM_H

#include <reliefnt/module.h>

/* Linux 6.12 moduleparam.h descriptor layout, shared by built-ins and .ko files. */
enum { KERNEL_PARAM_OPS_FL_NOARG = 1u };
enum { KERNEL_PARAM_FL_UNSAFE = 1u, KERNEL_PARAM_FL_HWPARAM = 2u };
struct kernel_param;
struct kernel_param_ops {
    unsigned int flags;
    int (*set)(const char *value, const struct kernel_param *kp);
    int (*get)(char *buffer, const struct kernel_param *kp);
    void (*free)(void *arg);
};
struct kparam_string {
    unsigned int maxlen;
    char *string;
};
struct kparam_array {
    unsigned int max, elemsize;
    unsigned int *num;
    const struct kernel_param_ops *ops;
    void *elem;
};
struct kernel_param {
    const char *name;
    struct module *mod;
    const struct kernel_param_ops *ops;
    const uint16_t perm;
    int8_t level;
    uint8_t flags;
    union {
        void *arg;
        const struct kparam_string *str;
        const struct kparam_array *arr;
    };
};
extern const struct kernel_param __start___param[], __stop___param[];

/* Setters run with the module pinned. Getters receive one sysfs page and
 * return a byte count excluding the NUL. Only the framework frees charp. */
#define __RN_PARAM_DECL(kind, ctype) \
    typedef ctype __rn_param_type_##kind; \
    extern const struct kernel_param_ops param_ops_##kind; \
    int param_set_##kind(const char *value, const struct kernel_param *kp); \
    int param_get_##kind(char *buffer, const struct kernel_param *kp)
__RN_PARAM_DECL(bool, bool);
__RN_PARAM_DECL(byte, unsigned char);
__RN_PARAM_DECL(short, short);
__RN_PARAM_DECL(ushort, unsigned short);
__RN_PARAM_DECL(int, int);
__RN_PARAM_DECL(uint, unsigned int);
__RN_PARAM_DECL(long, long);
__RN_PARAM_DECL(ulong, unsigned long);
__RN_PARAM_DECL(ullong, unsigned long long);
__RN_PARAM_DECL(hexint, unsigned int);
__RN_PARAM_DECL(charp, char *);
#undef __RN_PARAM_DECL
extern const struct kernel_param_ops param_ops_string, param_array_ops;
int param_set_copystring(const char *value, const struct kernel_param *kp);
int param_get_string(char *buffer, const struct kernel_param *kp);
void param_free_charp(void *arg);

#ifdef MODULE
#define MODULE_PARAM_PREFIX ""
#else
#define MODULE_PARAM_PREFIX KBUILD_MODNAME "."
#endif
#define __RN_PARAM(label, callbacks, mode, member, ptr) \
    _Static_assert(!((mode) & ~0664u), "invalid module parameter permissions"); \
    static const struct kernel_param __param_##label \
    __attribute__((used, section("__param"), aligned(8))) = { \
        .name = MODULE_PARAM_PREFIX #label, .mod = THIS_MODULE, .ops = (callbacks), \
        .perm = (mode), .level = -1, .member = (ptr) }
#define __RN_CHECK_PARAM(variable, ctype) \
    _Static_assert(__builtin_types_compatible_p(__typeof__(variable), ctype), \
                   "module parameter type mismatch")
#define module_param_cb(label, callbacks, ptr, mode) \
    __RN_PARAM(label, callbacks, mode, arg, ptr)
#define module_param_named(label, variable, kind, mode) \
    __RN_CHECK_PARAM(variable, __rn_param_type_##kind); \
    module_param_cb(label, &param_ops_##kind, &(variable), mode); \
    MODULE_INFO(parmtype, #label ":" #kind)
#define module_param(label, kind, mode) \
    __RN_CHECK_PARAM(label, __rn_param_type_##kind); \
    module_param_cb(label, &param_ops_##kind, &(label), mode); \
    MODULE_INFO(parmtype, #label ":" #kind)
#define module_param_string(label, buffer, len, mode) \
    static const struct kparam_string __param_string_##label = { (len), (buffer) }; \
    __RN_PARAM(label, &param_ops_string, mode, str, &__param_string_##label); \
    MODULE_INFO(parmtype, #label ":string")
#define __RN_ARRAY_PARAM(label, values, ctype, callbacks, type_name, count, mode) \
    __RN_CHECK_PARAM((values)[0], ctype); \
    _Static_assert(!__builtin_types_compatible_p(__typeof__(values), __typeof__(&(values)[0])), \
                   "module_param_array requires a fixed array"); \
    static const struct kparam_array __param_arr_##label = { \
        .max = sizeof(values) / sizeof((values)[0]), .elemsize = sizeof((values)[0]), \
        .num = (count), .ops = (callbacks), .elem = (values) }; \
    __RN_PARAM(label, &param_array_ops, mode, arr, &__param_arr_##label); \
    MODULE_INFO(parmtype, #label ":array of " type_name)
#define module_param_array_named(label, values, kind, count, mode) \
    __RN_ARRAY_PARAM(label, values, __rn_param_type_##kind, &param_ops_##kind, #kind, count, mode)
#define module_param_array(label, kind, count, mode) \
    __RN_ARRAY_PARAM(label, label, __rn_param_type_##kind, &param_ops_##kind, #kind, count, mode)
#define MODULE_PARM_DESC(name, description) MODULE_INFO(parm, #name ":" description)

#define MODULE_PARAMETER_NAME_LEN 256u
struct module_parameter_info {
    char name[MODULE_PARAMETER_NAME_LEN];
    unsigned int permissions;
};
/** @brief Enumerate visible attributes of an actual builtin or LIVE module.
 * @param module Borrowed terminated module name.
 * @param index Zero-based visible parameter index.
 * @param out Caller-owned descriptor snapshot with no runtime pointers.
 * @return Zero or negative errno. Execution ownership required; dynamic code
 * is pinned only while copying, with no allocation under the registry lock.
 */
int module_parameter_at(const char *module,size_t index,struct module_parameter_info *out);
/** @brief Read one visible parameter while its exact runtime remains pinned.
 * @param module Borrowed terminated module name.
 * @param name Borrowed terminated parameter name.
 * @param offset Stream byte offset.
 * @param buffer Writable output, NULL only for zero capacity.
 * @param capacity Maximum output bytes.
 * @param written Required actual byte count, cleared on error.
 * @return Zero or negative errno; execution ownership serializes setters and
 * readers. Does not hold the module registry lock across formatting.
 */
int module_parameter_read(const char *module,const char *name,uint64_t offset,void *buffer,uint32_t capacity,uint32_t *written);
/** @brief Set a writable parameter with normal sysfs string semantics.
 * @param module Borrowed module name.
 * @param name Borrowed parameter name.
 * @param buffer Complete write payload, not necessarily NUL terminated.
 * @param length Payload byte count.
 * @param written Required result, full length on success, zero on error.
 * @return Zero or negative errno. Task/execution ownership required; a LIVE
 * image pin spans lookup/allocation/store and is balanced on all returns.
 * Permission-zero and readonly descriptors cannot be written even by root.
 */
int module_parameter_write(const char *module,const char *name,const void *buffer,uint32_t length,uint32_t *written);
/** @brief List builtin modules with at least one visible parameter.
 * @param index Zero-based distinct module index in linker table order.
 * @param out Writable MODULE_NAME_LEN-byte name.
 * @return Zero or ENOENT/EINVAL. No allocation, locks or ownership transfer.
 */
int module_parameter_builtin_at(size_t index,char out[MODULE_NAME_LEN]);
/** @brief Test a permanent builtin parameter namespace.
 * @param name Borrowed terminated module name.
 * @return Whether any builtin descriptor belongs to it, including invisible
 * attributes. No allocation, synchronization or ownership transfer.
 */
bool module_parameter_builtin_exists(const char *name);
/** @brief Apply fully qualified builtin parameters before driver initcalls.
 * @param arguments Borrowed terminated boot command line, nullable.
 * @return Zero or negative parse/allocation errno. Boot task context after
 * heap initialization and before SMP driver access. Unknown options are left
 * to their own boot parsers; quoted values and dash equivalence are accepted.
 */
int module_parameters_boot(const char *arguments);

#endif
