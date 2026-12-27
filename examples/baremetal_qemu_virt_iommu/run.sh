#!/bin/sh
# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause
#
# Builds the test kernel for every architecture and boots each on QEMU, all at the same time. Exits with 1 if anything
# failed.
#
#   ./run.sh [build-directory]        (default: ./build)

set -eu
here=$(cd "$(dirname "$0")" && pwd)
build=${1:-"$here/build"}

machine() { # architecture
    case $1 in
    aarch64) echo "qemu-system-aarch64 -M virt,gic-version=3,highmem=off,iommu=smmuv3 -cpu cortex-a53" ;;
    arm) echo "qemu-system-arm -M virt,gic-version=3,highmem=off,iommu=smmuv3 -cpu cortex-a15" ;;
    riscv*) echo "qemu-system-$1 -M virt,iommu-sys=on -bios none" ;;
    x86_64 | i386) echo "qemu-system-$1 -M q35,kernel-irqchip=split -device intel-iommu,intremap=on -device isa-debug-exit" ;;
    esac
    case $1 in
    aarch64 | arm) echo "-global arm-smmuv3.stage=nested -semihosting-config enable=on,target=native" ;;
    esac
}

run() { # architecture, toolchain file
    dir=$build/$1
    cmake -S "$here" -B "$dir" -DCMAKE_TOOLCHAIN_FILE="$here/../$2" >/dev/null
    cmake --build "$dir" >"$dir/build.log" 2>&1 || { cat "$dir/build.log"; return 1; }
    status=0
    # One device behind a root port, on a bus of its own, and one on the root bus.
    # shellcheck disable=SC2046  # the options are words
    timeout 60 $(machine "$1") -m 128 -display none -vga none -monitor none -serial stdio -no-reboot \
        -device pcie-root-port,id=rp0,chassis=1 -device edu,bus=rp0,dma_mask=0xffffffffffffffff \
        -device edu,dma_mask=0xffffffffffffffff -kernel "$dir/iommu_test.elf" >"$dir/run.log" 2>&1 || status=1
    grep -q '^all passed' "$dir/run.log" || status=1
    return $status
}

mkdir -p "$build"
names="aarch64 arm riscv64 riscv32 x86_64 i386"
jobs=
for arch in $names; do
    case $arch in
    aarch64 | arm) toolchain=baremetal_qemu_virt_gic/toolchain-$arch.cmake ;;
    riscv*) toolchain=baremetal_qemu_virt_riscv_irq/toolchain-$arch.cmake ;;
    *) toolchain=baremetal_qemu_x86/toolchain-$arch.cmake ;;
    esac
    run "$arch" "$toolchain" &
    jobs="$jobs $!"
done
status=0
for job in $jobs; do
    wait "$job" || status=1
done
for arch in $names; do
    echo "$arch:"
    cat "$build/$arch/run.log" 2>/dev/null || :
done
exit $status
