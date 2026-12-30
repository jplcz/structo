#!/bin/sh
# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause
#
# Builds the test kernel for every architecture and boots each twice on QEMU with a TPM, all at the same time. The TPMs
# are swtpm's: it has to be installed. x86 runs with both interfaces that its TPMs have.
# Exits with 1 if anything failed.
#
#   ./run.sh [build-directory]        (default: ./build)

set -u
here=$(cd "$(dirname "$0")" && pwd)
build=${1:-"$here/build"}
command -v swtpm >/dev/null || { echo "swtpm is not installed" >&2; exit 1; }

one() { # name, toolchain file, the TPM's device, QEMU and its arguments
    name=$1 toolchain=$2 device=$3
    shift 3
    if ! { cmake -S "$here" -B "$build/$name" -DCMAKE_TOOLCHAIN_FILE="$here/../$toolchain" &&
        cmake --build "$build/$name"; } >"$build/$name.log" 2>&1; then
        grep -E 'rror' "$build/$name.log" >&2
        return 1
    fi
    state=$(mktemp -d) # A socket's path has to be short.
    : >"$build/$name.out"
    for _ in 1 2; do
        swtpm socket --tpm2 --tpmstate "dir=$state" --ctrl "type=unixio,path=$state/s" --terminate \
            >>"$build/$name.log" 2>&1 &
        chip=$!
        tries=0
        while [ ! -S "$state/s" ] && [ $tries -lt 50 ]; do
            sleep 0.1
            tries=$((tries + 1))
        done
        timeout 50 "$@" -m 128 -display none -monitor none -serial stdio -no-reboot \
            -chardev "socket,id=chip,path=$state/s" -tpmdev emulator,id=tpm,chardev=chip -device "$device,tpmdev=tpm" \
            -kernel "$build/$name/tpm_test.elf" >>"$build/$name.out" 2>&1 </dev/null
        kill "$chip" 2>/dev/null
        wait "$chip" 2>/dev/null
        rm -f "$state/s"
    done
    rm -rf "$state"
    [ "$(grep -c '^passed' "$build/$name.out")" = 2 ] && [ "$(grep -c '^boot' "$build/$name.out")" = 2 ] &&
        [ "$(grep '^boot' "$build/$name.out" | sort -u | wc -l)" = 2 ]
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
    start aarch64 baremetal_qemu_virt_gic/toolchain-aarch64.cmake tpm-tis-device \
        qemu-system-aarch64 $arm -cpu cortex-a53
    start arm baremetal_qemu_virt_gic/toolchain-arm.cmake tpm-tis-device qemu-system-arm $arm -cpu cortex-a15
}
start riscv64 baremetal_qemu_virt_riscv_irq/toolchain-riscv64.cmake tpm-tis-device qemu-system-riscv64 -M virt
start riscv32 baremetal_qemu_virt_riscv_irq/toolchain-riscv32.cmake tpm-tis-device qemu-system-riscv32 -M virt
pc="-device isa-debug-exit"
# shellcheck disable=SC2086
{
    start x86_64 baremetal_qemu_x86/toolchain-x86_64.cmake tpm-tis qemu-system-x86_64 -M q35 $pc
    start x86_64-crb baremetal_qemu_x86/toolchain-x86_64.cmake tpm-crb qemu-system-x86_64 -M q35 $pc
    start i386 baremetal_qemu_x86/toolchain-i386.cmake tpm-tis qemu-system-i386 -M pc $pc
    start i386-crb baremetal_qemu_x86/toolchain-i386.cmake tpm-crb qemu-system-i386 -M pc $pc
}

status=0
for job in $jobs; do
    wait "$job" || status=1
done
for name in $names; do
    echo "$name:"
    grep -E '^  (ok|FAIL|fault|a )|^(boot|passed|failed)|PANIC' "$build/$name.out" ||
        echo "  nothing: see $build/$name.log and .out"
done
exit $status
