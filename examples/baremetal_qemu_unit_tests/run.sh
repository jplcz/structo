#!/bin/sh
# SPDX-FileCopyrightText: 2027 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause
#
# Builds the kernels with unit tests for every architecture and boots each on QEMU, all at the same time. Those that fail
# on purpose have to: they show that a failure is seen here. Exits with 1 if anything else happened.
#
#   ./run.sh [build-directory] [cmake options]        (default: ./build; such as -DONLY=bitmap.* -DSEED=7)

set -u
here=$(cd "$(dirname "$0")" && pwd)
build=${1:-"$here/build"}
[ $# = 0 ] || shift
case $build in -*) echo "the first argument is the build directory" >&2; exit 1 ;; esac
options=$*

boot() { # kernel, QEMU and its arguments
    kernel=$1
    shift
    timeout 50 "$@" -m 128 -display none -monitor none -serial stdio -no-reboot -kernel "$dir/$kernel.elf" \
        >"$dir/$kernel.out" 2>&1 </dev/null
}
fails() { # kernel, the test that fails, what else it says; then QEMU and its arguments
    kernel=$1 test=$2 text=$3
    shift 3
    if boot "$kernel" "$@" || ! grep -q "^FAILED failing.$test" "$dir/$kernel.out" || ! grep -q "$text" "$dir/$kernel.out"; then
        echo "$kernel has to fail in failing.$test and to say \"$text\"" >>"$dir/wrong"
    fi
}
one() { # name, toolchain file, QEMU and its arguments
    dir=$build/$1 toolchain=$2
    shift 2
    # shellcheck disable=SC2086  # the options are words
    if ! { cmake -S "$here" -B "$dir" -DCMAKE_TOOLCHAIN_FILE="$here/../$toolchain" $options &&
        cmake --build "$dir"; } >"$dir.log" 2>&1; then
        grep -E 'rror' "$dir.log" | sort -u | head -n 8 >&2
        return 1
    fi
    : >"$dir/wrong"
    fails failing_1 a_check 'left:  2' "$@" &
    fails failing_2 an_assertion 'it is never so large' "$@" &
    fails failing_3 an_instruction 'fault\|exception' "$@" &
    status=0
    boot unit_tests "$@" || status=1
    wait
    grep -q '^reloco-test: [1-9][0-9]* passed, 0 failed' "$dir/unit_tests.out" && [ ! -s "$dir/wrong" ] && [ $status = 0 ]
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

status=0
for job in $jobs; do
    wait "$job" || status=1
done
for name in $names; do
    echo "$name:"
    # Not what the firmware prints before the kernel begins.
    tr -d '\r' 2>/dev/null <"$build/$name/unit_tests.out" | sed -n '/^\(FAILED\|skipped\|not checked\|reloco-test\|PANIC\)/,$p' | sed 's/^/  /' | grep . ||
        echo "  nothing: see $build/$name.log and $build/$name/unit_tests.out"
    sed 's/^/  /' "$build/$name/wrong" 2>/dev/null
done
exit $status
