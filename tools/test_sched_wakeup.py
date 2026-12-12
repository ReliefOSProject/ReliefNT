#!/usr/bin/env python3
"""Exercise production scheduler wakeups and reschedule IPI boundaries."""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    temporary = Path(os.environ.get("TMPDIR", ROOT / "out/tmp"))
    temporary.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="sched-wakeup-", dir=temporary) as directory:
        for name in ("sched_wakeup", "smp_reschedule", "sched_clock", "kvm_sched_clock",
                     "sched_deadline", "sched_policy"):
            binary = Path(directory) / name
            sources = [f"tools/tests/{name}_test.c"]
            if name == "sched_deadline":
                sources.append("kernel/sched/pid_namespace.c")
            if name == "kvm_sched_clock":
                sources.extend(("-DRELIEFNT_KVM_CLOCK_HOST_TEST", "arch/x86_64/cpu/kvm_clock.c"))
            subprocess.run(["clang", "-std=c11", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                "-Iinclude", "-Iinclude/uapi", *sources,
                "-o", str(binary)], cwd=ROOT, check=True)
            subprocess.run([str(binary)], cwd=ROOT, check=True, timeout=20)


if __name__ == "__main__":
    main()
