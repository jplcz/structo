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
    aarch64) echo "qemu-system-aarch64 -M virt,gic-version=3,highmem=off -cpu cortex-a53" ;;
    arm) echo "qemu-system-arm -M virt,gic-version=3,highmem=off -cpu cortex-a15" ;;
    riscv*) echo "qemu-system-$1 -M virt -bios none" ;;
    x86_64 | i386) echo "qemu-system-$1 -M q35 -device isa-debug-exit" ;;
    esac
    case $1 in
    aarch64 | arm) echo "-semihosting-config enable=on,target=native" ;;
    esac
}

host_block() { # name: the last but one of the card; the kernel writes the one after it
    case $1 in
    small) echo 131070 ;;
    large) echo 8388606 ;;
    emmc) echo 8384510 ;;
    esac
}

found() { # directory, name, block in the image, text
    if [ "$(dd if="$1/$2.img" bs=512 skip="$3" count=1 2>/dev/null | head -c ${#4})" = "$4" ]; then
        echo "  ok    $2: the host finds: $4" >>"$1/run.log"
    else
        echo "  FAIL  $2: the host does not find: $4" >>"$1/run.log"
        return 1
    fi
}

run() { # architecture, toolchain file
    dir=$build/$1
    cmake -S "$here" -B "$dir" -DCMAKE_TOOLCHAIN_FILE="$here/../$2" >/dev/null
    cmake --build "$dir" >"$dir/build.log" 2>&1 || { cat "$dir/build.log"; return 1; }

    # Three controllers: a card whose addresses are bytes, one whose addresses are blocks, and an eMMC, which has its
    # boot partitions and its RPMB first in the image. Each goes to the controller before it. The files are sparse.
    for name in small large emmc; do
        rm -f "${dir:?}/${name:?}.img"
    done
    truncate -s 64M "$dir/small.img"
    truncate -s 4G "$dir/large.img"
    truncate -s 4292870144 "$dir/emmc.img" # 4 GiB - 4 MiB, with 3 MiB of small partitions
    for name in small large emmc; do
        printf 'made by the host' | dd of="$dir/$name.img" bs=512 seek="$(host_block "$name")" conv=notrunc 2>/dev/null
    done

    status=0
    # shellcheck disable=SC2046  # the options are words
    timeout 60 $(machine "$1") -m 128 -display none -vga none -monitor none -serial stdio -no-reboot \
        -drive if=none,id=small,format=raw,file="$dir/small.img" \
        -drive if=none,id=large,format=raw,file="$dir/large.img" \
        -drive if=none,id=emmc,format=raw,file="$dir/emmc.img" \
        -device sdhci-pci -device sd-card,drive=small \
        -device sdhci-pci -device sd-card,drive=large \
        -device sdhci-pci -device emmc,drive=emmc,boot-partition-size=1048576,rpmb-partition-size=1048576 \
        -kernel "$dir/sdhci_test.elf" >"$dir/run.log" 2>&1 || status=1
    grep -q '^all passed' "$dir/run.log" || status=1
    for name in small large emmc; do
        found "$dir" "$name" "$(($(host_block "$name") + 1))" "made by the guest" || status=1
    done
    found "$dir" emmc 5 "made by the guest, in the first boot partition" || status=1
    found "$dir" emmc 2053 "made by the guest, in the second boot partition" || status=1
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
