#!/usr/bin/env python3
"""Run actual split-ring code with a deterministic device-side ring producer."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class VirtioQueue(unittest.TestCase):
    def test_split_ring(self):
        with tempfile.TemporaryDirectory(prefix="reliefnt-virtio-") as directory:
            binary = Path(directory) / "queue"
            subprocess.run([
                os.environ.get("HOSTCC", "clang"), "-std=c11", "-D__KERNEL__", "-O1", "-g",
                "-fsanitize=address,undefined", "-Wall", "-Wextra", "-Werror",
                "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                "-Itools/tests/host-include", "-Iinclude", "-Iinclude/uapi",
                "tools/tests/virtio_queue_test.c", "tools/tests/virtio_host_fixture.c",
                "tools/tests/host_spinlock_fixture.c", "drivers/virtio/virtio_ring.c",
                "kernel/dma/scatterlist.c", "-o", str(binary),
            ], cwd=ROOT, check=True)
            subprocess.run([str(binary)], cwd=ROOT, check=True, timeout=15)


if __name__ == "__main__":
    unittest.main()
