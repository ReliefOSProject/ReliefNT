#!/usr/bin/env python3
"""Exercise actual filesystem backends through the native mount graph."""

from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

SOURCES = (
    "tools/tests/native_mount_backend_test.c",
    "tools/tests/host_spinlock_fixture.c", "tools/tests/user_namespace_fixture.c",
    "tools/tests/mount_namespace_fixture.c", "tools/tests/mount_syscall_unreached.c",
    "tools/tests/nsfs_unreached.c",
    "lib/rbtree.c", "fs/mnt_idmapping.c", "kernel/user_namespace.c", "kernel/sched/cred.c",
    "fs/filesystems.c", "fs/namespace.c", "fs/vfs/mount_tree.c", "fs/vfs/mount_table.c",
    "fs/vfs/lookup_cache.c", "fs/vfs/path.c", "fs/vfs/dentry.c", "fs/vfs/attributes.c",
    "fs/vfs/mutation.c", "fs/vfs/storage_mount.c", "fs/vfs/storage_backend.c", "fs/vfs/inode.c",
    "fs/vfs/notify.c", "fs/vfs/storage_attributes.c", "fs/vfs/storage_access.c",
    "fs/vfs/storage_security.c", "fs/vfs/storage_create.c", "fs/vfs/storage_mutation.c",
    "fs/vfs/write_access.c", "fs/vfs/filesystem_instance.c", "fs/vfs/file.c", "fs/vfs/mount.c",
    "fs/vfs/mounts.c", "fs/vfs/vfs_dir.c", "fs/vfs/vfs_read.c", "fs/vfs/cluster_times.c",
    "fs/vfs/statfs.c", "fs/security/permissions.c", "fs/security/access.c", "fs/vfs/fat_options.c",
    "fs/vfs/cluster_inode.c", "lib/text_utf16.c",
    "fs/notify/core.c", "fs/notify/limits.c", "fs/notify/queue.c", "fs/notify/watch.c",
    "fs/tmpfs/tmpfs.c", "fs/tmpfs/core.c", "fs/tmpfs/native.c", "mm/physical/proc.c",
    "block/core/storage_sync.c", "block/core/storage_state.c", "block/core/storage_state_data.c",
    "block/core/volume.c", "block/core/device_number.c", "block/device/registry.c",
    "block/device/inventory.c", "block/partitions/disk_io.c", "block/partitions/partition_gpt.c",
    "block/partitions/mbr.c", "block/install/storage_installer.c", "block/install/storage_identify.c",
    "block/core/storage_block.c", "block/partitions/partition_mount.c",
    "fs/ext_common/acl.c", "fs/ext_common/alloc.c", "fs/ext_common/cache.c", "fs/ext_common/checksum.c",
    "fs/ext_common/dir.c", "fs/ext_common/extent.c", "fs/ext_common/format.c", "fs/ext_common/journal.c",
    "fs/ext_common/mount.c", "fs/ext_common/ops.c", "fs/ext_common/vfs.c", "fs/ext_common/xattr.c",
    "fs/ext_common/native.c", "fs/ext_common/sync.c", "fs/ext_common/ext2.c", "fs/ext_common/ext2_cache.c",
    "fs/ext_common/ext2_write.c", "fs/iso9660/iso.c", "fs/iso9660/native.c",
    "fs/fat/fat32_alloc.c", "fs/fat/fat32_dir.c", "fs/fat/fat32_io.c", "fs/fat/fat32_mount.c",
    "fs/fat/fat32_name.c", "fs/fat/namespace.c", "fs/fat/time.c", "fs/fat/native.c",
    "fs/exfat/exfat_cache.c", "fs/exfat/exfat_dir.c", "fs/exfat/exfat_file.c", "fs/exfat/exfat_mount.c",
    "fs/exfat/exfat_name.c", "fs/exfat/exfat_namespace.c", "fs/exfat/native.c",
)


def format_disk(filesystem, image, source):
    with image.open("wb") as output:
        output.truncate(64 * 1024 * 1024)
    if filesystem in ("ext2", "ext4"):
        features = "none,filetype,large_file,dir_index"
        if filesystem == "ext4":
            features += ",extents,64bit,metadata_csum,extra_isize,flex_bg,has_journal"
        subprocess.run(["mke2fs", "-q", "-F", "-t", filesystem, "-b", "4096", "-I", "256",
                        "-O", features, "-d", source, image], check=True)
        commands = image.with_suffix(".debugfs")
        commands.write_text(
            "mknod legacy-char c 1 3\n"
            "mknod wide-existing-block b 8 1\n"
            "set_inode_field /wide-existing-block block[0] 0\n"
            "set_inode_field /wide-existing-block block[1] 0xabcabcde\n"
        )
        subprocess.run(["debugfs", "-w", "-f", commands, image], check=True)
        return ("e2fsck", "-f", "-n")
    if filesystem == "vfat":
        subprocess.run(["mkfs.fat", "-F", "32", image], check=True)
        return ("fsck.fat", "-n")
    subprocess.run(["mkfs.exfat", image], check=True)
    return ("fsck.exfat", "-n")


class MountBackend(unittest.TestCase):
    def test_fat_ownership_options(self):
        with tempfile.TemporaryDirectory(prefix="reliefnt-fat-options-") as directory:
            binary = Path(directory) / "fat-options"
            subprocess.run([
                "clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-Iinclude", "-Iinclude/uapi",
                "tools/tests/fat_options_test.c", "fs/vfs/fat_options.c", "-o", binary,
            ], cwd=ROOT, check=True)
            subprocess.run([binary], check=True, timeout=10)

    def test_native_mounts(self):
        with tempfile.TemporaryDirectory(prefix="reliefnt-mount-backend-") as directory:
            work = Path(directory)
            binary = work / "mount-backend"
            # Clang's ASan global registration retains otherwise unused kernel
            # tables and pulls unrelated hardware callbacks into the host link.
            subprocess.run([
                "clang", "-std=c11", "-D__KERNEL__", "-g", "-gdwarf-4", "-O1", "-Wall", "-Wextra", "-Werror",
                "-Wno-error=unused-function", "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-mllvm", "-asan-globals=0",
                "-Itools/tests/host-include", "-Iinclude", "-Iinclude/uapi", *SOURCES, "-o", binary,
            ], cwd=ROOT, check=True)
            subprocess.run([binary], check=True, timeout=20)

            source = work / "source"
            source.mkdir()
            (source / "payload").write_bytes(b"stored")
            for filesystem in ("ext2", "ext4", "vfat", "exfat"):
                with self.subTest(filesystem=filesystem), tempfile.TemporaryDirectory(dir=work) as scratch:
                    image = Path(scratch) / "disk.img"
                    result = Path(scratch) / "changed.img"
                    check = format_disk(filesystem, image, source)
                    subprocess.run([binary, filesystem, image], check=True, timeout=30)
                    subprocess.run([binary, filesystem, image, result], check=True, timeout=30)
                    subprocess.run([*check, result], check=True, timeout=30)

            (source / "payload.bin").write_bytes(b"".join(bytes([block]) * 2048 for block in range(40)))
            iso = work / "readonly.iso"
            subprocess.run(["xorriso", "-as", "mkisofs", "-quiet", "-o", iso, source], check=True)
            subprocess.run([binary, "iso9660", iso], check=True, timeout=30)


if __name__ == "__main__":
    unittest.main()
