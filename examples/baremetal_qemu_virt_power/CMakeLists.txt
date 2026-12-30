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

get_filename_component(projects_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)
set(STRUCTO_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../include" CACHE PATH "structo's include/ directory")
set(RELOCO_INCLUDE_DIR "${projects_dir}/reloco/include" CACHE PATH "jplcz_reloco's include/ directory")
foreach(dir STRUCTO_INCLUDE_DIR RELOCO_INCLUDE_DIR)
    if(NOT EXISTS "${${dir}}")
        message(FATAL_ERROR "${dir} (${${dir}}) does not exist: pass -D${dir}=/path/to/include")
    endif()
endforeach()

if(CMAKE_SYSTEM_PROCESSOR STREQUAL "aarch64")
    set(common "${CMAKE_CURRENT_SOURCE_DIR}/../baremetal_qemu_virt_gic")
    set(start "${common}/start_aarch64.S" entry_arm.S)
    set(arch_flags -mgeneral-regs-only -mstrict-align -mno-outline-atomics)
elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "arm")
    set(common "${CMAKE_CURRENT_SOURCE_DIR}/../baremetal_qemu_virt_gic")
    set(start "${common}/start_arm.S" entry_arm.S)
    # The C library's headers and libgcc are for the hard-float ABI, which makes no difference to what is used of them.
    set(arch_flags -marm -march=armv7ve -mfloat-abi=soft -D__ARM_PCS_VFP -Wno-psabi -Wl,--no-warn-mismatch -mno-unaligned-access)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(i386|x86_64)$")
    set(common "${CMAKE_CURRENT_SOURCE_DIR}/../baremetal_qemu_x86")
    set(start "${common}/start.S")
    set(arch_flags -mgeneral-regs-only -mno-red-zone -fcf-protection=none -no-pie)
    if(CMAKE_SYSTEM_PROCESSOR STREQUAL "i386")
        set(arch_flags -march=i686 -mgeneral-regs-only -fcf-protection=none -no-pie)
    endif()
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^riscv(32|64)$")
    set(common "${CMAKE_CURRENT_SOURCE_DIR}/../baremetal_qemu_virt_riscv_irq")
    set(start start_riscv.S) # in S-mode, after OpenSBI
    set(linker_script "${CMAKE_CURRENT_SOURCE_DIR}/linker_riscv.ld")
    if(CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv64")
        set(arch_flags -march=rv64imac_zicsr_zifencei -mabi=lp64 -mcmodel=medany)
    else()
        set(arch_flags -march=rv32imac_zicsr_zifencei -mabi=ilp32 -mcmodel=medany)
    endif()
else()
    message(FATAL_ERROR "Configure with one of the toolchain files of the neighbouring examples")
endif()
if(NOT linker_script)
    set(linker_script "${common}/linker.ld")
endif()

set(libc_dir "${CMAKE_CURRENT_SOURCE_DIR}/../baremetal_x86/thirdparty/freebsd_libc")
add_executable(power_test
    ${start}
    main.cpp
    ${common}/runtime.cpp
    ${libc_dir}/memcmp.c
    ${libc_dir}/memcpy.c
    ${libc_dir}/memmove.c
    ${libc_dir}/memset.c
    ${libc_dir}/strlen.c
)
set_target_properties(power_test PROPERTIES SUFFIX ".elf" LINK_DEPENDS "${linker_script}")
target_include_directories(power_test PRIVATE "${common}" "${STRUCTO_INCLUDE_DIR}" "${RELOCO_INCLUDE_DIR}")
if(EXISTS "${common}/compat")
    target_include_directories(power_test SYSTEM PRIVATE "${common}/compat")
endif()
target_compile_definitions(power_test PRIVATE RELOCO_KERNEL=1)
target_compile_options(power_test PRIVATE
    ${arch_flags}
    -O2
    -g
    -fno-pic
    -fno-stack-protector
    -ffunction-sections
    $<$<COMPILE_LANGUAGE:CXX>:-std=c++17>
    $<$<COMPILE_LANGUAGE:CXX>:-include${common}/runtime.hpp>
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
target_link_options(power_test PRIVATE ${arch_flags} -nostdlib -static -Wl,--gc-sections -Wl,--no-relax
    -Wl,-T,${linker_script})
if(NOT CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv32") # there is none; its runtime.cpp divides
    target_link_libraries(power_test PRIVATE gcc) # 64-bit divisions
endif()
