# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause
#
# A standalone CMake project that builds the power management test kernel with the startup files and toolchains of its
# neighbours:
#
#   cmake -S . -B build/aarch64 -DCMAKE_TOOLCHAIN_FILE=../baremetal_qemu_virt_gic/toolchain-aarch64.cmake
#   cmake --build build/aarch64
#   ./run.sh                 # builds it for every architecture and boots each on QEMU
#
# See README.md.

cmake_minimum_required(VERSION 3.20)
project(structo_baremetal_qemu_virt_power LANGUAGES C CXX ASM)

include(../baremetal_qemu_common/test_kernel.cmake)
add_qemu_test_kernel(power_test main.cpp)
