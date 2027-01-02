# SPDX-FileCopyrightText: 2027 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause
#
# A standalone CMake project that builds kernels with unit tests, with the startup files and toolchains of its
# neighbours:
#
#   cmake -S . -B build/aarch64 -DCMAKE_TOOLCHAIN_FILE=../baremetal_qemu_virt_gic/toolchain-aarch64.cmake
#   cmake --build build/aarch64
#   ./run.sh                 # builds them for every architecture and boots each on QEMU
#
# See README.md.

cmake_minimum_required(VERSION 3.20)
project(structo_baremetal_qemu_unit_tests LANGUAGES C CXX ASM)
set(ONLY "" CACHE STRING "Run only the tests that fit these patterns, such as bitmap.*,buddy_allocator.*")
set(SEED 0 CACHE STRING "Another number gives the random tests other inputs")

include(../baremetal_qemu_common/test_kernel.cmake)
add_qemu_test_kernel(unit_tests main.cpp test_cpu.cpp test_memory.cpp)
target_compile_definitions(unit_tests PRIVATE "UNIT_TESTS_ONLY=\"${ONLY}\"" "UNIT_TESTS_SEED=${SEED}")

# These fail on purpose.
foreach(way IN ITEMS 1 2 3)
    add_qemu_test_kernel(failing_${way} failing.cpp)
    target_compile_definitions(failing_${way} PRIVATE "FAILS=${way}")
endforeach()
