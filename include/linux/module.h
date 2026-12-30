/* SPDX-License-Identifier: Apache-2.0 */
#ifndef RELIEFNT_LINUX_MODULE_H
#define RELIEFNT_LINUX_MODULE_H
#include <uapi/linux/module.h>
#include <reliefnt/module.h>
#include <linux/export.h>
#include <linux/moduleparam.h>
struct module *__module_text_address(unsigned long addr);
#endif
