<!--
SPDX-FileCopyrightText: 2027 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# `baremetal_qemu_unit_tests`

Unit tests in a kernel, with [the test framework of reloco](https://github.com/jplcz/reloco/blob/master/docs/testing.md):
AArch64, 32-bit Arm, RV64, RV32, x86-64 and i386, each on QEMU.

```
./run.sh                                # builds all, and boots them on QEMU at the same time
./run.sh build '-DONLY=bitmap.*'        # only some of the tests
./run.sh build -DSEED=7                 # other inputs for the random tests
```

It exits with 0 if all is well, and prints what each machine said:

```
aarch64:
  reloco-test: 9 passed, 0 failed, 0 skipped
```

## What is tested

- `test_cpu.cpp`: what a program cannot test. `irq_guard` and `irq_spin_lock` really mask the interrupts and bring them
  back. Integers are read at any address, though some CPUs refuse that. Bits are found and counted with the
  instructions of the CPU, or what stands in for them.
- `test_memory.cpp`: `fixed_bitmap` and `buddy_allocator` in a random order of calls, beside a simple model. A `vector`
  for which each allocation fails once.
- `failing.cpp`: three kernels that fail on purpose, by a check, an assertion and an instruction that the CPU refuses.
  The script fails if one of them does not, or does not say in which test it was.

## Tests in your own kernel

Write a test as for a computer:

```cpp
#include <reloco/test.hpp>

RELOCO_TEST(ring, is_empty_first) {
  my_ring ring;
  RELOCO_CHECK_EQ(ring.size(), 0u);
}
```

One source file of the kernel includes [`unit_tests.hpp`](../baremetal_qemu_common/unit_tests.hpp), which has the entry,
a heap of 512 KiB and the output. With the startup files and toolchains of these examples that is all:

```cmake
include(../baremetal_qemu_common/test_kernel.cmake)
add_qemu_test_kernel(my_tests main.cpp test_ring.cpp)
```

On another board copy that header and change what it takes from `platform.hpp` and `runtime.hpp`. It needs:

- a function that prints,
- a way to end with a status, or the last line of the output: `reloco-test: 9 passed, 0 failed, 0 skipped`,
- the constructors of static objects, which put the tests into the list and have to run first,
- a handler for failed assertions (`RELOCO_KERNEL_PANIC`) and for exceptions, which calls
  `reloco::test::write_running_test` and ends the run.

The tests run one after the other on one CPU, with interrupts forbidden unless a test allows them.
