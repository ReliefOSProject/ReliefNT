#!/usr/bin/env python3
"""Host regression coverage for user-return fast resume and EEVDF accounting."""

from pathlib import Path
import os
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def run_host_fixture() -> None:
    compiler = shutil.which("clang") or shutil.which("cc")
    if compiler is None:
        raise RuntimeError("a C compiler is required for the scheduler host fixture")
    temporary = Path(os.environ.get("TMPDIR", ROOT / "out" / "tmp"))
    temporary.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="reliefos-sched-resume-",
                                     dir=temporary) as directory:
        executable = str(Path(directory) / "sched-resume")
        env = os.environ.copy()
        env["TMPDIR"] = str(temporary)
        subprocess.run([
            compiler, "-std=c11", "-O1", "-g", "-fsanitize=address,undefined",
            "-fno-omit-frame-pointer", "-ffunction-sections", "-fdata-sections",
            "-Wl,--gc-sections", "-Iinclude", "-Iinclude",
            "-Iinclude/uapi", "-Iinclude",
            "tools/tests/sched_resume_test.c", "-o", executable,
        ], cwd=ROOT, env=env, check=True)
        subprocess.run([executable], cwd=ROOT, env=env, check=True, timeout=30)


if __name__ == "__main__":
    run_host_fixture()
