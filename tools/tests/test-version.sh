#!/bin/sh
# Standalone version renderer and kernel procfs host regression.
set -eu
src=$(CDPATH= cd -- "$(dirname "$0")/../.." && pwd)
kernel=$src
output=${1:?kernel build output directory required}
kernel_release=$(sed -n 's/^release_version=//p' "$kernel/configs/build-version")
kernel_major=${kernel_release%%.*}
kernel_minor_patch=${kernel_release#*.}
kernel_minor=${kernel_minor_patch%%.*}
kernel_patch=${kernel_minor_patch#*.}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT HUP INT TERM
${HOSTCC:-cc} -std=c11 -O2 -Wall -Wextra -Werror -I"$kernel" \
    "$kernel/tools/host/version/reliefos-version.c" \
    "$kernel/tools/host/common/io.c" "$kernel/tools/host/common/buffer.c" -o "$work/version"
render() {
    "$work/version" --version-file "$kernel/configs/build-version" \
        --source-id abc123 --epoch 1700000000 --output "$work/build.h" "$@"
}
render
grep -Fqx "#define RELIEFOS_KERNEL_VERSION \"$kernel_release\"" "$work/build.h"
render --extra-version -perf --local-version -test
grep -Fqx "#define RELIEFOS_KERNEL_VERSION \"$kernel_release-perf-test\"" "$work/build.h"
grep -Fqx "#define RELIEFOS_KERNEL_VERSION_MAJOR $kernel_major" "$work/build.h"
grep -Fqx "#define RELIEFOS_KERNEL_VERSION_MINOR $kernel_minor" "$work/build.h"
grep -Fqx "#define RELIEFOS_KERNEL_VERSION_PATCH $kernel_patch" "$work/build.h"
before=$(stat -c %y "$work/build.h")
render --extra-version -perf --local-version -test
test "$before" = "$(stat -c %y "$work/build.h")"
cp "$work/build.h" "$work/expected.h"
for suffix in 'bad/flag' 'bad"flag' 'abcdefghijklmnopqrstuvwxyz0123456789'; do
    if render --extra-version "$suffix" >"$work/rejected.log" 2>&1; then
        echo "FAIL - unsafe or oversized kernel suffix accepted: $suffix"
        exit 1
    fi
    cmp "$work/expected.h" "$work/build.h"
done
render --extra-version '' --local-version ''
grep -Fqx "#define RELIEFOS_KERNEL_VERSION \"$kernel_release\"" "$work/build.h"
mkdir -p "$work/include/generated"
cp "$work/build.h" "$work/include/generated/build_info.h"
cat > "$work/initcalls.ld" <<'EOF'
SECTIONS { fixture_init : { proc_version_initcall = .; KEEP(*(.initcall5.init)) } }
INSERT AFTER .data;
EOF
${HOSTCC:-cc} -std=c11 -O1 -g -ffunction-sections -fdata-sections \
    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-pie -no-pie \
    -D__KERNEL__ -I"$kernel/tools/tests/host-include" -I"$work/include" -I"$output/include" \
    -I"$kernel/include" -I"$kernel/include/uapi" -Wl,--gc-sections,-T,"$work/initcalls.ld" \
    "$kernel/tools/tests/proc_version_test.c" "$kernel/fs/proc/version.c" \
    "$kernel/fs/seq_file.c" "$kernel/kernel/init/version.c" -o "$work/proc-version"
"$work/proc-version" "$(cat "$output/include/config/kernel.release")"
printf 'kernel version renderer: base, suffixes, ABI, no-op, reset, validation and procfs passed\n'
