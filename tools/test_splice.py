#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise production page transfers with controlled provider and ownership failures."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile

from kernel_test_sources import module_text
from test_syscall_io import function

ROOT = Path(__file__).resolve().parents[1]


def main():
    """Run the production bodies with ASan/UBSan at both optimization levels."""
    compiler = shutil.which("clang") or shutil.which("cc")
    temporary = Path(os.environ.get("TMPDIR", str(ROOT / "out/tmp")))
    temporary.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="splice-host-", dir=temporary) as directory:
        work = Path(directory)
        source = module_text("syscall_dispatch")
        helpers = [function(source, name) for name in
                   ("file_can_read", "file_can_write", "task_device_is", "task_file_for_io")]
        (work / "splice_helpers.inc").write_text("\n\n".join(helpers))
        for optimization in ("-O0", "-O2"):
            binary = work / ("splice" + optimization)
            command = [compiler, "-std=gnu11", optimization, "-g", "-Wall", "-Wextra", "-Werror",
                       "-Wno-unused-function", "-DCONFIG_SWAP=1", "-DCONFIG_FUSE_FS=1",
                       "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                       "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                       "-Iinclude", "-Iinclude/uapi", "-I" + str(work),
                       "tools/tests/splice_transfer_test.c", "kernel/sync/wait.c", "fs/vfs/object.c",
                       "-o", str(binary)]
            print("+ " + " ".join(command), flush=True)
            subprocess.run(command, check=True, cwd=ROOT)
            subprocess.run([binary], check=True, cwd=ROOT, timeout=30)


if __name__ == "__main__":
    main()
