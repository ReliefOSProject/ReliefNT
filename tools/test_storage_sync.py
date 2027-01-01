#!/usr/bin/env python3
"""Test real storage sync routing and ATA command submission with fault injection."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="reliefos-storage-sync-") as directory:
    binary = str(Path(directory) / "sync")
    subprocess.run(["cc", "-std=c11", "-O2", "-g", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", "-fno-pie", "-no-pie",
                    "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                    "-Itools/tests/host-include", "-Iinclude", "-Iinclude/uapi",
                    "tools/tests/storage_sync_test.c",
                    "tools/tests/host_spinlock_fixture.c",
                    "block/core/storage_sync.c", "block/core/storage_state_data.c",
                    "block/device/registry.c", "block/blk-flush.c",
                    "drivers/storage/ide/storage_ide.c", "-o", binary], cwd=ROOT, check=True)
    subprocess.run([binary], cwd=ROOT, check=True, timeout=30)
