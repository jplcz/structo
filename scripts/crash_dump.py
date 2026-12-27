#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause
"""Reads crash dumps written by `structo::debug::crash_writer` (`include/structo/debug/crash_dump.hpp`): prints one,
and makes an ELF core file of it that GDB opens together with the kernel.

The input is what `crash_dump::bytes()` was, or anything that has it somewhere inside, such as an image of the memory
or of the flash partition it was stored to.

Example:
    ./scripts/crash_dump.py dump.bin
    ./scripts/crash_dump.py dump.bin --core kernel.core
    gdb-multiarch kernel.elf kernel.core      # for a kernel that is no Linux program: -ex 'set osabi GNU/Linux'
"""

from __future__ import annotations

import argparse
import struct
import sys
import zlib
from dataclasses import dataclass, field
from pathlib import Path

MAGIC = b"SCRASH01"
REASON, CPU, MEMORY, LOG, BUILD, DONE = range(1, 7)

ARM64 = [f"x{n}" for n in range(31)] + ["sp", "pc", "pstate"]
ARM = [f"r{n}" for n in range(13)] + ["sp", "lr", "pc", "cpsr"]
RISCV = (
    "zero ra sp gp tp t0 t1 t2 s0 s1 a0 a1 a2 a3 a4 a5 a6 a7 s2 s3 s4 s5 s6 s7 s8 s9 s10 s11 t3 t4 t5 t6 pc".split()
)
X86_64 = "rax rbx rcx rdx rsi rdi rbp rsp r8 r9 r10 r11 r12 r13 r14 r15 rip eflags cs ss ds es fs gs".split()
I386 = "eax ecx edx ebx esp ebp esi edi eip eflags cs ss ds es fs gs".split()


@dataclass
class Arch:
    name: str
    machine: int  # EM_*
    word: int  # bytes
    registers: list[str]
    status_size: int  # of Linux's struct elf_prstatus: what GDB reads a core file's registers from
    status_registers: list[str]  # in it; a name that is no register is 0


ARCHES = {
    1: Arch("arm64", 183, 8, ARM64, 392, ARM64),
    2: Arch("riscv64", 243, 8, RISCV, 376, ["pc"] + RISCV[1:32]),
    3: Arch("riscv32", 243, 4, RISCV, 204, ["pc"] + RISCV[1:32]),
    4: Arch(
        "x86_64", 62, 8, X86_64, 336,
        "r15 r14 r13 r12 rbp rbx r11 r10 r9 r8 rax rcx rdx rsi rdi - rip cs eflags rsp ss - - ds es fs gs".split(),
    ),
    5: Arch("i386", 3, 4, I386, 144, "ebx ecx edx esi edi ebp eax ds es fs gs - eip cs eflags esp ss".split()),
    6: Arch("arm", 40, 4, ARM, 148, ARM),
}


@dataclass
class Cpu:
    number: int
    arch: Arch
    registers: dict[str, int]


@dataclass
class Dump:
    reason: str = ""
    log: str = ""
    build: bytes = b""
    cpus: list[Cpu] = field(default_factory=list)
    memory: list[tuple[int, bytes]] = field(default_factory=list)
    complete: bool = False


def parse(image: bytes) -> Dump:
    """The first dump in `image`; ValueError if there is none."""
    start = image.find(MAGIC)
    while start >= 0:
        dump = Dump()
        at = start + len(MAGIC)
        notes = 0
        while at + 12 <= len(image) and not dump.complete:
            kind, size, crc = struct.unpack_from("<III", image, at)
            data = image[at + 12 : at + 12 + size]
            if kind == 0 or len(data) != size or zlib.crc32(data, zlib.crc32(image[at : at + 8])) != crc:
                break
            notes += 1
            at += 12 + (size + 3) // 4 * 4
            if kind == REASON:
                dump.reason = dump.reason or data.decode(errors="replace")
            elif kind == LOG:
                dump.log += data.decode(errors="replace")
            elif kind == BUILD:
                dump.build = dump.build or data
            elif kind == MEMORY and size >= 8:
                dump.memory.append((struct.unpack_from("<Q", data)[0], data[8:]))
            elif kind == CPU and size >= 8:
                number, which = struct.unpack_from("<II", data)
                arch = ARCHES.get(which)
                if arch and size >= 8 + 8 * len(arch.registers):
                    values = struct.unpack_from(f"<{len(arch.registers)}Q", data, 8)
                    dump.cpus.append(Cpu(number, arch, dict(zip(arch.registers, values))))
            elif kind == DONE:
                dump.complete = True
        if notes:
            return dump
        start = image.find(MAGIC, start + 1)
    raise ValueError("there is no crash dump in it")


def merge(memory: list[tuple[int, bytes]]) -> list[tuple[int, bytes]]:
    """Memory in the order of addresses, without overlaps: what was written first counts."""
    out: list[tuple[int, bytes]] = []
    for address, data in memory:
        pieces = [(address, data)]
        for have, bytes_ in out:
            rest = []
            for a, d in pieces:
                if a < have:
                    rest.append((a, d[: have - a]))
                end = have + len(bytes_)
                if a + len(d) > end:
                    rest.append((max(a, end), d[max(0, end - a) :]))
            pieces = [p for p in rest if p[1]]
        out += pieces
    return sorted(out)


def core(dump: Dump) -> bytes:
    """An ELF core file, as Linux on the same architecture would write it."""
    if not dump.cpus:
        raise ValueError("the dump has no registers: a core file would be of no use")
    arch = dump.cpus[0].arch
    wide = arch.word == 8
    notes = b""
    for cpu in dump.cpus:
        status = bytearray(arch.status_size)
        struct.pack_into("<H", status, 12, 11)  # stopped by SIGSEGV
        struct.pack_into("<I", status, 32 if wide else 24, cpu.number + 1)  # thread IDs start from 1
        values = [cpu.registers.get(name, 0) & ((1 << 8 * arch.word) - 1) for name in arch.status_registers]
        struct.pack_into(f"<{len(values)}{'Q' if wide else 'I'}", status, 112 if wide else 72, *values)
        notes += struct.pack("<III", 5, len(status), 1) + b"CORE\0\0\0\0" + status
        notes += b"\0" * (-len(notes) % 4)
    segments = [(4, 0, notes)] + [(1, address, data) for address, data in merge(dump.memory)]
    header, entry = (64, 56) if wide else (52, 32)
    offset = header + entry * len(segments)
    table = b""
    for kind, address, data in segments:
        memory_size = len(data) if kind == 1 else 0
        if wide:
            table += struct.pack("<IIQQQQQQ", kind, 6, offset, address, 0, len(data), memory_size, 1)
        else:
            table += struct.pack("<IIIIIIII", kind, offset, address, 0, len(data), memory_size, 6, 1)
        offset += len(data)
    ident = b"\x7fELF" + bytes([2 if wide else 1, 1, 1]) + b"\0" * 9
    return (
        struct.pack(f"<16sHHI{'QQQ' if wide else 'III'}IHHHHHH", ident, 4, arch.machine, 1, 0, header, 0, 0, header,
                    entry, len(segments), 0, 0, 0)
        + table
        + b"".join(data for _, _, data in segments)
    )


def show(dump: Dump) -> None:
    print("crash:", dump.reason or "(no reason given)")
    if dump.build:
        print("build:", dump.build.hex())
    for cpu in dump.cpus:
        print(f"CPU {cpu.number} ({cpu.arch.name}):")
        items = list(cpu.registers.items())
        for i in range(0, len(items), 4):
            print("".join(f"{name:>8} {value:0{2 * cpu.arch.word}x}" for name, value in items[i : i + 4]))
    for address, data in sorted(dump.memory):
        print(f"memory: {address:#x}, {len(data)} bytes")
    if dump.log:
        print("log:")
        print(dump.log, end="" if dump.log.endswith("\n") else "\n")
    if not dump.complete:
        print("(the dump is not complete)")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("dump", type=Path, help="the dump, or a file with a dump in it")
    parser.add_argument("--core", type=Path, metavar="FILE", help="write an ELF core file instead of printing")
    options = parser.parse_args()
    try:
        dump = parse(options.dump.read_bytes())
        if options.core:
            options.core.write_bytes(core(dump))
        else:
            show(dump)
    except (OSError, ValueError) as e:
        print(f"{parser.prog}: {options.dump}: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
