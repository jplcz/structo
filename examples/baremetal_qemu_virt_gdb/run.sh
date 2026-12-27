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
        -ex 'set remotetimeout 5' -ex 'set tcp connect-timeout 10' -ex "target $target" -x "$here/test.py" "$kernel") \
        >"$build/$name.gdb" 2>&1 || status=1
    [ "$status" = 0 ] || kill "$qemu" 2>/dev/null || :
    wait "$qemu" || status=1
    return "$status"
}

crash() { # architecture, QEMU and its arguments
    dir=$build/$1
    shift
    status=0
    timeout 50 "$@" -kernel "$dir/crash_test.elf" -display none -monitor none -serial stdio >"$dir/crash.log" 2>&1 || status=1
    python3 -c 'import re, sys
sys.stdout.buffer.write(bytes.fromhex(re.search("^dump: ([0-9a-f]*)", sys.stdin.read(), re.M)[1]))' \
        <"$dir/crash.log" >"$dir/crash.dump" || status=1
    python3 "$here/../../scripts/crash_dump.py" "$dir/crash.dump" --core "$dir/crash.core" || status=1
    timeout 45 "$gdb" -nx -batch -ex 'set osabi GNU/Linux' -x "$here/crash_test.py" "$dir/crash_test.elf" \
        "$dir/crash.core" >"$dir/crash.gdb" 2>&1 || status=1
    return "$status"
}

mkdir -p "$build"
build_one aarch64 baremetal_qemu_virt_gic/toolchain-aarch64.cmake & a=$!
build_one riscv64 baremetal_qemu_virt_riscv_irq/toolchain-riscv64.cmake & b=$!
build_one riscv32 baremetal_qemu_virt_riscv_irq/toolchain-riscv32.cmake & c=$!
wait $a && wait $b && wait $c

serial() { echo "-chardev socket,id=gdb,path=$build/$1.sock,server=on,wait=off -serial chardev:gdb"; }
port=$(python3 -c 'import socket; s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
arm="qemu-system-aarch64 -M virt,gic-version=3 -cpu cortex-a53 -smp 2 -m 128 -semihosting-config enable=on,target=native"
riscv="-M virt -smp 2 -m 128 -bios none"
# shellcheck disable=SC2046,SC2086  # the options are words
{
    debug aarch64 aarch64/gdb_test.elf "remote aarch64.sock" $arm $(serial aarch64) & a=$!
    debug aarch64-udp aarch64/gdb_test_udp.elf "remote udp:127.0.0.1:$port" $arm -serial stdio \
        -global virtio-mmio.force-legacy=false -netdev "user,id=n,hostfwd=udp:127.0.0.1:$port-:3333" \
        -device virtio-net-device,netdev=n & b=$!
    debug riscv64 riscv64/gdb_test.elf "remote riscv64.sock" qemu-system-riscv64 $riscv $(serial riscv64) & c=$!
    crash aarch64 $arm & e=$!
    crash riscv64 qemu-system-riscv64 $riscv & f=$!
    crash riscv32 qemu-system-riscv32 $riscv & g=$!
    debug riscv32 riscv32/gdb_test.elf "remote riscv32.sock" qemu-system-riscv32 $riscv $(serial riscv32) & d=$!
}
status=0
for job in $a $b $c $d $e $f $g; do
    wait "$job" || status=1
done
for name in aarch64 aarch64-udp riscv64 riscv32; do
    echo "$name:"
    grep -hE '^  (ok|FAIL)|failures$|rror' "$build/$name.gdb" "$build/$name.qemu" || :
done
for name in aarch64 riscv64 riscv32; do
    echo "crash dump, $name:"
    grep -hE '^  (ok|FAIL)|failures$|rror' "$build/$name/crash.gdb" || :
done
exit $status
