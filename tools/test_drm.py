#!/usr/bin/env python3
"""Compile Linux-6.12 DRM ABI and production-core fixtures with sanitizers."""
import argparse
from pathlib import Path
import subprocess
import os
import tempfile

ROOT = Path(__file__).resolve().parents[1]
INCLUDES = [
    "-Iinclude",
    "-Iinclude/uapi",
]
FIXTURES = [
    ("tools/tests/drm_abi_test.c", "drm-abi"),
    ("tests/host/svga_fifo.c", "svga-fifo"),
    ("tests/host/svga_stream.c", "svga-stream"),
    ("tests/host/svga_submit.c", "svga-submit"),
    ("tests/host/svga_dma.c", "svga-dma"),
    ("tests/host/svga_sync.c", "svga-sync"),
    ("tests/host/svga_exec.c", "svga-exec"),
    ("tests/host/svga_mksstat.c", "svga-mksstat"),
    ("tests/host/svga_screen.c", "svga-screen"),
    ("tests/host/intel_hd520.c", "intel-hd520"),
    ("tools/tests/drm_vma_clear_test.c", "drm-vma-clear"),
    ("tools/tests/drm_runtime_sysfs_test.c", "drm-runtime-sysfs"),
    ("tools/tests/framebuffer_drm_test.c", "framebuffer-drm"),
    ("tools/tests/console_replay_test.c", "console-replay"),
    ("tools/tests/virtgpu_console_test.c", "virtgpu-console"),
    ("tools/tests/virtgpu_dirty_test.c", "virtgpu-dirty"),
]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fixture", action="append", choices=[name for _, name in FIXTURES],
                        help="run the named fixture; repeat to select several")
    selected = parser.parse_args().fixture
    temp_parent = Path(os.environ.get("TMPDIR", str(ROOT / "out" / "tmp")))
    temp_parent.mkdir(parents=True, exist_ok=True)
    os.environ["TMPDIR"] = str(temp_parent)
    with tempfile.TemporaryDirectory(prefix="reliefos-drm-", dir=temp_parent) as directory:
        generated_include = Path(directory) / "include"
        generated_font = generated_include / "generated" / "cjk_font.h"
        generated_font.parent.mkdir(parents=True)
        generated_font.write_text(
            "static const struct { uint32_t cp; uint8_t width; uint8_t bits[32]; } "
            "cjk_glyphs[] = {{0xfffd, 1, {0}}};\n",
            encoding="utf-8",
        )
        for source, name in FIXTURES:
            if selected and name not in selected:
                continue
            binary = Path(directory) / name
            command = [
                "clang", "-std=c11", "-g", "-O1", "-Wall", "-Wextra",
                "-Werror", "-ffunction-sections", "-fdata-sections",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                *INCLUDES, source, "-Wl,--gc-sections", "-o", str(binary),
            ]
            if name in ("svga-fifo", "svga-submit"):
                command[1:1] = ["-Idrivers/gpu/drm/vmwgfx", "drivers/gpu/drm/vmwgfx/fifo.c"]
            if name == "svga-submit":
                command[1:1] = ["drivers/gpu/drm/vmwgfx/submit.c", "kernel/dma/mapping.c"]
            if name == "svga-dma":
                command[1:1] = [f"drivers/gpu/drm/vmwgfx/{part}.c" for part in ("dma", "surface", "context", "binding")]
            if name == "svga-sync":
                command[1:1] = [f"drivers/gpu/drm/vmwgfx/{part}.c"
                                for part in ("fence", "query", "buffer")]
            if name == "svga-exec":
                command[1:1] = ["-D__KERNEL__", "drivers/gpu/drm/vmwgfx/exec.c",
                                "drivers/gpu/drm/vmwgfx/buffer.c"]
            if name == "svga-mksstat":
                command[1:1] = ["drivers/gpu/drm/vmwgfx/mksstat.c"]
            if name == "svga-screen":
                command[1:1] = ["drivers/gpu/drm/vmwgfx/screen.c"]
            if name == "intel-hd520":
                # Keep unrelated ASan global registrations from retaining the
                # PCI registration and generic DRM entry points in this fixture.
                command[1:1] = ["-D__KERNEL__", "-mllvm", "-asan-globals=0", "drivers/gpu/drm/drm_modes.c", *(
                    f"drivers/gpu/drm/i915/{part}.c"
                    for part in ("device", "display", "ggtt", "blitter"))]
            if name == "drm-vma-clear":
                command[1:1] = ["-D__KERNEL__", "-Itools/tests/host-include",
                                "tools/tests/host_spinlock_fixture.c",
                                "lib/idr.c", "lib/rbtree.c", "drivers/gpu/drm/drm_mm.c",
                                "drivers/gpu/drm/drm_vma_manager.c", "drivers/gpu/drm/drm_gem.c",
                                "drivers/gpu/drm/drm_auth.c", "drivers/gpu/drm/drm_framebuffer.c",
                                "drivers/gpu/drm/mapping.c"]
            if name in ("virtgpu-console", "virtgpu-dirty"):
                command[1:1] = ["drivers/gpu/drm/virtio/damage.c"]
            if name == "virtgpu-console":
                command[1:1] = ["drivers/gpu/drm/drm_fbdev_shmem.c"]
            if name == "virtgpu-dirty":
                command[1:1] = ["drivers/gpu/drm/drm_framebuffer.c"]
            if name in ("framebuffer-drm", "console-replay"):
                command[1:1] = ["-D_GNU_SOURCE", "-mllvm", "-asan-globals=0",
                                f"-I{generated_include}", "-Itools/tests/host-include",
                                "-Idrivers/video/framebuffer",
                                "tools/tests/host_spinlock_fixture.c"]
            print("$ " + " ".join(command))
            subprocess.run(command, cwd=ROOT, check=True)
            if name == "console-replay":
                shadow_output = Path(directory) / "console-replay-shadow.bin"
                fallback_output = Path(directory) / "console-replay-fallback.bin"
                runs = [
                    ([str(binary), str(shadow_output), "shadow"], "shadow"),
                    ([str(binary), str(fallback_output), "fallback"], "fallback"),
                ]
                for arguments, mode in runs:
                    result = subprocess.run(arguments, cwd=ROOT, capture_output=True,
                                            text=True, timeout=60)
                    print(f"[{mode}] {result.stdout}", end="")
                    if result.returncode:
                        print(result.stderr, end="")
                        return result.returncode
                if shadow_output.read_bytes() != fallback_output.read_bytes():
                    print("console-replay: shadow and allocation-failure fallback differ")
                    return 1
                reference_output = ROOT / "out/task6c-console-reference/reference.bin"
                if reference_output.is_file():
                    reference = reference_output.read_bytes()
                    if shadow_output.read_bytes() != reference:
                        print("console-replay: shadow output differs from frozen direct-render reference")
                        return 1
                    if fallback_output.read_bytes() != reference:
                        print("console-replay: fallback output differs from frozen direct-render reference")
                        return 1
                    print("console-replay: both paths match frozen direct-render reference")
                print("console-replay: shadow and fallback outputs match")
            else:
                result = subprocess.run([str(binary)], cwd=ROOT, capture_output=True,
                                        text=True, timeout=30)
                print(result.stdout, end="")
                if result.returncode:
                    print(result.stderr, end="")
                    return result.returncode
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
