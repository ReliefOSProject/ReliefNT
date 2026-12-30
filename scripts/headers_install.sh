#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Keep UAPI copyright and SPDX notices intact. Compiler address-space
# annotations and the kernel compiler header do not belong in a libc build.
set -eu
src=$1
dst=$2
tmp=$dst.tmp
trap 'rm -f "$tmp"' EXIT
LC_ALL=C sed -E \
  -e '/^[[:space:]]*#[[:space:]]*include[[:space:]]*<linux\/compiler(_types)?\.h>/d' \
  -e 's/(^|[[:space:](])__(user|iomem|force)[[:space:]]+/\1/g' \
  "$src" >"$tmp"
if ! cmp -s "$tmp" "$dst" 2>/dev/null; then
    mv -f "$tmp" "$dst"
fi
