<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# Profiling and code coverage of a kernel

Both work without an operating system, and allocate nothing.

## Where the time goes

[`debug/profiler.hpp`](../include/structo/debug/profiler.hpp): a timer interrupt looks at what it interrupted, and counts the calls that led there.

```cpp
using profiler = structo::debug::profiler<structo::debug::gdb_arm64, 24>;   // up to 24 calls deep
static reloco::array<profiler::cpu, 4> cpus;                               // one for each CPU
static reloco::array<profiler::stack, 4 * 1024> stacks;                    // different stacks, for all of them
static profiler prof(cpus, stacks);

void timer_interrupt(const structo::debug::arm64_frame &frame) {           // on every CPU
  prof.sample(this_cpu(), frame, read_that_survives_faults);
}

prof.start();
run_benchmark();
prof.stop();
structo::debug::write_folded(prof, serial_print);
```

It prints a line such as `0x40080120;0x40081f04;0x400a0310 118` for each stack. On the host:

```
./scripts/profile_symbols.py kernel.elf serial.log > kernel.folded     # names, those of inlined functions too
flamegraph.pl kernel.folded > kernel.svg                                # or load it into speedscope
./scripts/profile_symbols.py kernel.elf serial.log --top 20             # the functions that took most time
```

A kernel that has its own symbols, in a [`debug_symtab_view`](debug_symtab.md) for example, can print names itself: `write_folded(prof, print, symbol)`.

- Frames are those of [`debug/cpu_frame.hpp`](../include/structo/debug/cpu_frame.hpp), for Arm, RISC-V and x86, 32 and 64 bits, as for the [GDB stub](gdb_stub.md).
- **Compile with `-fno-omit-frame-pointer`**, for x86 and arm64 also with `-mno-omit-leaf-frame-pointer`. Otherwise callers are missing. For Thumb code only Clang's frame pointers can be followed.
- `read` returns false for addresses that do not exist. The registers of interrupted code may be anything, so it must not fault.
- Take a rate that does not fit other timers: 997 Hz, not 1000.
- Code with interrupts masked is only seen once they are on again, at that place. An interrupt that is not masked then sees it: an NMI, an FIQ, the overflow of a performance counter.
- A stack of 24 calls takes 200 bytes of `stacks`. When there is no room for a new one, `dropped()` counts.

## Which lines were run

With **Clang**, [`debug/coverage.hpp`](../include/structo/debug/coverage.hpp):

```cpp
STRUCTO_COVERAGE_RUNTIME                               // in one source file

// after the tests
auto ok = structo::debug::write_coverage(structo::debug::coverage_sections::of_image(), sink);
```

```
clang++ -fprofile-instr-generate -fcoverage-mapping ...
llvm-profdata merge -o kernel.profdata raw
llvm-cov show kernel.elf -instr-profile=kernel.profdata
```

With **GCC** 13 and later, [`debug/coverage_gcov.hpp`](../include/structo/debug/coverage_gcov.hpp):

```cpp
auto ok = structo::debug::write_gcov(structo::debug::gcov_objects(), work, sink);
```

```
g++ -fprofile-arcs -ftest-coverage -fprofile-info-section ... -lgcov
gcov-tool merge-stream raw                             # writes the .gcda files
gcov kernel.o                                          # or lcov, gcovr
```

- `sink` sends the bytes to the host: over a serial port, semihosting, a virtio console, or into memory that the emulator saves. They are binary.
- Use the tools of the same version as the compiler.
- The headers say what the linker script needs.
- If several CPUs run the kernel, add `-fprofile-update=atomic`.
- Compile without optimization, or with `-Og`: GCC does not count what a function does where it was inlined.
- `reset_coverage` starts anew, for the coverage of one test alone (Clang only).
- Do not compile code for coverage that runs before the data section is there.
