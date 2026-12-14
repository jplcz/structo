# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
#
# A standalone CMake project, like examples/baremetal_x86: a freestanding test kernel for QEMU's virt board that
# exercises the generic timer drivers (include/structo/arch/arm/generic_timer.hpp) at each exception level
# the board starts above, on AArch64 or AArch32 depending on the toolchain file:
#
#   cmake -S . -B build-aarch64 -DCMAKE_TOOLCHAIN_FILE=toolchain-aarch64.cmake && cmake --build build-aarch64
#   cmake -S . -B build-arm -DCMAKE_TOOLCHAIN_FILE=toolchain-arm.cmake && cmake --build build-arm
#   ./run_matrix.sh          # builds both and boots every CPU / Security / Virtualization combination
#
# See README.md.

cmake_minimum_required(VERSION 3.20)
project(structo_baremetal_qemu_virt_generic_timer LANGUAGES C CXX ASM)

get_filename_component(projects_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)
set(STRUCTO_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../include" CACHE PATH "structo's include/ directory")
set(RELOCO_INCLUDE_DIR "${projects_dir}/reloco/include" CACHE PATH "jplcz_reloco's include/ directory")
foreach(dir STRUCTO_INCLUDE_DIR RELOCO_INCLUDE_DIR)
    if(NOT EXISTS "${${dir}}")
        message(FATAL_ERROR "${dir} (${${dir}}) does not exist: pass -D${dir}=/path/to/include")
    endif()
endforeach()

if(CMAKE_SYSTEM_PROCESSOR STREQUAL "aarch64")
    set(arch_start start_aarch64.S)
    set(arch_name "AArch64")
    # The MMU stays off: every access is Device memory, which faults when unaligned.
    set(arch_flags -mgeneral-regs-only -mstrict-align)
elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "arm")
    set(arch_start start_arm.S)
    set(arch_name "AArch32")
    # The hard-float ABI of the arm-linux-gnueabihf headers: start_arm.S enables VFP in both worlds and the
    # interrupt entries save the caller-saved VFP registers. armv7ve has 32-bit divide instructions (Cortex-A15);
    # the timer's 64-bit duration conversions call __aeabi_uldivmod, which start_arm.S provides. The MMU stays off:
    # memory is Strongly-ordered, which faults on unaligned accesses.
    set(arch_flags -marm -march=armv7ve -mfpu=vfpv3-d16 -mfloat-abi=hard -mno-unaligned-access)
else()
    message(FATAL_ERROR "Configure with toolchain-aarch64.cmake or toolchain-arm.cmake")
endif()

set(libc_dir "${CMAKE_CURRENT_SOURCE_DIR}/../baremetal_x86/thirdparty/freebsd_libc")
add_executable(timer_test
    ${arch_start}
    main.cpp
    runtime.cpp
    ${libc_dir}/memcmp.c
    ${libc_dir}/memcpy.c
    ${libc_dir}/memmove.c
    ${libc_dir}/memset.c
    ${libc_dir}/strlen.c
)
set_target_properties(timer_test PROPERTIES SUFFIX ".elf" LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/linker.ld")
target_include_directories(timer_test PRIVATE "${STRUCTO_INCLUDE_DIR}" "${RELOCO_INCLUDE_DIR}")
target_compile_definitions(timer_test PRIVATE RELOCO_KERNEL=1 "STRUCTO_TEST_ARCH=\"${arch_name}\"")
target_compile_options(timer_test PRIVATE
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
    $<$<COMPILE_LANGUAGE:CXX>:-Wno-psabi>
    # The vendored FreeBSD routines: built as they are, and not recognized as calls to themselves.
    $<$<COMPILE_LANGUAGE:C>:-std=gnu11>
    $<$<COMPILE_LANGUAGE:C>:-fno-builtin>
    $<$<COMPILE_LANGUAGE:C>:-w>
)
target_link_options(timer_test PRIVATE ${arch_flags} -nostdlib -static -Wl,--gc-sections
    -Wl,-T,${CMAKE_CURRENT_SOURCE_DIR}/linker.ld)
