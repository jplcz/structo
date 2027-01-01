<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# Fuzzing

A kernel reads much that somebody else wrote: disks, boot images, tables of the firmware, packets, what a USB device
says about itself, and what comes over a serial line. `fuzz/` holds [libFuzzer](https://llvm.org/docs/LibFuzzer.html)
harnesses that give damaged versions of it to structo, under AddressSanitizer and UndefinedBehaviorSanitizer.

| Harness | Covers | Checks beyond "no crash" |
|---|---|---|
| `fuzz_acpi` | The ACPI tables: MADT, topology, timers, console, IOMMUs | Lists end, and stay within their table |
| `fuzz_boot_images` | ELF, Linux, U-Boot, UEFI, FIP and Multiboot2 images, compressed payloads | Segments and payloads have the size they say; loading and relocating end |
| `fuzz_consoles` | The VT100 terminal, the boot prompt's command lines and expressions | The cursor stays on the screen |
| `fuzz_device_tree` | Flattened device trees, their index, memory regions and the initrd | A tree is balanced; parents come before their children |
| `fuzz_disks` | Partition tables, md RAID and verity headers | Partitions are within their disk |
| `fuzz_filesystems` | FAT, ext4, ISO 9660, SquashFS, EROFS and cpio | Reading the same place twice gives the same bytes |
| `fuzz_gdb_stub` | The GDB stub on six architectures, with whole packets or a raw line | The machine goes on only when it is told to |
| `fuzz_packets` | Ethernet, ARP, IPv4 and IPv6, UDP, TCP, DHCP, TFTP, PPP | Parts of a packet lie within it |
| `fuzz_records` | Crash dumps, symbol tables, TPM event logs and answers | Lists end |
| `fuzz_edid` | EDIDs of monitors with any contents | A mode that is found has a size, a clock and pauses, and is the same once written and read again |
| `fuzz_display_port` | A DisplayPort monitor that gives any replies | Each transfer ends, and a link that was trained is one that both sides can do |
| `fuzz_rpmb_files` | The files of an RPMB, in a volume with changed blocks | After each change, the files are those of a simple model, also once mounted again |
| `fuzz_usb` | Descriptors, HID reports, serial, Ethernet and mass storage, from a device that says anything | Descriptors lie within what was sent |

The comment at the top of each file says how its input is laid out.

## Running

```sh
CXX=clang++ scripts/run-fuzzers.sh                               # every harness, 60 s each, in parallel
CXX=clang++ scripts/run-fuzzers.sh build-fuzz 600 fuzz_packets   # one harness for 10 minutes
```

The script builds with `JPLCZ_STRUCTO_BUILD_FUZZERS=ON` in `build-fuzz/`, starts from a copy of the seeds in
`fuzz/corpus/<harness>/`, and lists the files that made a harness fail. CI (`.github/workflows/fuzz.yml`) does the same
for 60 s if the code has changed, and for 10 minutes every week; a failed run keeps the files as `fuzz-findings`. Add
such a file to the corpus with its fix.

The corpus also runs under CTest (`Fuzz.<harness>.corpus`). With `JPLCZ_STRUCTO_FUZZ_ENGINE=standalone` any compiler
builds the harnesses, with a main that replays files and, with `--mutations N`, N changed copies of each, always the
same ones; `JPLCZ_STRUCTO_FUZZ_MUTATIONS` sets N for CTest.
