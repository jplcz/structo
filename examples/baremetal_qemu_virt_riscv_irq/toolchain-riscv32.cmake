# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
#
# Cross-compiling the RISC-V interrupt controller test kernel for RV32 with the riscv64-linux-gnu toolchain (GCC
# targets RV32 too with -march=rv32*; e.g. Debian/Ubuntu's g++-riscv64-linux-gnu). The kernel links -nostdlib with its
# own linker script, so CMake's own link check is skipped.

set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR riscv32)

set(CMAKE_C_COMPILER riscv64-linux-gnu-gcc)
set(CMAKE_CXX_COMPILER riscv64-linux-gnu-g++)
set(CMAKE_ASM_COMPILER riscv64-linux-gnu-gcc)

set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
