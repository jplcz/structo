#!/bin/sh
# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
#
# Builds the RISC-V interrupt controller test kernel for RV64 and RV32 and boots it on QEMU's virt board with each
# interrupt controller: the PLIC (aia=none), the APLIC in direct mode (aia=aplic) and the APLIC with IMSICs
# (aia=aplic-imsic), each with the SiFive CLINT (aclint=off) and with the ACLINT devices (aclint=on: MTIMER, MSWI and
# SSWI; with aia=aplic-imsic only the MTIMER). Exits non-zero if any run fails.
#
#   ./run_matrix.sh [build-root]        (default: ./build)

set -u
here=$(cd "$(dirname "$0")" && pwd)
root=${1:-"$here/build"}
failed=0
summary=""

for arch in riscv64 riscv32; do
    cmake -S "$here" -B "$root/$arch" -DCMAKE_TOOLCHAIN_FILE="$here/toolchain-$arch.cmake" >/dev/null &&
        cmake --build "$root/$arch" >/dev/null || { echo "build failed: $arch"; exit 1; }
done

run() { # arch qemu cpu aia aclint
    arch=$1 qemu=$2 cpu=$3 aia=$4 aclint=$5
    name="$arch aia=$aia aclint=$aclint"
    echo "===== $name"
    timeout 60 "$qemu" -M "virt,aia=$aia,aclint=$aclint" -cpu "$cpu,smaia=true,ssaia=true" -smp 1 -m 128 -nographic -bios none \
        -no-reboot -kernel "$root/$arch/riscv_irq_test.elf"
    status=$?
    if [ "$status" -eq 0 ]; then
        summary="$summary\n  pass  $name"
    else
        summary="$summary\n  FAIL  $name (exit $status)"
        failed=1
    fi
}

for aia in none aplic aplic-imsic; do
    for aclint in off on; do
        run riscv64 qemu-system-riscv64 rv64 "$aia" "$aclint"
        run riscv32 qemu-system-riscv32 rv32 "$aia" "$aclint"
    done
done

printf "\nSummary:$summary\n"
exit $failed
