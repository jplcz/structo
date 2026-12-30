#!/bin/sh
# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause
#
# Builds the test kernel for every architecture and boots each on QEMU, all at the same time: on machines with 4 CPUs
# and 256 MiB in two NUMA nodes, and an IOMMU where QEMU has one.
# Exits with 1 if anything failed.
#
#   ./run.sh [build-directory]        (default: ./build)

set -u
here=$(cd "$(dirname "$0")" && pwd)
build=${1:-"$here/build"}

one() { # name, toolchain file, QEMU and its arguments
    name=$1 toolchain=$2
    shift 2
    if ! { cmake -S "$here" -B "$build/$name" -DCMAKE_TOOLCHAIN_FILE="$here/../$toolchain" &&
        cmake --build "$build/$name"; } >"$build/$name.log" 2>&1; then
        grep -E 'rror' "$build/$name.log" >&2
        return 1
    fi
    timeout 50 "$@" -m 256 -smp 4,sockets=2,cores=2,threads=1 \
        -object memory-backend-ram,id=near,size=128M -object memory-backend-ram,id=far,size=128M \
        -numa node,nodeid=0,cpus=0-1,memdev=near -numa node,nodeid=1,cpus=2-3,memdev=far \
        -numa dist,src=0,dst=1,val=31 -display none -monitor none -serial stdio -no-reboot \
        -kernel "$build/$name/acpi_test.elf" >"$build/$name.out" 2>&1 </dev/null
    grep -q '^passed' "$build/$name.out"
}

mkdir -p "$build"
jobs= names=
start() {
    one "$@" &
    jobs="$jobs $!"
    names="$names $1"
}
exit="-semihosting-config enable=on,target=native"
# shellcheck disable=SC2086  # the options are words
{
    start aarch64 baremetal_qemu_virt_gic/toolchain-aarch64.cmake \
        qemu-system-aarch64 -M virt,gic-version=3,iommu=smmuv3 -cpu cortex-a53 $exit
    start arm baremetal_qemu_virt_gic/toolchain-arm.cmake \
        qemu-system-arm -M virt,gic-version=2,highmem=off -cpu cortex-a15 $exit
}
start riscv64 baremetal_qemu_virt_riscv_irq/toolchain-riscv64.cmake \
    qemu-system-riscv64 -M virt,aia=aplic-imsic,iommu-sys=on
start riscv32 baremetal_qemu_virt_riscv_irq/toolchain-riscv32.cmake qemu-system-riscv32 -M virt
pc="-M q35 -device intel-iommu,intremap=on -device isa-debug-exit"
# shellcheck disable=SC2086
{
    start x86_64 baremetal_qemu_x86/toolchain-x86_64.cmake qemu-system-x86_64 $pc
    start i386 baremetal_qemu_x86/toolchain-i386.cmake qemu-system-i386 $pc
}

status=0
for job in $jobs; do
    wait "$job" || status=1
done
for name in $names; do
    echo "$name:"
    grep -E '^  (ok|FAIL|fault|      )|^(passed|failed)|PANIC' "$build/$name.out" ||
        echo "  nothing: see $build/$name.log and .out"
done
exit $status
