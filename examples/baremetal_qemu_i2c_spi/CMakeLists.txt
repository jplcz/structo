# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause
#
# A standalone CMake project that builds the I2C and SPI test kernel for one board with a toolchain of its neighbours:
#
#   cmake -S . -B build/zynq -DBOARD=zynq -DCMAKE_TOOLCHAIN_FILE=../baremetal_qemu_virt_gic/toolchain-arm.cmake
#   cmake --build build/zynq
#   ./run.sh                 # builds every variant and boots each on QEMU
#
# See README.md.

cmake_minimum_required(VERSION 3.20)
project(structo_baremetal_qemu_i2c_spi LANGUAGES C CXX ASM)

get_filename_component(projects_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)
set(STRUCTO_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../include" CACHE PATH "structo's include/ directory")
set(RELOCO_INCLUDE_DIR "${projects_dir}/reloco/include" CACHE PATH "jplcz_reloco's include/ directory")
foreach(dir STRUCTO_INCLUDE_DIR RELOCO_INCLUDE_DIR)
    if(NOT EXISTS "${${dir}}")
        message(FATAL_ERROR "${dir} (${${dir}}) does not exist: pass -D${dir}=/path/to/include")
    endif()
endforeach()

# Where each board has memory, a little after its beginning.
set(address_zynq 0x00100000)
set(address_zcu102 0x00100000)
set(address_sabrelite 0x10100000)
set(address_imx8mp 0x40100000)
set(address_vexpress 0x60100000)
set(address_sifive_u 0x80000000)
set(BOARD "" CACHE STRING "zynq, zcu102, sifive_u, sabrelite, imx8mp, vexpress or q35")

set(sources start.S runtime.cpp)
set(script "${CMAKE_CURRENT_SOURCE_DIR}/linker.ld")
set(runtime "${CMAKE_CURRENT_SOURCE_DIR}")
if(BOARD STREQUAL "q35")
    set(runtime "${CMAKE_CURRENT_SOURCE_DIR}/../baremetal_qemu_x86")
    set(sources "${runtime}/start.S" "${runtime}/runtime.cpp")
    set(script "${runtime}/linker.ld")
elseif(NOT DEFINED address_${BOARD})
    message(FATAL_ERROR "Pass -DBOARD= with one of: zynq, zcu102, sifive_u, sabrelite, imx8mp, vexpress, q35")
endif()

set(standard c++20)
if(CMAKE_SYSTEM_PROCESSOR STREQUAL "aarch64")
    set(arch_flags -mgeneral-regs-only -mstrict-align -mno-outline-atomics)
elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "arm")
    # The C library's headers and libgcc are for the hard-float ABI, which makes no difference to what is used of them.
    set(arch_flags -marm -march=armv7-a -mfloat-abi=soft -D__ARM_PCS_VFP -Wno-psabi -Wl,--no-warn-mismatch -mno-unaligned-access)
elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")
    set(arch_flags -mgeneral-regs-only -mno-red-zone -fcf-protection=none -no-pie)
elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "i386")
    set(arch_flags -march=i686 -mgeneral-regs-only -fcf-protection=none -no-pie)
elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv64")
    set(standard c++17)
    set(arch_flags -march=rv64imac_zicsr_zifencei -mabi=lp64 -mcmodel=medany)
elseif(CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv32")
    set(standard c++17)
    set(arch_flags -march=rv32imac_zicsr_zifencei -mabi=ilp32 -mcmodel=medany)
else()
    message(FATAL_ERROR "Configure with one of the toolchain files of the neighbouring examples")
endif()

set(libc_dir "${CMAKE_CURRENT_SOURCE_DIR}/../baremetal_x86/thirdparty/freebsd_libc")
add_executable(i2c_spi_test
    ${sources}
    main.cpp
    ${libc_dir}/memcmp.c
    ${libc_dir}/memcpy.c
    ${libc_dir}/memmove.c
    ${libc_dir}/memset.c
    ${libc_dir}/strlen.c
)
set_target_properties(i2c_spi_test PROPERTIES SUFFIX ".elf" LINK_DEPENDS "${script}")
target_include_directories(i2c_spi_test PRIVATE "${runtime}" "${STRUCTO_INCLUDE_DIR}" "${RELOCO_INCLUDE_DIR}")
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^riscv")
    target_include_directories(i2c_spi_test SYSTEM PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/../baremetal_qemu_virt_riscv_irq/compat")
endif()
target_compile_definitions(i2c_spi_test PRIVATE RELOCO_KERNEL=1 BOARD_${BOARD}=1)
target_compile_options(i2c_spi_test PRIVATE
    ${arch_flags}
    -O1
    -g
    -fno-pic
    -fno-stack-protector
    -fno-asynchronous-unwind-tables
    -fno-unwind-tables
    -ffunction-sections
    $<$<COMPILE_LANGUAGE:CXX>:-std=${standard}>
    $<$<COMPILE_LANGUAGE:CXX>:-include${runtime}/runtime.hpp>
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
target_link_options(i2c_spi_test PRIVATE ${arch_flags} -nostdlib -static -Wl,--gc-sections -Wl,--no-relax
    -Wl,-T,${script})
if(NOT BOARD STREQUAL "q35")
    target_link_options(i2c_spi_test PRIVATE -Wl,--defsym=LOAD_ADDRESS=${address_${BOARD}})
endif()
target_link_libraries(i2c_spi_test PRIVATE gcc) # 64-bit divisions
