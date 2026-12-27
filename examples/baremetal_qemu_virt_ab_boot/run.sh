#!/bin/sh
# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause
#
# Builds the boot loader and the programs for every architecture, makes a flash with the first program and the updates,
# and boots each on QEMU, all at the same time. Exits with 1 if anything failed.
#
#   ./run.sh [build-directory]        (default: ./build)

set -eu
here=$(cd "$(dirname "$0")" && pwd)
build=${1:-"$here/build"}
reloco=${RELOCO_INCLUDE_DIR:-"$here/../../../reloco/include"}
bios=${SEABIOS:-/usr/share/seabios/bios-256k.bin}

machine() { # architecture
    case $1 in
    aarch64) echo "qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a53 -semihosting-config enable=on,target=native" ;;
    arm) echo "qemu-system-arm -M virt,gic-version=3 -cpu cortex-a15 -semihosting-config enable=on,target=native" ;;
    riscv*) echo "qemu-system-$1 -M virt -bios none" ;;
    x86_64 | i386) echo "qemu-system-$1 -M q35 -device isa-debug-exit -drive if=pflash,unit=0,format=raw,readonly=on,file=$bios" ;;
    esac
}

run() { # architecture, toolchain file, size of the flash, size of its sectors
    dir=$build/$1
    cmake -S "$here" -B "$dir" -DCMAKE_TOOLCHAIN_FILE="$here/../$2" -DRELOCO_INCLUDE_DIR="$reloco" >/dev/null
    cmake --build "$dir" -j 4 >"$dir/build.log" 2>&1 || { cat "$dir/build.log"; return 1; }
    "$build/make_flash" "$dir/flash.img" "$3" "$4" "$dir/first.bin" "$dir/broken.bin" "$dir/last.bin"
    status=0
    # shellcheck disable=SC2046  # the options are words
    timeout 100 $(machine "$1") -m 128 -display none -monitor none -serial stdio \
        -drive if=pflash,unit=1,format=raw,file="$dir/flash.img" -kernel "$dir/loader.elf" \
        >"$dir/run.log" 2>&1 || status=1
    grep -q '^all passed' "$dir/run.log" || status=1
    return $status
}

mkdir -p "$build"
${CXX:-c++} -std=c++17 -O2 -I"$reloco" "$here/make_flash.cpp" -o "$build/make_flash"
names="aarch64 arm riscv64 riscv32 x86_64 i386"
jobs=
for arch in $names; do
    case $arch in
    aarch64 | arm) set -- baremetal_qemu_virt_gic/toolchain-$arch.cmake 0x4000000 0x40000 ;;
    riscv*) set -- baremetal_qemu_virt_riscv_irq/toolchain-$arch.cmake 0x2000000 0x40000 ;;
    *) set -- baremetal_qemu_x86/toolchain-$arch.cmake 0x200000 0x1000 ;;
    esac
    run "$arch" "$@" &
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
