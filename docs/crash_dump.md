<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# Crash dumps

A kernel that is about to restart writes its registers, stacks and last log messages into memory that a reset does not
clear. The next boot finds them. [`debug/crash_dump.hpp`](../include/structo/debug/crash_dump.hpp) needs C++17, no
allocation and no locks, so the writing half runs in a panic handler.

## Writing

```cpp
structo::debug::crash_writer dump(region);              // reserved memory, over the dump that may be there
dump.reason("bad memory access");
dump.cpu<structo::debug::gdb_arm64>(0, frame);          // the CPU that crashed first; then the others
dump.stack(frame.sp, 4096, read);
dump.memory(address_of_globals, globals);
structo::debug::save_log(dump, log_sink, 16 * 1024);    // debug/crash_log.hpp, C++20
dump.finish();
```

- Frames are those of [`debug/cpu_frame.hpp`](../include/structo/debug/cpu_frame.hpp), as for the
  [GDB stub](gdb_stub.md).
- `read` copies memory and returns false for addresses that do not exist instead of crashing again; the note then ends
  there.
- What does not fit is left out, so write what matters most first. Logs keep their end.
- **The region** must be out of reach of the linker script, the allocator and the boot loader, and of the memory test
  of the firmware. DRAM keeps its contents over a warm reset only if the controller is not set up anew without
  self-refresh; try it on the board.
- Clean the data cache over the region before the reset if the CPU comes up with caches off or invalidated.

## Reading

```cpp
if (const auto dump = structo::debug::crash_dump::find(region)) {
  structo::debug::print_crash_dump(*dump, print, symbol);
  save_to_disk(dump->bytes());
}
structo::debug::clear_crash_dump(region);
```

The report has the reason, every CPU's registers and calls, and the log. Calls are found by frame pointers, so compile
with `-fno-omit-frame-pointer`. For Thumb code only Clang's frame pointers can be followed. `symbol` prints a name for an address, from a [`debug_symtab_view`](debug_symtab.md) for
instance.

Every note has a CRC-32. A second crash while the dump is written, or bits lost in the reset, cost what comes after
them; `complete()` says whether that happened.

## GDB

```
./scripts/crash_dump.py dump.bin                        # the report again, without symbols
./scripts/crash_dump.py dump.bin --core kernel.core
gdb-multiarch -ex 'set osabi GNU/Linux' kernel.elf kernel.core
```

The input may be any file with a dump in it, such as an image of the partition it was stored to. In GDB every CPU is a
thread, and what the dump has of the memory can be looked at: `backtrace`, `info locals`, `print`. The core file has
the format of Linux, hence the `osabi`.

A dump has whatever was in the memory it copied, keys and passwords included. Treat it like that.

## Format

`SCRASH01`, then notes, all numbers little-endian: kind, length and CRC-32 (of kind, length and data), 4 bytes each; the
data; zeros up to a multiple of 4.

| Kind | Data |
|---|---|
| 1 | Reason: text |
| 2 | CPU: its number and architecture (1 AArch64, 2 RV64, 3 RV32, 4 x86-64, 5 i386, 6 32-bit Arm), 4 bytes each; registers in GDB's order, 8 bytes each |
| 3 | Memory: address, 8 bytes; contents |
| 4 | Log: text |
| 5 | Build ID |
| 6 | Nothing: the dump is complete |

`examples/baremetal_qemu_virt_gdb` has a kernel that crashes, resets and finds its dump, on AArch64, 32-bit Arm, RV64,
RV32, x86-64 and i386.
