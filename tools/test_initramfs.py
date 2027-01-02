#!/usr/bin/env python3
"""Construct real tmpfs roots through the production newc and VFS name walker."""
from pathlib import Path
import gzip
import os
import random
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class Initramfs(unittest.TestCase):
    def test_root_objects_links_devices_and_rollback(self):
        with tempfile.TemporaryDirectory(prefix="reliefnt-initramfs-") as directory:
            work = Path(directory)
            (work / "usr").mkdir()
            (work / "usr/中文").write_bytes(b"native archive\n")
            os.link(work / "usr/中文", work / "hard")
            (work / "bin").symlink_to("usr")
            (work / "usr/中文").chmod(0o751)
            archive = work / "root.cpio"
            with archive.open("wb") as output:
                subprocess.run(["cpio", "-o", "-H", "newc", "--null", "--quiet"], cwd=work,
                    input="usr\0bin\0usr/中文\0hard\0".encode(), stdout=output,
                    stderr=subprocess.PIPE, check=True)
            (work / "large").write_bytes(b"0123456789abcdef" * 25001 + random.Random(5).randbytes(38000))
            stream = subprocess.run(["cpio", "-o", "-H", "newc", "--quiet"],
                cwd=work, input=b"large\n", stdout=subprocess.PIPE, check=True).stdout
            gz = gzip.compress(stream, mtime=0)
            zstd = subprocess.run(["zstd", "-q", "--check", "--no-content-size", "-c"],
                input=stream, stdout=subprocess.PIPE, check=True).stdout
            variants = (gz, zstd, archive.read_bytes() + gz + b"\0\0" + zstd,
                        gzip.compress(stream, compresslevel=0, mtime=0))
            archives = []
            for i, variant in enumerate(variants):
                path = work / f"variant-{i}"
                path.write_bytes(variant)
                archives.append(path)
            invalid = []
            for i, stream in enumerate((gz[:-3], gz[:-8] + bytes([gz[-8] ^ 1]) + gz[-7:],
                                         zstd[:-1], zstd[:-1] + bytes([zstd[-1] ^ 1]))):
                path = work / f"invalid-{i}"
                path.write_bytes(stream)
                invalid.append(path)

            binary = work / "unpack"
            subprocess.run(["clang", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-D_GNU_SOURCE", "-Itools/tests/host-include", "-Iinclude", "-Iinclude/uapi",
                "-DCONFIG_RD_GZIP=1", "-DCONFIG_RD_ZSTD=1",
                "tools/tests/initramfs_test.c", "fs/initramfs/archive.c", "fs/initramfs/unpack.c",
                "fs/initramfs/decode.c", "lib/decompress/inflate.c", "lib/decompress/zstd/zstddeclib.c",
                "fs/initramfs/view.c", "fs/initramfs/records.c", "fs/tmpfs/core.c", "mm/physical/proc.c",
                "fs/vfs/mount_tree.c", "fs/vfs/lookup_cache.c", "fs/vfs/path.c", "fs/vfs/dentry.c",
                "kernel/user_namespace.c", "fs/namespace.c", "fs/mnt_idmapping.c", "lib/rbtree.c",
                "tools/tests/mount_namespace_fixture.c", "tools/tests/user_namespace_fixture.c",
                "tools/tests/host_spinlock_fixture.c",
                "-o", str(binary)], cwd=ROOT, check=True)
            subprocess.run([binary, archive, work / "large", *archives, *invalid], check=True, timeout=30)


if __name__ == "__main__":
    unittest.main()
