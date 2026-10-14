#!/bin/sh
# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
#
# Convert a .kif or a FreeBSD .m file to every supported output format.
#
#   ./run.sh kif/mmio_if.kif            .kif -> out/mmio/{cpp,freebsd}
#   ./run.sh m/led_if.m                 .m -> .kif -> out/led/{led_if.kif,cpp,freebsd}
#   ./run.sh -o /tmp/gen FILE...        choose the output root (default: ./out next to this script)
#   ./run.sh                            run every example in kif/ and m/
#
# Needs only python3. Set PYTHON to use another interpreter.

set -eu

here=$(cd "$(dirname "$0")" && pwd)
kif_root=$(dirname "$here")
python=${PYTHON:-python3}
out_root=$here/out

if [ "${1:-}" = "-o" ]; then
    out_root=$2
    shift 2
fi
if [ "$#" -eq 0 ]; then
    set -- "$here"/kif/*.kif "$here"/m/*.m
fi

export PYTHONPATH="$kif_root${PYTHONPATH:+:$PYTHONPATH}"

for src in "$@"; do
    base=$(basename "$src")
    stem=${base%.*}
    stem=${stem%_if}
    dest=$out_root/$stem
    mkdir -p "$dest"
    case "$base" in
        *.m)
            echo "== $src: .m -> .kif"
            "$python" -m kiflang.mimport -o "$dest/${stem}_if.kif" "$src"
            kif=$dest/${stem}_if.kif
            ;;
        *.kif)
            kif=$src
            ;;
        *)
            echo "skipping $src: expected a .kif or .m file" >&2
            continue
            ;;
    esac
    echo "== $kif: -> C++ and FreeBSD C"
    "$python" -m kiflang.kifc --cpp "$dest/cpp" --freebsd "$dest/freebsd" "$kif"
    (cd "$dest" && find . -type f | sort | sed "s|^\./|   $dest/|")
done
