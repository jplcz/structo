#!/bin/sh
# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
#
# Builds the GIC test kernel for AArch64 and AArch32 and boots it on QEMU's virt board with every GIC version and
# Security setting. Exits non-zero if any run fails.
#
#   ./run_matrix.sh [build-root]        (default: ./build)

set -u
here=$(cd "$(dirname "$0")" && pwd)
root=${1:-"$here/build"}
failed=0
summary=""

for arch in aarch64 arm; do
    cmake -S "$here" -B "$root/$arch" -DCMAKE_TOOLCHAIN_FILE="$here/toolchain-$arch.cmake" >/dev/null &&
        cmake --build "$root/$arch" >/dev/null || { echo "build failed: $arch"; exit 1; }
done

run() { # arch qemu cpu gic secure
    arch=$1 qemu=$2 cpu=$3 gic=$4 secure=$5
    name="$arch gicv$gic secure=$secure"
    echo "===== $name"
    timeout 60 "$qemu" -M "virt,gic-version=$gic,secure=$secure" -cpu "$cpu" -smp 1 -m 128 -nographic -no-reboot \
        -semihosting-config enable=on,target=native -kernel "$root/$arch/gic_test.elf"
    status=$?
    if [ "$status" -eq 0 ]; then
        summary="$summary\n  pass  $name"
    else
        summary="$summary\n  FAIL  $name (exit $status)"
        failed=1
    fi
}

for gic in 2 3; do
    for secure in off on; do
        run aarch64 qemu-system-aarch64 cortex-a53 "$gic" "$secure"
        run arm qemu-system-arm cortex-a15 "$gic" "$secure"
    done
done

printf "\nSummary:$summary\n"
exit $failed
