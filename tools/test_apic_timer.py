#!/usr/bin/env python3
"""Compile the production APIC timer calibration regression with sanitizers."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main() -> None:
    clang = shutil.which("clang")
    compiler = clang or shutil.which("cc")
    if compiler is None:
        raise RuntimeError("a C compiler is required")
    temporary = Path(os.environ.get("TMPDIR", str(ROOT / "out" / "tmp")))
    temporary.mkdir(parents=True, exist_ok=True)
    environment = {**os.environ, "TMPDIR": str(temporary)}
    with tempfile.TemporaryDirectory(prefix="reliefos-apic-timer-",
                                     dir=temporary) as directory:
        for name in ("apic_timer", "apic_directmap"):
            executable = str(Path(directory) / name)
            # Keep unrelated IO-APIC domain callbacks eligible for linker GC.
            # The direct-map fixture exercises MMIO discovery without IRQ routing.
            global_flags = []
            if name == "apic_directmap":
                global_flags = ["-mllvm", "-asan-globals=0"] if clang else ["--param=asan-globals=0"]
            subprocess.run([
                compiler, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                *global_flags,
                "-fno-omit-frame-pointer", "-ffunction-sections", "-fdata-sections",
                "-Wl,--gc-sections", "-Iinclude", "-Iinclude/uapi",
                f"tools/tests/{name}_test.c", "-o", executable,
            ], cwd=ROOT, env=environment, check=True)
            subprocess.run([executable], cwd=ROOT, env=environment,
                           check=True, timeout=30)


if __name__ == "__main__":
    main()
