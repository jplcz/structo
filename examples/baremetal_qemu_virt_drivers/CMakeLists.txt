# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause
#
# A standalone CMake project, like examples/baremetal_qemu_virt_gic, whose startup code and runtime it shares: a
# freestanding test kernel that runs structo's device drivers on the device models of QEMU's virt board (AArch64).
#
#   cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=../baremetal_qemu_virt_gic/toolchain-aarch64.cmake
#   cmake --build build
#   ./run.sh                 # builds it, makes the disk images and boots it with every device
#
# See README.md.

cmake_minimum_required(VERSION 3.20)
project(structo_baremetal_qemu_virt_drivers LANGUAGES C CXX ASM)

get_filename_component(projects_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)
set(STRUCTO_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../include" CACHE PATH "structo's include/ directory")
set(RELOCO_INCLUDE_DIR "${projects_dir}/reloco/include" CACHE PATH "jplcz_reloco's include/ directory")
foreach(dir STRUCTO_INCLUDE_DIR RELOCO_INCLUDE_DIR)
    if(NOT EXISTS "${${dir}}")
        message(FATAL_ERROR "${dir} (${${dir}}) does not exist: pass -D${dir}=/path/to/include")
    endif()
endforeach()
if(NOT CMAKE_SYSTEM_PROCESSOR STREQUAL "aarch64")
    message(FATAL_ERROR "Configure with ../baremetal_qemu_virt_gic/toolchain-aarch64.cmake")
endif()

set(common "${CMAKE_CURRENT_SOURCE_DIR}/../baremetal_qemu_virt_gic")
set(libc_dir "${CMAKE_CURRENT_SOURCE_DIR}/../baremetal_x86/thirdparty/freebsd_libc")
add_executable(drivers_test
    ${common}/start_aarch64.S
    ${common}/runtime.cpp
    main.cpp
    test_pci.cpp
    test_virtio_net.cpp
    test_nvme.cpp
    test_ahci.cpp
    test_usb.cpp
    ${libc_dir}/memchr.c
    ${libc_dir}/memcmp.c
    ${libc_dir}/memcpy.c
    ${libc_dir}/memmove.c
    ${libc_dir}/memset.c
    ${libc_dir}/strlen.c
)
set_target_properties(drivers_test PROPERTIES SUFFIX ".elf" LINK_DEPENDS "${common}/linker.ld")
target_include_directories(drivers_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${common}" "${STRUCTO_INCLUDE_DIR}" "${RELOCO_INCLUDE_DIR}")
target_compile_definitions(drivers_test PRIVATE RELOCO_KERNEL=1 RELOCO_DEFAULT_ALLOCATOR_CUSTOM=1
    RELOCO_IO_PLATFORM=structo::io::bare_metal_platform<board_os> "RELOCO_IO_PLATFORM_HEADER=<io_platform.hpp>")
# The MMU stays off: every access is Device memory, which faults when unaligned.
set(arch_flags -mgeneral-regs-only -mstrict-align -mno-outline-atomics)
target_compile_options(drivers_test PRIVATE
    ${arch_flags}
    -O2
    -g
    -fno-pic
    -fno-stack-protector
    -ffunction-sections
    $<$<COMPILE_LANGUAGE:CXX>:-std=c++20>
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
target_link_options(drivers_test PRIVATE ${arch_flags} -nostdlib -static -Wl,--gc-sections -Wl,-T,${common}/linker.ld)
