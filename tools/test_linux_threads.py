#!/usr/bin/env python3
"""Run kernel futex queue contracts independently of a libc wrapper."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="reliefos-threads-") as tmp:
    for test in ("rseq", "futex_queue", "futex_pi", "process_signal_queue", "signal_info_queue", "signalfd",
                 "signal_address_space", "signal_wake", "user_gp_dispatch", "resource_limits", "membarrier_cpu"):
        output = str(Path(tmp) / test)
        subprocess.run([
            "cc", "-std=c11", "-pthread", "-g", "-O1", "-fsanitize=address,undefined",
            "-fno-sanitize-recover=all", "-ffunction-sections", "-fdata-sections",
            "-Wl,--gc-sections", "-fno-pie", "-no-pie",
            "-Iinclude", "-Iinclude", "-Iinclude/uapi", "-Iinclude",
            *(["-D_GNU_SOURCE"] if test == "signal_address_space" else []),
            *(["-DCONFIG_SWAP"] if test == "rseq" else []),
        f"tools/tests/{test}_test.c", "kernel/syscall/ipc/sysv_sem.c",
        *(["kernel/sched/task.c"] if test == "resource_limits" else []),
        *(["kernel/sched/pid_namespace.c"] if test in
          ("process_signal_queue", "signal_info_queue", "signalfd", "signal_address_space",
           "signal_wake", "user_gp_dispatch") else []),
        *(["kernel/sched/user_namespace.c"] if test in
          ("signal_info_queue", "signalfd", "signal_address_space", "user_gp_dispatch") else []),
        *(["kernel/sched/rseq.c"] if test == "rseq" else []),
        *(["kernel/ipc/futex_pi.c"] if test in ("futex_queue", "futex_pi") else []),
        *(["arch/x86_64/cpu/barrier.c", "arch/x86_64/mm/paging.c"] if test == "membarrier_cpu" else []),
        *(["kernel/syscall/io/vector.c"] if test == "signal_wake" else []),
        *(["kernel/syscall/fs/locks.c"] if test == "signal_address_space" else []), "-o", output,
        ], cwd=root, check=True)
        subprocess.run([output], cwd=root, check=True, timeout=20)
    output = str(Path(tmp) / "signal_queue_abi")
    subprocess.run(["cc", "-std=c11", "-pthread", "-O2", "-Wall", "-Wextra",
                    "tools/tests/signal_queue_abi_test.c", "-o", output], cwd=root, check=True)
    subprocess.run([output], cwd=root, check=True, timeout=20)
    output = str(Path(tmp) / "signalfd_abi")
    subprocess.run(["cc", "-std=c11", "-O2", "-Wall", "-Wextra",
                    "tools/tests/signalfd_abi_test.c", "-o", output], cwd=root, check=True)
    subprocess.run([output], cwd=root, check=True, timeout=20)
