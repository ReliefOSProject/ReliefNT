/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_SPRINTF_H
#define _LINUX_SPRINTF_H
#include <linux/types.h>
#include <linux/stdarg.h>

int sscanf(const char *buf, const char *fmt, ...) __attribute__((format(scanf, 2, 3)));
int vsscanf(const char *buf, const char *fmt, va_list args) __attribute__((format(scanf, 2, 0)));
int snprintf(char *buf, size_t size, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
int vsnprintf(char *buf, size_t size, const char *fmt, va_list args);
int scnprintf(char *buf, size_t size, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
int vscnprintf(char *buf, size_t size, const char *fmt, va_list args);
int sprintf(char *buf, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int vsprintf(char *buf, const char *fmt, va_list args);
char *kasprintf(gfp_t flags, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
char *kvasprintf(gfp_t flags, const char *fmt, va_list args);
#endif
