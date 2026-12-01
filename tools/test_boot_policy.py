#!/usr/bin/env python3
"""Check the identities used by the native boot path."""
from pathlib import Path
ROOT = Path(__file__).resolve().parents[1]
assert '"RELIEFOS_ROOT"' in (ROOT / 'block/core/storage_block.c').read_text(), 'kernel recognizes the canonical GPT root name'
assert 'storage_initramfs_boot(&boot)' in (ROOT / 'kernel/init/kernel.c').read_text()
assert "kernel_name=ReliefNT" in (ROOT / "configs/build-version").read_text()
assert '#define LINUX_UTS_SYSNAME "ReliefNT"' in (ROOT / "include/reliefnt/uts.h").read_text()
print("PASS kernel boot identities")
