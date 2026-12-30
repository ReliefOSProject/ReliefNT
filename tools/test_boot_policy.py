#!/usr/bin/env python3
"""Check the identities used by the native boot path."""
from pathlib import Path
ROOT = Path(__file__).resolve().parents[1]
assert 'rootfs_initcall(populate_rootfs)' in (ROOT / 'kernel/init/kernel.c').read_text()
assert "kernel_name=ReliefNT" in (ROOT / "configs/build-version").read_text()
assert '.sysname = RELIEFOS_KERNEL_NAME' in (ROOT / "kernel/init/version.c").read_text()
print("PASS kernel boot identities")
