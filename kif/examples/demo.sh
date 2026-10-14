#!/bin/sh
# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
#
# Builds and runs the examples against structo's kobj (include/structo/kobj: C header + kobj_c.cpp + kobj.hpp):
#   classes/        a C driver implementing a kif interface
#   porting/legacy  the "before" of the porting example (hand-written ops table)
#   porting/ported  the "after" (kif interface + kobj method table); same main.c, same output
#
#   ./demo.sh [-o OUTDIR]     default OUTDIR: ./out/demo
# Needs python3 and a C compiler (CC, default cc).

set -eu

here=$(cd "$(dirname "$0")" && pwd)
python=${PYTHON:-python3}
cc=${CC:-cc}
out=$here/out/demo
if [ "${1:-}" = "-o" ]; then
    out=$2
fi
mkdir -p "$out"
export PYTHONPATH="$(dirname "$here")${PYTHONPATH:+:$PYTHONPATH}"
structo_inc=$(dirname "$(dirname "$here")")/include
# RELOCO_INCLUDE overrides the default sibling checkout (CMake/CI pass the fetched reloco here).
reloco_inc=${RELOCO_INCLUDE:-$(dirname "$(dirname "$(dirname "$here")")")/reloco/include}
kobj_dir=$structo_inc/structo/kobj
cxx=${CXX:-c++}
# structo's <sys/kobj.h> replacement comes first; runtime/ only adds <sys/param.h> and <sys/bus.h>.
cflags="-std=gnu11 -Wall -Werror -I$kobj_dir/compat -I$here/runtime"

# The kobj implementation (C++ over reloco allocators), compiled once and linked into every C program.
mkdir -p "$out"
$cxx -std=c++17 -Wall -Wextra -Werror -I"$kobj_dir" -I"$structo_inc" -I"$reloco_inc" -c "$kobj_dir/kobj_c.cpp" -o "$out/kobj_c.o"

# kifc <dir-name> <kif-file>: generate the FreeBSD C for a .kif file into $out/<dir-name>/gen.
generate() {
    "$python" -m kiflang.kifc --freebsd "$out/$1/gen" "$2"
}

# build <dir-name> <program> <source>...: compile sources (and the generated .c files) into $out/<dir-name>/<program>.
build() {
    name=$1; prog=$2; shift 2
    objs=
    extra=
    for c in "$@" "$out/$name"/gen/*.c; do
        case "$c" in -I*) extra="$extra $c"; continue ;; esac
        o=$out/$name/$(basename "$c" .c).o
        $cc $cflags $extra -I"$out/$name/gen" -c "$c" -o "$o"
        objs="$objs $o"
    done
    # shellcheck disable=SC2086
    $cxx $objs "$out/kobj_c.o" -o "$out/$name/$prog"
}

echo "== classes: C driver implementing mmio_if.kif"
generate classes "$here/classes/mmio_if.kif"
build classes demo "$here"/classes/main.c "$here"/classes/sim_uart.c "$here"/classes/sim_rom.c "$here"/classes/mmio_support.c
"$out/classes/demo"

echo "== porting/legacy: hand-written ops table"
mkdir -p "$out/legacy/gen"
$cc $cflags -I"$here/porting/legacy" "$here/porting/main.c" "$here/porting/legacy/drivers.c" -o "$out/legacy/demo"
"$out/legacy/demo" | tee "$out/legacy/output.txt"

echo "== porting/ported: same call sites, kif interface"
generate ported "$here/porting/ported/led_if.kif"
build ported demo -I"$here/porting/ported" "$here/porting/main.c" "$here/porting/ported/drivers.c"
"$out/ported/demo" | tee "$out/ported/output.txt"

if cmp -s "$out/legacy/output.txt" "$out/ported/output.txt"; then
    echo "== legacy and ported output are identical"
else
    echo "== OUTPUT DIFFERS" >&2
    diff "$out/legacy/output.txt" "$out/ported/output.txt" >&2
    exit 1
fi

# C++ examples: kobj runtime from structo's include/ (plus reloco), interfaces generated with --cpp.
cxxflags="-std=c++17 -Wall -Wextra -Werror -I$structo_inc -I$reloco_inc"
mkdir -p "$out/cpp"
"$python" -m kiflang.kifc --cpp "$out/cpp/gen" "$here/cpp/sensor_if.kif" "$here/cpp/mmio_if.kif" "$here/cpp/dma_if.kif" "$here/cpp/status_if.kif"
for prog in sensors bus dma status; do
    echo "== cpp/$prog.cpp"
    $cxx $cxxflags -I"$out/cpp/gen" "$here/cpp/$prog.cpp" -o "$out/cpp/$prog"
    "$out/cpp/$prog"
done

echo "== cpp/c_interop.cpp (C++ class called from C, C class called from C++)"
"$python" -m kiflang.kifc --cpp "$out/cpp/ic" --freebsd "$out/cpp/ic" "$here/cpp/counter_if.kif"
# The runtime's KOBJMETHOD casts function pointers, as FreeBSD's does.
$cc $cflags -Wno-cast-function-type -I"$out/cpp/ic" -c "$out/cpp/ic/counter_if.c" -o "$out/cpp/ic/counter_if.o"
$cxx $cxxflags -Wno-cast-function-type -I"$out/cpp/ic" -I"$kobj_dir/compat" -I"$here/runtime" "$here/cpp/c_interop.cpp" \
    "$out/cpp/ic/counter_if.o" "$out/kobj_c.o" -o "$out/cpp/c_interop"
"$out/cpp/c_interop"

echo "== cpp/allocators.cpp (reloco allocator_ref and C callbacks)"
$cxx $cxxflags -Wno-cast-function-type -I"$kobj_dir/compat" -I"$here/runtime" "$here/cpp/allocators.cpp" "$out/kobj_c.o" -o "$out/cpp/allocators"
"$out/cpp/allocators"
