#!/bin/sh
# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
#
# Builds the generic timer test kernel for AArch64 and AArch32 and boots it on QEMU's virt board (GICv3) at every
# exception level the board can start at: EL3 with and without EL2, EL2, EL1. Exits non-zero if any run fails.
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

run() { # arch qemu cpu board-options
    arch=$1 qemu=$2 cpu=$3 options=$4
    name="$arch $cpu $options"
    echo "===== $name"
    timeout 60 "$qemu" -M "virt,gic-version=3,$options" -cpu "$cpu" -smp 1 -m 128 -nographic -no-reboot \
        -semihosting-config enable=on,target=native -kernel "$root/$arch/timer_test.elf"
    status=$?
    if [ "$status" -eq 0 ]; then
        summary="$summary\n  pass  $name"
    else
        summary="$summary\n  FAIL  $name (exit $status)"
        failed=1
    fi
}

# EL3 -> Secure EL1 -> EL3 -> EL2 -> EL1; EL3 without EL2; EL2 -> EL1; EL1. cortex-a53 has no FEAT_VHE (no EL2
# virtual timer); max has.
for options in secure=on,virtualization=on secure=on,virtualization=off secure=off,virtualization=on \
    secure=off,virtualization=off; do
    run aarch64 qemu-system-aarch64 max "$options"
    run arm qemu-system-arm cortex-a15 "$options"
done
run aarch64 qemu-system-aarch64 cortex-a53 secure=on,virtualization=on

printf "\nSummary:$summary\n"
exit $failed
