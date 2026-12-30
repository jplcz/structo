#!/bin/sh
# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause
#
# Builds the test kernel for every architecture and boots each on QEMU, all at the same time. x86 runs twice: QEMU's own
# CPU has no MWAIT states, so where /dev/kvm can be used the host's are tried too.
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
    timeout 50 "$@" -smp 2 -m 128 -display none -monitor none -serial stdio -no-reboot \
        -kernel "$build/$name/power_test.elf" >"$build/$name.out" 2>&1 </dev/null &&
        grep -q '^passed' "$build/$name.out"
}

mkdir -p "$build"
jobs= names=
start() {
    one "$@" &
    jobs="$jobs $!"
    names="$names $1"
}
arm="-M virt,gic-version=2 -semihosting-config enable=on,target=native"
# shellcheck disable=SC2086  # the options are words
{
    start aarch64 baremetal_qemu_virt_gic/toolchain-aarch64.cmake qemu-system-aarch64 $arm -cpu cortex-a53
    start arm baremetal_qemu_virt_gic/toolchain-arm.cmake qemu-system-arm $arm -cpu cortex-a15
}
start riscv64 baremetal_qemu_virt_riscv_irq/toolchain-riscv64.cmake qemu-system-riscv64 -M virt
start riscv32 baremetal_qemu_virt_riscv_irq/toolchain-riscv32.cmake qemu-system-riscv32 -M virt
start x86_64 baremetal_qemu_x86/toolchain-x86_64.cmake qemu-system-x86_64 -M q35 -device isa-debug-exit
start i386 baremetal_qemu_x86/toolchain-i386.cmake qemu-system-i386 -M pc -device isa-debug-exit
if [ -w /dev/kvm ] && grep -qw monitor /proc/cpuinfo; then
    kvm="-accel kvm -cpu host,migratable=no -overcommit cpu-pm=on -device isa-debug-exit"
    # shellcheck disable=SC2086
    {
        start x86_64-kvm baremetal_qemu_x86/toolchain-x86_64.cmake qemu-system-x86_64 -M q35 $kvm
        start i386-kvm baremetal_qemu_x86/toolchain-i386.cmake qemu-system-x86_64 -M pc $kvm
    }
fi

status=0
for job in $jobs; do
    wait "$job" || status=1
done
for name in $names; do
    echo "$name:"
    grep -E '^  (ok|FAIL|fault)|^(passed|failed)|PANIC' "$build/$name.out" || echo "  nothing: see $build/$name.log and .out"
done
exit $status
