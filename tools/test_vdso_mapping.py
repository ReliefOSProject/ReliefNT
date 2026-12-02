#!/usr/bin/env python3
"""Exercise vDSO mapping, initial auxv and namespace exec credentials."""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    tmp = Path(os.environ.get("TMPDIR", str(Path(os.environ.get("TMPDIR", str(ROOT / "out" / "tmp"))))))
    tmp.mkdir(parents=True, exist_ok=True)
    for name in ("vdso_mapping", "vdso_auxv"):
        with tempfile.TemporaryDirectory(prefix="reliefos-vdso-map-", dir=tmp) as directory:
            binary = Path(directory) / name
            subprocess.run([
                "cc", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                "-Iinclude", "-Iinclude",
                "-Iinclude/uapi",
                "-Iinclude",
                f"tools/tests/{name}_test.c", "kernel/sched/user_namespace.c",
                "-o", str(binary),
            ], cwd=ROOT, check=True)
            subprocess.run([str(binary)], cwd=ROOT, check=True, timeout=30)


if __name__ == "__main__":
    main()
