# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause
#
# A standalone CMake project that builds the boot loader and the programs it starts, with the startup files and
# toolchains of its neighbours:
#
#   cmake -S . -B build/aarch64 -DCMAKE_TOOLCHAIN_FILE=../baremetal_qemu_virt_gic/toolchain-aarch64.cmake
#   cmake --build build/aarch64
#   ./run.sh                 # builds every variant and the flash for it, and boots each on QEMU
#
# See README.md.

cmake_minimum_required(VERSION 3.20)
project(structo_baremetal_qemu_virt_ab_boot LANGUAGES C CXX ASM)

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
    set(start "${CMAKE_CURRENT_SOURCE_DIR}/../baremetal_qemu_virt_gdb/start_aarch64.S")
    set(program_base 0x42000000)
    set(standard c++20)
    set(arch_flags -mgeneral-regs-only -mstrict-align -mno-outline-atomics)
elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "arm")
    set(common "${CMAKE_CURRENT_SOURCE_DIR}/../baremetal_qemu_virt_gic")
    set(start "${CMAKE_CURRENT_SOURCE_DIR}/../baremetal_qemu_virt_gdb/start_arm.S")
    set(program_base 0x42000000)
    set(standard c++20)
    # No floating point, so that exceptions need not save its registers. The C library's headers and libgcc are for the
    # hard-float ABI, which makes no difference to what is used of them.
    set(arch_flags -marm -march=armv7ve -mfloat-abi=soft -D__ARM_PCS_VFP -Wno-psabi -Wl,--no-warn-mismatch -mno-unaligned-access)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(i386|x86_64)$")
    set(common "${CMAKE_CURRENT_SOURCE_DIR}/../baremetal_qemu_x86")
    set(start "${common}/start.S")
    set(program_base 0x02000000)
    set(standard c++20)
    set(arch_flags -mgeneral-regs-only -mno-red-zone -fcf-protection=none -no-pie)
    if(CMAKE_SYSTEM_PROCESSOR STREQUAL "i386")
        set(arch_flags -march=i686 -mgeneral-regs-only -fcf-protection=none -no-pie)
    endif()
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^riscv(32|64)$")
    set(common "${CMAKE_CURRENT_SOURCE_DIR}/../baremetal_qemu_virt_riscv_irq")
    set(start "${CMAKE_CURRENT_SOURCE_DIR}/../baremetal_qemu_virt_gdb/start_riscv.S")
    set(program_base 0x82000000)
    set(standard c++17)
    if(CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv64")
        set(arch_flags -march=rv64imac_zicsr_zifencei -mabi=lp64 -mcmodel=medany)
    else()
        set(arch_flags -march=rv32imac_zicsr_zifencei -mabi=ilp32 -mcmodel=medany)
    endif()
else()
    message(FATAL_ERROR "Configure with one of the toolchain files of the neighbouring examples")
endif()

set(libc_dir "${CMAKE_CURRENT_SOURCE_DIR}/../baremetal_x86/thirdparty/freebsd_libc")
add_library(common STATIC
    ${common}/runtime.cpp
    ${libc_dir}/memcmp.c
    ${libc_dir}/memcpy.c
    ${libc_dir}/memmove.c
    ${libc_dir}/memset.c
    ${libc_dir}/strlen.c
    shifts.c
)
add_executable(loader ${start} loader.cpp)
target_link_options(loader PRIVATE -Wl,-T,${common}/linker.ld)
set(images loader)
foreach(version first broken last)
    add_executable(${version} program.cpp)
    target_compile_definitions(${version} PRIVATE VERSION=example::${version}_version)
    target_link_options(${version} PRIVATE -Wl,-T,${CMAKE_CURRENT_SOURCE_DIR}/program.ld
        -Wl,--defsym=PROGRAM_BASE=${program_base})
    set_target_properties(${version} PROPERTIES LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/program.ld")
    add_custom_command(TARGET ${version} POST_BUILD
        COMMAND ${CMAKE_OBJCOPY} -O binary $<TARGET_FILE:${version}> ${CMAKE_BINARY_DIR}/${version}.bin)
    list(APPEND images ${version})
endforeach()

foreach(target common ${images})
    target_include_directories(${target} PRIVATE "${common}" "${STRUCTO_INCLUDE_DIR}" "${RELOCO_INCLUDE_DIR}")
    if(EXISTS "${common}/compat")
        target_include_directories(${target} SYSTEM PRIVATE "${common}/compat")
    endif()
    target_compile_definitions(${target} PRIVATE RELOCO_KERNEL=1)
    target_compile_options(${target} PRIVATE
        ${arch_flags}
        -Os
        -g
        -fno-pic
        -fno-stack-protector
        -fno-asynchronous-unwind-tables
        -fno-unwind-tables
        -ffunction-sections
        $<$<COMPILE_LANGUAGE:CXX>:-std=${standard}>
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
endforeach()
foreach(target IN LISTS images)
    set_target_properties(${target} PROPERTIES SUFFIX ".elf")
    target_link_options(${target} PRIVATE ${arch_flags} -nostdlib -static -Wl,--gc-sections -Wl,--no-relax)
    target_link_libraries(${target} PRIVATE common gcc)
endforeach()
