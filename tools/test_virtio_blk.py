#!/usr/bin/env python3
"""Check VirtIO-Block requests, geometry and ownership with the actual split ring."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class VirtioBlock(unittest.TestCase):
    def test_device_protocol(self):
        with tempfile.TemporaryDirectory(prefix="reliefnt-virtio-blk-") as directory:
            binary = Path(directory) / "virtio-blk"
            subprocess.run([
                os.environ.get("HOSTCC", "clang"), "-std=gnu11", "-O1", "-g",
                "-std=c11", "-D__KERNEL__", "-DMODULE", "-fsanitize=address,undefined",
                "-Wall", "-Wextra", "-Werror", "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                "-Itools/tests/host-include", "-Iinclude", "-Iinclude/uapi",
                "tools/tests/virtio_blk_test.c", "tools/tests/virtio_host_fixture.c",
                "tools/tests/host_spinlock_fixture.c", "drivers/block/virtio_blk.c",
                "drivers/virtio/virtio_ring.c", "kernel/dma/scatterlist.c", "lib/sg_pool.c",
                "-o", str(binary),
            ], cwd=ROOT, check=True)
            subprocess.run([str(binary)], check=True, timeout=15)


if __name__ == "__main__":
    unittest.main()
