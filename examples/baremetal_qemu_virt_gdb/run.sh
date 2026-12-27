#!/bin/sh
# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause
#
# Builds the test kernels and boots each on QEMU, all at the same time. gdb_test is debugged with gdb-multiarch as test.py
# says; crash_test crashes, and crash_test.py looks at the core file that is made of its dump.
# Exits with 1 if anything failed.
#
#   ./run.sh [build-directory]        (default: ./build)

set -eu
here=$(cd "$(dirname "$0")" && pwd)
build=${1:-"$here/build"}
gdb=${GDB:-gdb-multiarch}
GDB_OSABI=auto

build_one() { # architecture, toolchain file
    cmake -S "$here" -B "$build/$1" -DCMAKE_TOOLCHAIN_FILE="$here/../$2" >/dev/null
    cmake --build "$build/$1" >"$build/$1.log" 2>&1 || { cat "$build/$1.log"; return 1; }
}

debug() { # name, kernel, GDB's target, QEMU and its arguments
    name=$1 kernel=$2 target=$3
    shift 3
    rm -f "${build:?}/${name:?}.sock"
    timeout 50 "$@" -kernel "$build/$kernel" -display none -monitor none -no-reboot >"$build/$name.qemu" 2>&1 &
    qemu=$!
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        [ -S "$build/$name.sock" ] && break
        sleep 0.2
    done
    status=0
    (cd "$build" && GDB_TARGET="$target" timeout 45 "$gdb" -nx -batch -ex 'set pagination off' -ex 'set confirm off' \
        -ex 'set remotetimeout 5' -ex "set osabi $GDB_OSABI" -ex 'set tcp connect-timeout 10' -ex "target $target" -x "$here/test.py" "$kernel") \
        >"$build/$name.gdb" 2>&1 || status=1
    [ "$status" = 0 ] || kill "$qemu" 2>/dev/null || :
    wait "$qemu" || status=1
    return "$status"
}

crash() { # architecture, QEMU and its arguments
    dir=$build/$1
    shift
    status=0
    timeout 50 "$@" -kernel "$dir/crash_test.elf" -vga none -display none -monitor none -serial stdio >"$dir/crash.log" 2>&1 || status=1
    python3 -c 'import re, sys
sys.stdout.buffer.write(bytes.fromhex(re.search("^dump: ([0-9a-f]*)", sys.stdin.read(), re.M)[1]))' \
        <"$dir/crash.log" >"$dir/crash.dump" || status=1
    python3 "$here/../../scripts/crash_dump.py" "$dir/crash.dump" --core "$dir/crash.core" || status=1
    timeout 45 "$gdb" -nx -batch -ex 'set osabi GNU/Linux' -x "$here/crash_test.py" "$dir/crash_test.elf" \
        "$dir/crash.core" >"$dir/crash.gdb" 2>&1 || status=1
    return "$status"
}

mkdir -p "$build"
names=
build_one aarch64 baremetal_qemu_virt_gic/toolchain-aarch64.cmake & a=$!
build_one arm baremetal_qemu_virt_gic/toolchain-arm.cmake & b=$!
build_one riscv64 baremetal_qemu_virt_riscv_irq/toolchain-riscv64.cmake & c=$!
build_one riscv32 baremetal_qemu_virt_riscv_irq/toolchain-riscv32.cmake & d=$!
build_one x86_64 baremetal_qemu_x86/toolchain-x86_64.cmake & e=$!
build_one i386 baremetal_qemu_x86/toolchain-i386.cmake & f=$!
for job in $a $b $c $d $e $f; do
    wait "$job"
done

port=$(python3 -c 'import socket; s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
machine() { # architecture
    case $1 in
    aarch64) echo "qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a53 -semihosting-config enable=on,target=native" ;;
    arm) echo "qemu-system-arm -M virt,gic-version=3 -cpu cortex-a15 -semihosting-config enable=on,target=native" ;;
    riscv*) echo "qemu-system-$1 -M virt -bios none" ;;
    x86_64) echo "qemu-system-x86_64 -M q35 -device isa-debug-exit" ;;
    i386) echo "qemu-system-i386 -M pc -device isa-debug-exit" ;;
    esac
    echo "-smp 2 -m 128"
}
# shellcheck disable=SC2046  # the options are words
serial() { # name, architecture
    debug "$1" "$2/gdb_test.elf" "remote $1.sock" $(machine "$2") \
        -chardev "socket,id=gdb,path=$build/$1.sock,server=on,wait=off" -serial chardev:gdb
}
jobs=
start() { # name, and what to run
    name=$1
    shift
    "$@" &
    jobs="$jobs $!"
    names="$names $name"
}
for arch in aarch64 arm riscv64 riscv32 x86_64 i386; do
    start "$arch" serial "$arch" "$arch"
    # shellcheck disable=SC2046
    start "$arch/crash" crash "$arch" $(machine "$arch")
done
GDB_OSABI=GNU/Linux # GDB only leaves it to the stub to step a 32-bit Arm CPU if it takes the kernel for Linux.
start arm-stub-steps serial arm-stub-steps arm
GDB_OSABI=auto
# shellcheck disable=SC2046
start aarch64-udp debug aarch64-udp aarch64/gdb_test_udp.elf "remote udp:127.0.0.1:$port" $(machine aarch64) \
    -serial stdio -global virtio-mmio.force-legacy=false -netdev "user,id=n,hostfwd=udp:127.0.0.1:$port-:3333" \
    -device virtio-net-device,netdev=n

status=0
for job in $jobs; do
    wait "$job" || status=1
done
for name in $names; do
    echo "$name:"
    cat "$build/$name.gdb" "$build/$name.qemu" 2>/dev/null | grep -E '^  (ok|FAIL)|failures$|rror' || :
done
exit $status
