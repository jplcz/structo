# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
#
# A standalone CMake project, like examples/baremetal_qemu_virt_gic: a freestanding test kernel for QEMU's virt board
# that exercises the RISC-V interrupt controller drivers (include/structo/arch/riscv/plic.hpp, aplic.hpp, imsic.hpp)
# at machine and supervisor level, on RV64 or RV32 depending on the toolchain file:
#
#   cmake -S . -B build/riscv64 -DCMAKE_TOOLCHAIN_FILE=toolchain-riscv64.cmake && cmake --build build/riscv64
#   cmake -S . -B build/riscv32 -DCMAKE_TOOLCHAIN_FILE=toolchain-riscv32.cmake && cmake --build build/riscv32
#   ./run_matrix.sh          # builds both and boots each with aia=none, aia=aplic and aia=aplic-imsic
#
# See README.md.

cmake_minimum_required(VERSION 3.20)
project(structo_baremetal_qemu_virt_riscv_irq LANGUAGES C CXX ASM)

get_filename_component(projects_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)
set(STRUCTO_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../include" CACHE PATH "structo's include/ directory")
set(RELOCO_INCLUDE_DIR "${projects_dir}/reloco/include" CACHE PATH "jplcz_reloco's include/ directory")
foreach(dir STRUCTO_INCLUDE_DIR RELOCO_INCLUDE_DIR)
    if(NOT EXISTS "${${dir}}")
        message(FATAL_ERROR "${dir} (${${dir}}) does not exist: pass -D${dir}=/path/to/include")
    endif()
endforeach()

# Soft-float ABIs: the traps save only the integer registers. The kernel sits at 0x8000'0000 (medany).
if(CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv64")
    set(arch_name "RV64")
    set(arch_flags -march=rv64imac_zicsr_zifencei -mabi=lp64 -mcmodel=medany)
elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv32")
    # No 64-bit division anywhere: libgcc's helpers are not linked.
    set(arch_name "RV32")
    set(arch_flags -march=rv32imac_zicsr_zifencei -mabi=ilp32 -mcmodel=medany)
else()
    message(FATAL_ERROR "Configure with toolchain-riscv64.cmake or toolchain-riscv32.cmake")
endif()

set(libc_dir "${CMAKE_CURRENT_SOURCE_DIR}/../baremetal_x86/thirdparty/freebsd_libc")
add_executable(riscv_irq_test
    start.S
    main.cpp
    runtime.cpp
    ${libc_dir}/memcmp.c
    ${libc_dir}/memcpy.c
    ${libc_dir}/memmove.c
    ${libc_dir}/memset.c
    ${libc_dir}/strlen.c
)
set_target_properties(riscv_irq_test PROPERTIES SUFFIX ".elf" LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/linker.ld")
target_include_directories(riscv_irq_test PRIVATE "${STRUCTO_INCLUDE_DIR}" "${RELOCO_INCLUDE_DIR}")
target_include_directories(riscv_irq_test SYSTEM PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/compat")
target_compile_definitions(riscv_irq_test PRIVATE RELOCO_KERNEL=1 "STRUCTO_TEST_ARCH=\"${arch_name}\"")
target_compile_options(riscv_irq_test PRIVATE
    ${arch_flags}
    -O2
    -g
    -fno-pic
    -fno-stack-protector
    -ffunction-sections
    $<$<COMPILE_LANGUAGE:CXX>:-std=c++17>
    $<$<COMPILE_LANGUAGE:CXX>:-include${CMAKE_CURRENT_SOURCE_DIR}/runtime.hpp>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-threadsafe-statics>
    $<$<COMPILE_LANGUAGE:CXX>:-Wall>
    $<$<COMPILE_LANGUAGE:CXX>:-Wextra>
    # The vendored FreeBSD routines: built as they are, and not recognized as calls to themselves.
    $<$<COMPILE_LANGUAGE:C>:-std=gnu11>
    $<$<COMPILE_LANGUAGE:C>:-fno-builtin>
    $<$<COMPILE_LANGUAGE:C>:-w>
)
target_link_options(riscv_irq_test PRIVATE ${arch_flags} -nostdlib -static -Wl,--gc-sections -Wl,--no-relax
    -Wl,-T,${CMAKE_CURRENT_SOURCE_DIR}/linker.ld)
