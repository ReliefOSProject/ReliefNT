#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Install the same original grants with the SDK and the versioned kernel.
set -eu
[ "$#" = 3 ] || { echo "usage: install-licenses SRC DEST headers|kernel" >&2; exit 2; }
src=$1 dest=$2 mode=$3
case "$mode" in headers|kernel) ;; *) exit 2 ;; esac
export LC_ALL=C
mkdir -p "$dest/preferred" "$dest/exceptions"
cp "$src/LICENSE" "$src/NOTICE" "$dest/"
cp "$src/LICENSES/preferred/GPL-2.0" "$src/LICENSES/preferred/LGPL-2.0" "$dest/preferred/"
cp "$src/LICENSES/exceptions/Linux-syscall-note" "$dest/exceptions/"

# Keep the complete copyright and grant together. Read only the leading
# comment blocks of explicitly selected sources. Do not package source code.
notice()
{
    printf '\n%s\n\n' "$1"
    awk -v source="$1" '
        /\/\*/ { block = ""; comment = 1 }
        comment { block = block $0 ORS }
        /\*\// {
            comment = 0
            # Three VirtIO protocol headers carry a complete BSD grant
            # without a separate named copyright line.
            bsd = source ~ /\/virtio_(config|ids|blk)\.h$/ && block ~ /Redistribution/ && block ~ /WARRANTIES/
            if (bsd || (block ~ /Copyright/ && block ~ /Permission|Redistribution/)) {
                printf "%s", block
                found = 1
                exit
            }
        }
        END { if (!found) exit 1 }
    ' "$src/$1" || { echo "Missing redistribution notice in $1" >&2; exit 1; }
}

tmp=$(mktemp "$dest/.notices.XXXXXX")
trap 'rm -f "$tmp"' EXIT HUP INT TERM
{
    for file in drm/drm.h drm/drm_mode.h drm/drm_fourcc.h drm/virtgpu_drm.h drm/vmwgfx_drm.h \
                linux/virtio_gpu.h linux/virtio_config.h linux/virtio_ids.h linux/virtio_types.h \
                linux/virtio_ring.h linux/virtio_blk.h linux/virtio_pci.h linux/soundcard.h linux/fuse.h linux/nl80211.h; do
        notice "include/uapi/$file"
    done
    notice include/drm/drm_edid.h
    if [ "$mode" = kernel ]; then
        notice kernel/random/jitterentropy.c
        notice drivers/gpu/drm/drm_cvt.c
        notice drivers/gpu/drm/drm_edid.c
        for file in "$src"/drivers/gpu/drm/vmwgfx/protocol/*.h \
                    "$src"/drivers/gpu/drm/vmwgfx/host.c "$src"/drivers/gpu/drm/vmwgfx/mksstat.c; do
            notice "${file#"$src"/}"
        done
        cp "$src/drivers/acpi/uacpi/LICENSE" "$dest/uacpi.txt"
        cp "$src/resources/licenses/unifont-LICENSE" "$dest/unifont.txt"
    fi
} > "$tmp"
chmod 0644 "$tmp"
mv -f "$tmp" "$dest/THIRD-PARTY.txt"
