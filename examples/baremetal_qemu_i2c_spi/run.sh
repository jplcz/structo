#!/bin/sh
# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause
#
# Builds the test kernel for every board and boots each on QEMU, all at the same time. Exits with 1 if anything failed.
#
#   ./run.sh [build-directory]        (default: ./build)

set -eu
here=$(cd "$(dirname "$0")" && pwd)
build=${1:-"$here/build"}
semihosting="-semihosting-config enable=on,target=native"

machine() { # architecture, board
    case $2 in
    zynq) echo "qemu-system-arm -M xilinx-zynq-a9 $semihosting" ;;
    zcu102) echo "qemu-system-aarch64 -M xlnx-zcu102 $semihosting" ;;
    sifive_u) echo "qemu-system-$1 -M sifive_u -bios none $semihosting" ;;
    sabrelite) echo "qemu-system-arm -M sabrelite $semihosting" ;;
    imx8mp) echo "qemu-system-aarch64 -M imx8mp-evk $semihosting" ;;
    vexpress) echo "qemu-system-arm -M vexpress-a9 $semihosting" ;;
    q35) echo "qemu-system-$1 -M q35 -device isa-debug-exit" ;;
    esac
}

chip() { # board, file
    eeprom="-drive if=none,id=rom,format=raw,file=$2 -device at24c-eeprom,drive=rom"
    case $1 in # the PC has its own, without a file
    zynq | zcu102 | sifive_u) echo "-drive if=mtd,index=0,format=raw,file=$2" ;;
    sabrelite | imx8mp) echo "$eeprom,bus=i2c-bus.0,address=0x50,rom-size=32768" ;;
    vexpress) echo "$eeprom,bus=i2c,address=0x50,rom-size=32768" ;;
    esac
}

run() { # architecture, board, toolchain file
    dir=$build/$1-$2
    cmake -S "$here" -B "$dir" -DBOARD="$2" -DCMAKE_TOOLCHAIN_FILE="$here/../$3" >/dev/null
    cmake --build "$dir" >"$dir/build.log" 2>&1 || { cat "$dir/build.log"; return 1; }

    # What the chip holds, where the kernel finds something, and where it writes.
    case $2 in
    zynq) size=16777216 ;;
    zcu102) size=1048576 ;;
    sifive_u) size=33554432 ;;
    *) size=32768 ;;
    esac
    case $2 in
    zynq | zcu102 | sifive_u) host=$((size - 256)) guest=$((size / 2 + 4344)) ;;
    *) host=$((size / 2 + 32)) guest=$((size / 2 - 5)) ;;
    esac
    head -c "$size" /dev/zero | LC_ALL=C tr '\000' '\377' >"$dir/chip.img"
    printf 'made by the host' | dd of="$dir/chip.img" bs=1 seek="$host" conv=notrunc 2>/dev/null

    status=0
    # shellcheck disable=SC2046  # the options are words
    timeout 60 $(machine "$1" "$2") $(chip "$2" "$dir/chip.img") -display none -monitor none -serial stdio \
        -no-reboot -kernel "$dir/i2c_spi_test.elf" >"$dir/run.log" 2>&1 || status=1
    grep -q '^all passed' "$dir/run.log" || status=1
    if [ "$2" = q35 ]; then
        return $status
    elif [ "$(dd if="$dir/chip.img" bs=1 skip="$guest" count=17 2>/dev/null)" = "made by the guest" ]; then
        echo "  ok    the host finds what the kernel wrote" >>"$dir/run.log"
    else
        echo "  FAIL  the host does not find what the kernel wrote" >>"$dir/run.log"
        status=1
    fi
    return $status
}

mkdir -p "$build"
arm=baremetal_qemu_virt_gic/toolchain
riscv=baremetal_qemu_virt_riscv_irq/toolchain
x86=baremetal_qemu_x86/toolchain
boards="arm:zynq:$arm aarch64:zcu102:$arm riscv64:sifive_u:$riscv riscv32:sifive_u:$riscv
    arm:sabrelite:$arm aarch64:imx8mp:$arm arm:vexpress:$arm x86_64:q35:$x86 i386:q35:$x86"
jobs=
for entry in $boards; do
    arch=${entry%%:*} rest=${entry#*:}
    run "$arch" "${rest%%:*}" "${rest#*:}-$arch.cmake" &
    jobs="$jobs $!"
done
status=0
for job in $jobs; do
    wait "$job" || status=1
done
for entry in $boards; do
    arch=${entry%%:*} rest=${entry#*:}
    echo "${rest%%:*} ($arch):"
    cat "$build/$arch-${rest%%:*}/run.log" 2>/dev/null || :
done
exit $status
