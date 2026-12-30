/* SPDX-License-Identifier: Apache-2.0 */
#ifndef _LINUX_THREADS_H
#define _LINUX_THREADS_H
#define PID_MAX_DEFAULT 32768
#define PID_MAX_LIMIT (sizeof(long) > 4 ? 4194304 : PID_MAX_DEFAULT)
#define PIDS_PER_CPU_DEFAULT 1024
#define PIDS_PER_CPU_MIN 8
#endif
