#!/bin/sh
# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause
#
# Builds the driver test kernel and boots it on QEMU's virt board with the devices its tests drive. Exits with QEMU's
# status: the number of failed checks, or 124 if the kernel hangs.
#
#   ./run.sh [build-directory]        (default: ./build)

set -eu
here=$(cd "$(dirname "$0")" && pwd)
build=${1:-"$here/build"}

cmake -S "$here" -B "$build" -DCMAKE_TOOLCHAIN_FILE="$here/../baremetal_qemu_virt_gic/toolchain-aarch64.cmake" >/dev/null
cmake --build "$build" >"$build/build.log" 2>&1 || { cat "$build/build.log"; exit 1; }

set -- -M virt,gic-version=3 -cpu cortex-a53 -m 128 -display none -serial stdio -monitor "pipe:$build/monitor" -no-reboot \
    -semihosting-config enable=on,target=native -kernel "$build/drivers_test.elf"
# PCI: a device with an MSI and a DMA engine, behind a root port.
set -- "$@" -device pcie-root-port,id=rp0,chassis=1 -device edu,bus=rp0,dma_mask=0xffffffffff
# Network: QEMU's user-mode network behind virtio-net. Port 7 of 10.0.2.100 is `cat` on this machine, and a free port
# here is port 80 of the kernel.
port=$(python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
set -- "$@" -netdev "user,id=net0,restrict=on,guestfwd=tcp:10.0.2.100:7-cmd:cat,hostfwd=tcp:127.0.0.1:$port-:80" -device pcie-root-port,id=rp1,chassis=2 \
    -device virtio-net-pci,bus=rp1,netdev=net0,mac=52:54:00:12:34:99,romfile=
# NVMe: a 4 MiB disk that starts with "nvme".
truncate -s 0 "$build/nvme.img" && truncate -s 4M "$build/nvme.img"
printf nvme | dd of="$build/nvme.img" conv=notrunc status=none
set -- "$@" -drive if=none,id=disk0,format=raw,file="$build/nvme.img" -device pcie-root-port,id=rp2,chassis=3 \
    -device nvme,bus=rp2,drive=disk0,serial=structo
# SATA: a 4 MiB disk that starts with "sata", a 1 MiB CD with "cd" in its block 16, and nothing on the other ports.
truncate -s 0 "$build/sata.img" && truncate -s 4M "$build/sata.img"
printf sata | dd of="$build/sata.img" conv=notrunc status=none
truncate -s 0 "$build/cd.img" && truncate -s 1M "$build/cd.img"
printf cd | dd of="$build/cd.img" bs=2048 seek=16 conv=notrunc status=none
set -- "$@" -device ahci,id=sata -drive if=none,id=disk1,format=raw,file="$build/sata.img" \
    -device ide-hd,bus=sata.0,drive=disk1,serial=sata1 \
    -drive if=none,id=cd0,format=raw,media=cdrom,readonly=on,file="$build/cd.img" -device ide-cd,bus=sata.1,drive=cd0
# USB: the same tree on an xHCI and on an OHCI: a hub on the hub on a root port, and a disk on that.
usb_disk() { # controller, image
    truncate -s 0 "$build/$2.img" && truncate -s 1M "$build/$2.img"
    printf usb | dd of="$build/$2.img" conv=notrunc status=none
    set -- "$1" "$2" "-device usb-hub,bus=$1.0,port=1 -device usb-hub,bus=$1.0,port=1.2"
    echo "$3 -drive if=none,id=$2,format=raw,file=$build/$2.img -device usb-storage,bus=$1.0,port=1.2.3,drive=$2"
}
# shellcheck disable=SC2046  # the options are words
set -- "$@" -device pcie-root-port,id=rp3,chassis=4 -device qemu-xhci,id=xhci,bus=rp3 $(usb_disk xhci usb0) \
    -device usb-kbd,bus=xhci.0,port=2 -device usb-mouse,bus=xhci.0,port=3 \
    -device pci-ohci,id=ohci $(usb_disk ohci usb1)

# Somebody at the keyboard and the mouse, for as long as the kernel runs.
rm -f "$build/monitor.in" "$build/monitor.out" && mkfifo "$build/monitor.in" "$build/monitor.out"
cat "$build/monitor.out" >/dev/null &
output=$!
while sleep 0.2; do printf 'sendkey a\nmouse_move 7 -3\n'; done >"$build/monitor.in" &
input=$!
# And somebody with a browser: two requests on one connection, and a third once both are answered.
while ! { curl -sf --fail-early -m 1 "http://127.0.0.1:$port/one" "http://127.0.0.1:$port/two" >"$build/http.out" &&
    curl -sf -m 1 "http://127.0.0.1:$port/done" >/dev/null; } 2>/dev/null; do
    sleep 0.1
done &
browser=$!
status=0
timeout 60 qemu-system-aarch64 "$@" || status=$?
kill "$input" "$output" "$browser" 2>/dev/null || :
if [ "$status" = 0 ] && [ "$(grep -c 'hello from the guest' "$build/http.out")" != 2 ]; then
    echo "the host did not get the kernel's HTTP answers"
    status=1
fi
exit "$status"
