# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause

cmake_minimum_required(VERSION 3.20)
project(jplcz_structo VERSION 0.14.0 LANGUAGES CXX)

# The oldest releases that work; also in conanfile.py and packaging/vcpkg.
set(JPLCZ_STRUCTO_RELOCO_VERSION 0.17.0)
set(JPLCZ_STRUCTO_MICROFMT_VERSION 0.11.0)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    set(JPLCZ_STRUCTO_IS_TOP_LEVEL ON)
else()
    set(JPLCZ_STRUCTO_IS_TOP_LEVEL OFF)
endif()

set(JPLCZ_STRUCTO_DEVELOPMENT_DEFAULT ${JPLCZ_STRUCTO_IS_TOP_LEVEL})

option(JPLCZ_STRUCTO_ENABLE_STRICT_WARNINGS
    "Enable comprehensive GCC and Clang warnings" ${JPLCZ_STRUCTO_DEVELOPMENT_DEFAULT})
option(JPLCZ_STRUCTO_ENABLE_UNSAFE_BUFFER_USAGE
    "Enable Clang unsafe buffer usage diagnostics" OFF)
option(JPLCZ_STRUCTO_ENABLE_WERROR
    "Enable build with -Werror" ${JPLCZ_STRUCTO_DEVELOPMENT_DEFAULT})
option(JPLCZ_STRUCTO_BUILD_TESTS
    "Build test suite" ${JPLCZ_STRUCTO_DEVELOPMENT_DEFAULT})
option(JPLCZ_STRUCTO_BUILD_EXAMPLES
    "Build example apps" ${JPLCZ_STRUCTO_DEVELOPMENT_DEFAULT})
option(JPLCZ_STRUCTO_BUILD_FUZZERS
    "Build the fuzz harnesses (fuzz/, see docs/fuzzing.md): libFuzzer targets with Clang, corpus replay \
elsewhere" OFF)
option(JPLCZ_STRUCTO_BUILD_HEADER_CHECKS
    "Compile all public headers under each supported C++ standard"
    ${JPLCZ_STRUCTO_DEVELOPMENT_DEFAULT})
option(JPLCZ_STRUCTO_CHECK_NO_STD_TYPES
    "Hard build-time check that public headers avoid allocating/throwing/\
glibc-dependent std:: facilities outside explicitly marked interop points \
(see scripts/check-no-std-types.py)"
    ${JPLCZ_STRUCTO_DEVELOPMENT_DEFAULT})
option(JPLCZ_STRUCTO_USE_INSTALLED_DEPENDENCIES
    "Find reloco and microfmt as installed packages instead of fetching them (package managers)" OFF)
option(JPLCZ_STRUCTO_INSTALL
    "Install jplcz_structo headers and CMake package metadata"
    ${JPLCZ_STRUCTO_IS_TOP_LEVEL})
option(JPLCZ_STRUCTO_INSTALL_HEADERS_ONLY
    "When JPLCZ_STRUCTO_INSTALL is enabled, install only the public \
headers and skip everything else this project would otherwise install: \
README/LICENSE/docs/ and the CMake package (install(TARGETS ... EXPORT \
...), install(EXPORT ...), Config/ConfigVersion files). Also forces its \
fetched jplcz_reloco/jplcz_microfmt dependencies' own \
JPLCZ_RELOCO_INSTALL_HEADERS_ONLY/JPLCZ_MICROFMT_INSTALL_HEADERS_ONLY to \
match. Needed when jplcz_structo is pulled in via FetchContent/\
add_subdirectory by a larger build (e.g. an embedded/kernel tree) that \
defines its own targets depending on jplcz_structo (and jplcz_reloco/\
jplcz_microfmt) and performs its own single, consolidated \
install(EXPORT) for all of them -- CMake forbids an exported target from \
depending on another target that is itself exported under more than one \
export set/namespace, so jplcz_structo must not also export itself (or \
its dependencies) on its own in that situation; the caller remains \
responsible for installing/exporting those targets (and their CMake \
packages) itself." OFF)

# Included unconditionally (not only under JPLCZ_STRUCTO_INSTALL), and
# harmlessly idempotent if a parent build already included it, purely to
# make GNUInstallDirs' CMAKE_INSTALL_* cache variables available as
# defaults for the JPLCZ_STRUCTO_INSTALL_* overrides immediately below --
# these are consulted by every install() destination further down,
# regardless of JPLCZ_STRUCTO_INSTALL's own value at this point in the
# file (option() processing order). Mirrors reloco's/microfmt's own
# JPLCZ_*_INSTALL_*DIR block.
include(GNUInstallDirs)

# Each defaults to the plain GNUInstallDirs value, but can be overridden
# independently of CMAKE_INSTALL_PREFIX/CMAKE_INSTALL_*, e.g. by a custom
# RTOS/hypervisor/SDK build tree that already repurposes the standard
# CMAKE_INSTALL_INCLUDEDIR/CMAKE_INSTALL_DATADIR cache variables for its
# own unrelated headers/CMake packages and needs structo installed under
# a distinct path instead.
#
# Cache type STRING, not PATH, deliberately -- see reloco/microfmt's own
# CMakeLists.txt for the full rationale (a PATH-typed cache entry set
# from a bare `-DVAR=value` collapses to a cwd-relative absolute path,
# breaking the relative $<INSTALL_INTERFACE:...> usage below).
set(JPLCZ_STRUCTO_INSTALL_INCLUDEDIR "${CMAKE_INSTALL_INCLUDEDIR}" CACHE STRING
    "Install destination for structo's public headers (relative to \
CMAKE_INSTALL_PREFIX unless absolute)")
set(JPLCZ_STRUCTO_INSTALL_DOCDIR "${CMAKE_INSTALL_DOCDIR}" CACHE STRING
    "Install destination for structo's README/LICENSE/docs/ (relative \
to CMAKE_INSTALL_PREFIX unless absolute)")
set(JPLCZ_STRUCTO_INSTALL_CMAKEDIR "${CMAKE_INSTALL_DATADIR}/cmake/jplcz_structo" CACHE STRING
    "Install destination for jplcz_structo's CMake package config/\
targets/version files (relative to CMAKE_INSTALL_PREFIX unless \
absolute)")

if(JPLCZ_STRUCTO_ENABLE_STRICT_WARNINGS OR JPLCZ_STRUCTO_ENABLE_UNSAFE_BUFFER_USAGE OR
   JPLCZ_STRUCTO_BUILD_HEADER_CHECKS OR JPLCZ_STRUCTO_BUILD_TESTS)
    include(CheckCXXCompilerFlag)

    if(MSVC)
        check_cxx_compiler_flag("/std:c++latest"
            JPLCZ_STRUCTO_COMPILER_SUPPORTS_CXX23)
    else()
        check_cxx_compiler_flag("-std=c++23"
            JPLCZ_STRUCTO_COMPILER_SUPPORTS_CXX23)
    endif()

    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        check_cxx_compiler_flag("-Wunsafe-buffer-usage"
            JPLCZ_STRUCTO_COMPILER_SUPPORTS_WUNSAFE_BUFFER_USAGE)
    endif()
endif()

# jplcz_reloco dependency
#
# jplcz_reloco provides the hardened container / lifetime-safety /
# OS-development primitives (fdt_reader/fdt_index/fdt_memory,
# region_set/phys_addr, checked containers, ...) that jplcz_structo's
# kernel/hypervisor/trusted-boundary building blocks are composed from.
# Callers that already vendor or pin a specific reloco checkout can point
# JPLCZ_STRUCTO_RELOCO_SOURCE_DIR at it; otherwise it is fetched from its
# GitHub repository at a pinned commit. Mirrors microfmt's own
# JPLCZ_MICROFMT_RELOCO_* block (microfmt/CMakeLists.txt) exactly.
#
# If a parent project already brought in jplcz_reloco itself (e.g. its own
# `add_subdirectory(path/to/reloco)` before `add_subdirectory(path/to/structo)`,
# or its own earlier FetchContent_MakeAvailable(jplcz_reloco)), the
# jplcz_reloco::reloco target already exists by the time this file runs:
# skip fetching/declaring it a second time and reuse the parent's target
# as-is instead of silently overriding it.
if(JPLCZ_STRUCTO_USE_INSTALLED_DEPENDENCIES)
    find_package(jplcz_reloco ${JPLCZ_STRUCTO_RELOCO_VERSION} CONFIG REQUIRED)
    find_package(jplcz_microfmt ${JPLCZ_STRUCTO_MICROFMT_VERSION} CONFIG REQUIRED)
endif()
if(NOT TARGET jplcz_reloco::reloco)
    set(JPLCZ_STRUCTO_RELOCO_SOURCE_DIR "" CACHE PATH
        "Path to a local jplcz_reloco checkout to use instead of fetching it")
    # Allow the local checkout path to be supplied via an environment variable
    # (e.g. for CI or shell profiles) without having to pass -D on every configure.
    # The explicit CMake cache variable/-D option always takes precedence.
    if(NOT JPLCZ_STRUCTO_RELOCO_SOURCE_DIR AND DEFINED ENV{JPLCZ_STRUCTO_RELOCO_SOURCE_DIR})
        set(JPLCZ_STRUCTO_RELOCO_SOURCE_DIR "$ENV{JPLCZ_STRUCTO_RELOCO_SOURCE_DIR}" CACHE PATH
            "Path to a local jplcz_reloco checkout to use instead of fetching it" FORCE)
    endif()
    set(JPLCZ_STRUCTO_RELOCO_GIT_REPOSITORY "https://github.com/jplcz/reloco.git" CACHE STRING
        "Git repository to fetch jplcz_reloco from when JPLCZ_STRUCTO_RELOCO_SOURCE_DIR is unset")
    # The release this version was tested with; the environment variable of the same name overrides it (CI follows
    # jplcz_reloco's master).
    set(_jplcz_structo_reloco_tag "v${JPLCZ_STRUCTO_RELOCO_VERSION}")
    if(DEFINED ENV{JPLCZ_STRUCTO_RELOCO_GIT_TAG})
        set(_jplcz_structo_reloco_tag "$ENV{JPLCZ_STRUCTO_RELOCO_GIT_TAG}")
    endif()
    set(JPLCZ_STRUCTO_RELOCO_GIT_TAG "${_jplcz_structo_reloco_tag}" CACHE STRING
        "Git tag or commit to fetch jplcz_reloco from when JPLCZ_STRUCTO_RELOCO_SOURCE_DIR is unset")

    include(FetchContent)
    if(JPLCZ_STRUCTO_RELOCO_SOURCE_DIR)
        FetchContent_Declare(
            jplcz_reloco
            SOURCE_DIR "${JPLCZ_STRUCTO_RELOCO_SOURCE_DIR}"
        )
    else()
        FetchContent_Declare(
            jplcz_reloco
            GIT_REPOSITORY "${JPLCZ_STRUCTO_RELOCO_GIT_REPOSITORY}"
            GIT_TAG "${JPLCZ_STRUCTO_RELOCO_GIT_TAG}"
        )
    endif()

    # jplcz_reloco is consumed as a header-only build dependency: keep its own
    # development targets (tests, header checks, strict warnings) out of the
    # combined build, and mirror JPLCZ_STRUCTO_INSTALL so an installed
    # jplcz_structo package also installs and exports the jplcz_reloco
    # package it depends on.
    set(JPLCZ_RELOCO_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(JPLCZ_RELOCO_BUILD_DEMOS OFF CACHE BOOL "" FORCE)
    set(JPLCZ_RELOCO_BUILD_HEADER_CHECKS OFF CACHE BOOL "" FORCE)
    set(JPLCZ_RELOCO_ENABLE_STRICT_WARNINGS OFF CACHE BOOL "" FORCE)
    set(JPLCZ_RELOCO_INSTALL ${JPLCZ_STRUCTO_INSTALL} CACHE BOOL "" FORCE)
    set(JPLCZ_RELOCO_INSTALL_HEADERS_ONLY ${JPLCZ_STRUCTO_INSTALL_HEADERS_ONLY} CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(jplcz_reloco)
endif()

# jplcz_microfmt dependency
#
# jplcz_microfmt provides the allocation-free, no-libc-growth formatting
# primitives (format/parse, cbor encode/decode) that jplcz_structo's
# diagnostic/tracing paths are built on (e.g. serializing boot state for
# early-console logging without pulling in iostream/printf). Callers that
# already vendor or pin a specific microfmt checkout can point
# JPLCZ_STRUCTO_MICROFMT_SOURCE_DIR at it; otherwise it is fetched from
# its GitHub repository at a pinned commit. Mirrors the jplcz_reloco
# block immediately above exactly.
#
# If a parent project already brought in jplcz_microfmt itself, the
# jplcz_microfmt::microfmt target already exists by the time this file
# runs: skip fetching/declaring it a second time and reuse the parent's
# target as-is instead of silently overriding it.
if(NOT TARGET jplcz_microfmt::microfmt)
    set(JPLCZ_STRUCTO_MICROFMT_SOURCE_DIR "" CACHE PATH
        "Path to a local jplcz_microfmt checkout to use instead of fetching it")
    # Allow the local checkout path to be supplied via an environment variable
    # (e.g. for CI or shell profiles) without having to pass -D on every configure.
    # The explicit CMake cache variable/-D option always takes precedence.
    if(NOT JPLCZ_STRUCTO_MICROFMT_SOURCE_DIR AND DEFINED ENV{JPLCZ_STRUCTO_MICROFMT_SOURCE_DIR})
        set(JPLCZ_STRUCTO_MICROFMT_SOURCE_DIR "$ENV{JPLCZ_STRUCTO_MICROFMT_SOURCE_DIR}" CACHE PATH
            "Path to a local jplcz_microfmt checkout to use instead of fetching it" FORCE)
    endif()
    set(JPLCZ_STRUCTO_MICROFMT_GIT_REPOSITORY "https://github.com/jplcz/microfmt.git" CACHE STRING
        "Git repository to fetch jplcz_microfmt from when JPLCZ_STRUCTO_MICROFMT_SOURCE_DIR is unset")
    # The release this version was tested with; the environment variable of the same name overrides it (CI follows
    # jplcz_microfmt's master).
    set(_jplcz_structo_microfmt_tag "v${JPLCZ_STRUCTO_MICROFMT_VERSION}")
    if(DEFINED ENV{JPLCZ_STRUCTO_MICROFMT_GIT_TAG})
        set(_jplcz_structo_microfmt_tag "$ENV{JPLCZ_STRUCTO_MICROFMT_GIT_TAG}")
    endif()
    set(JPLCZ_STRUCTO_MICROFMT_GIT_TAG "${_jplcz_structo_microfmt_tag}" CACHE STRING
        "Git tag or commit to fetch jplcz_microfmt from when JPLCZ_STRUCTO_MICROFMT_SOURCE_DIR is unset")

    include(FetchContent)
    if(JPLCZ_STRUCTO_MICROFMT_SOURCE_DIR)
        FetchContent_Declare(
            jplcz_microfmt
            SOURCE_DIR "${JPLCZ_STRUCTO_MICROFMT_SOURCE_DIR}"
        )
    else()
        FetchContent_Declare(
            jplcz_microfmt
            GIT_REPOSITORY "${JPLCZ_STRUCTO_MICROFMT_GIT_REPOSITORY}"
            GIT_TAG "${JPLCZ_STRUCTO_MICROFMT_GIT_TAG}"
        )
    endif()

    # jplcz_microfmt is consumed as a header-only build dependency: keep its
    # own development targets (tests, examples, benchmarks, header checks,
    # manpages, strict warnings) out of the combined build, and mirror
    # JPLCZ_STRUCTO_INSTALL so an installed jplcz_structo package also
    # installs and exports the jplcz_microfmt package it depends on.
    set(JPLCZ_MICROFMT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(JPLCZ_MICROFMT_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(JPLCZ_MICROFMT_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
    set(JPLCZ_MICROFMT_BUILD_HEADER_CHECKS OFF CACHE BOOL "" FORCE)
    set(JPLCZ_MICROFMT_BUILD_MANPAGES OFF CACHE BOOL "" FORCE)
    set(JPLCZ_MICROFMT_ENABLE_STRICT_WARNINGS OFF CACHE BOOL "" FORCE)
    set(JPLCZ_MICROFMT_INSTALL ${JPLCZ_STRUCTO_INSTALL} CACHE BOOL "" FORCE)
    set(JPLCZ_MICROFMT_INSTALL_HEADERS_ONLY ${JPLCZ_STRUCTO_INSTALL_HEADERS_ONLY} CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(jplcz_microfmt)
endif()

set(JPLCZ_STRUCTO_PORTING_HEADERS "" CACHE PATH
    "Directory containing structo_user_config.hpp, copied into \
include/structo/detail/porting/ (build-tree staging, and installed alongside \
structo's own headers) so every consumer picks it up via structo_config.hpp. \
Mirrors reloco's JPLCZ_RELOCO_PORTING_HEADERS.")

# Header-only interface target
add_library(jplcz_structo INTERFACE)
target_compile_features(jplcz_structo INTERFACE cxx_std_17)
target_compile_options(jplcz_structo INTERFACE
    $<$<CXX_COMPILER_ID:MSVC>:/Zc:preprocessor>
)
set_target_properties(jplcz_structo PROPERTIES EXPORT_NAME structo)

target_include_directories(jplcz_structo INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${JPLCZ_STRUCTO_INSTALL_INCLUDEDIR}>
)

# Stage the user configuration into the build tree (never into the source
# include/ tree) under structo/detail/porting/, the path structo_config.hpp
# looks for; an extra -I directory makes it visible to every consumer.
if(JPLCZ_STRUCTO_PORTING_HEADERS)
    set(JPLCZ_STRUCTO_PORTING_STAGING_DIR "${CMAKE_CURRENT_BINARY_DIR}/porting_include")
    set(JPLCZ_STRUCTO_PORTING_DEST_DIR "${JPLCZ_STRUCTO_PORTING_STAGING_DIR}/structo/detail/porting")
    set(JPLCZ_STRUCTO_USER_CONFIG_SRC "${JPLCZ_STRUCTO_PORTING_HEADERS}/structo_user_config.hpp")
    if(EXISTS "${JPLCZ_STRUCTO_USER_CONFIG_SRC}")
        file(MAKE_DIRECTORY "${JPLCZ_STRUCTO_PORTING_DEST_DIR}")
        # configure_file(COPYONLY) re-runs CMake when the source changes.
        configure_file("${JPLCZ_STRUCTO_USER_CONFIG_SRC}"
            "${JPLCZ_STRUCTO_PORTING_DEST_DIR}/structo_user_config.hpp" COPYONLY)
        message(STATUS "jplcz_structo: using user configuration from ${JPLCZ_STRUCTO_USER_CONFIG_SRC}")
        target_include_directories(jplcz_structo INTERFACE
            $<BUILD_INTERFACE:${JPLCZ_STRUCTO_PORTING_STAGING_DIR}>)
    else()
        message(WARNING "jplcz_structo: JPLCZ_STRUCTO_PORTING_HEADERS is set but "
            "${JPLCZ_STRUCTO_USER_CONFIG_SRC} does not exist")
    endif()
endif()

target_link_libraries(jplcz_structo INTERFACE jplcz_reloco::reloco jplcz_microfmt::microfmt)

# C-callable kobj (drop-in <sys/kobj.h>, see docs/kobj-runtime.md). Add include/structo/kobj/compat to the include path.
add_library(jplcz_structo_kobj_c STATIC include/structo/kobj/kobj_c.cpp)
target_link_libraries(jplcz_structo_kobj_c PUBLIC jplcz_structo)
target_include_directories(jplcz_structo_kobj_c PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include/structo/kobj/compat>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include/structo/kobj)

add_library(jplcz_structo::structo ALIAS jplcz_structo)

add_library(jplcz_structo_warnings INTERFACE)
if(JPLCZ_STRUCTO_ENABLE_UNSAFE_BUFFER_USAGE AND
   NOT JPLCZ_STRUCTO_COMPILER_SUPPORTS_WUNSAFE_BUFFER_USAGE)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR
            "JPLCZ_STRUCTO_ENABLE_UNSAFE_BUFFER_USAGE requires a compiler that supports "
            "-Wunsafe-buffer-usage")
    else()
        set(JPLCZ_STRUCTO_ENABLE_UNSAFE_BUFFER_USAGE OFF)
    endif()
endif()

if(JPLCZ_STRUCTO_ENABLE_STRICT_WARNINGS)
    if(MSVC)
        target_compile_options(jplcz_structo_warnings INTERFACE /W4)
    else()
        target_compile_options(jplcz_structo_warnings INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wconversion)
    endif()
endif()

if(JPLCZ_STRUCTO_ENABLE_UNSAFE_BUFFER_USAGE AND JPLCZ_STRUCTO_COMPILER_SUPPORTS_WUNSAFE_BUFFER_USAGE)
    target_compile_options(jplcz_structo_warnings INTERFACE -Wunsafe-buffer-usage)
endif()

if(JPLCZ_STRUCTO_ENABLE_WERROR)
    if(MSVC)
        target_compile_options(jplcz_structo_warnings INTERFACE /WX)
    else()
        target_compile_options(jplcz_structo_warnings INTERFACE -Werror)
    endif()
endif()

if(JPLCZ_STRUCTO_BUILD_TESTS)
    include(FetchContent)
    FetchContent_Declare(
        googletest
        URL https://github.com/google/googletest/archive/refs/tags/v1.18.0.zip
    )
    # For Windows: Prevent overriding the parent project's compiler/linker settings
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)

    enable_testing()
    include(GoogleTest)

    # kif language front end and LSP server tests (standard-library Python, no dependencies).
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_FOUND)
        add_test(NAME Kif.python_tests
            COMMAND "${Python3_EXECUTABLE}" -m unittest discover -s tests -v
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/kif")
        # demo.sh compiles kobj_c.cpp and needs reloco's headers (fetched or local).
        set_tests_properties(Kif.python_tests PROPERTIES
            ENVIRONMENT "RELOCO_INCLUDE=$<TARGET_PROPERTY:jplcz_reloco::reloco,INTERFACE_INCLUDE_DIRECTORIES>")
    endif()

    add_executable(jplcz_structo_tests
        tests/test_boot_memory_map.cpp
        tests/test_device_tree.cpp
        tests/test_phys_addr.cpp
        tests/test_phys_page.cpp
        tests/test_slot_map_ptr.cpp
        tests/test_bitmap_utils.cpp
        tests/test_bitmap_types.cpp
        tests/test_target_ptr.cpp
        tests/test_io_address.cpp
        tests/test_io_space_ref.cpp
        tests/test_mmio_space.cpp
        tests/test_sim.cpp
        tests/test_sim_tz.cpp
        tests/test_sim_pl011.cpp
        tests/test_sim_gpio.cpp
        tests/test_multiboot2.cpp
        tests/test_boot_protocols.cpp
        tests/test_crypto.cpp
        tests/test_crypto_reloco.cpp
        tests/test_block_cache_ref.cpp
        tests/test_partition_table.cpp
        tests/test_filesystem_ref.cpp
        tests/test_fat.cpp
        tests/test_ext4.cpp
        tests/test_iso9660.cpp
        tests/test_read_only_fs.cpp
        tests/test_recursive_remapper.cpp
        tests/test_crash_dump.cpp
        tests/test_profiler.cpp
        tests/test_gdb_stub.cpp
        tests/test_uart_ref.cpp
        tests/test_uart_input.cpp
        tests/test_input_device_ref.cpp
        tests/test_xmodem.cpp
        tests/test_ymodem.cpp
        tests/test_boot_prompt.cpp
        tests/test_text_editor.cpp
        tests/test_cmdline.cpp
        tests/test_timer_ref.cpp
        tests/test_irqc_ref.cpp
        tests/test_gic.cpp
        tests/test_riscv_irq.cpp
        tests/test_riscv_aclint.cpp
        tests/test_generic_timer.cpp
        tests/test_framebuffer.cpp
        tests/test_console_ref.cpp
        tests/test_console_uart.cpp
        tests/test_vga_text_console.cpp
        tests/test_video_timing.cpp
        tests/test_edid.cpp
        tests/test_infoframe.cpp
        tests/test_dp_aux.cpp
        tests/test_dp_link.cpp
        tests/test_display_connector.cpp
        tests/test_framebuffer_console.cpp
        tests/test_vt100.cpp
        tests/test_bare_metal_platform.cpp
        tests/test_dejavu_font.cpp
        tests/test_clock_cycles.cpp
        tests/test_time_source_ref.cpp
        tests/test_clock_ref.cpp
        tests/test_mii_phy.cpp
        tests/test_vdso_clock_page.cpp
        tests/test_vdso_clock_writer.cpp
        tests/test_vdso_clock_reader.cpp
        tests/test_time_manager.cpp
        tests/test_instant_clock_traits.cpp
        tests/test_vm_time_manager.cpp
        tests/test_async_kernel_object.cpp
        tests/test_callout.cpp
        tests/test_load_average.cpp
        tests/test_cpu_load.cpp
        tests/test_runqueue.cpp
        tests/test_sched.cpp
        tests/test_sched_world_handoff.cpp
        tests/test_phys_translator.cpp
        tests/test_region_set.cpp
        tests/test_memory_segment_map.cpp
        tests/test_linear_memory_segment_map.cpp
        tests/test_linear_segment_integration.cpp
        tests/test_snapshot_domain.cpp
        tests/test_memory_segment_lookup.cpp
        tests/test_page_decay.cpp
        tests/test_memory_window.cpp
        tests/test_page_index_range.cpp
        tests/test_page_queue_scan.cpp
        tests/test_page_queue.cpp
        tests/test_memory_pressure.cpp
        tests/test_early_region_allocator.cpp
        tests/test_sg_list.cpp
        tests/test_sg_translation.cpp
        tests/test_fdt_reader.cpp
        tests/test_fdt_writer.cpp
        tests/test_fdt_index.cpp
        tests/test_fdt_memory.cpp
        tests/test_fdt_real_world.cpp
        tests/test_buddy_allocator.cpp
        tests/test_softc_allocator.cpp
        tests/test_ipc_buffer.cpp
        tests/test_lazy_context.cpp
        tests/test_fp_context.cpp
        tests/test_cpu_index.cpp
        tests/test_hw_id_map.cpp
        tests/test_fdt_cpu_map.cpp
        tests/test_cpu_topology.cpp
        tests/test_fdt_cpu_topology.cpp
        tests/test_cpu_sibling_map.cpp
        tests/test_work_steal.cpp
        tests/test_irq_guard.cpp
        tests/test_preemption_guard.cpp
        tests/test_spinlock_entry_guard.cpp
        tests/test_core_pin_guard.cpp
        tests/test_core_rendezvous_barrier.cpp
        tests/test_early_rendezvous_barrier.cpp
        tests/test_cpu_online_dispatcher.cpp
        tests/test_ipi_dispatcher.cpp
        tests/test_backoff.cpp
        tests/test_ubsan_runtime.cpp
        tests/test_kasan_runtime.cpp
        tests/test_kcsan_runtime.cpp
        tests/test_trace_buffer.cpp
        tests/test_elf_loader.cpp
        tests/test_boot_decompress.cpp
        tests/test_softlock_detector.cpp
        tests/test_kernel_spin_lock.cpp
        tests/test_lock_backoff.cpp
        tests/test_lock_order.cpp
        tests/test_ticket_spin_lock.cpp
        tests/test_queue_spin_lock.cpp
        tests/test_rw_spin_lock.cpp
        tests/test_queue_rw_spin_lock.cpp
        tests/test_irq_spin_lock.cpp
        tests/test_lock_guards.cpp
        tests/test_irq_rw_spin_lock.cpp
        tests/test_guarded_spin_mutex.cpp
        tests/test_guarded_rw_spin_mutex.cpp
        tests/test_lock_striping.cpp
        tests/test_per_cpu_ptr.cpp
        tests/test_per_thread_ptr.cpp
        tests/test_per_domain_ptr.cpp
        tests/test_asid_allocator.cpp
        tests/test_fixed_asid_allocator.cpp
        tests/test_tlb_flush.cpp
        tests/test_cpu_mask.cpp
        tests/test_mm_asid_context.cpp
        tests/test_page_table_traits.cpp
        tests/test_page_table_range.cpp
        tests/test_page_table_occupancy.cpp
        tests/test_arch_page_table_traits.cpp
        tests/test_arch_pte_fields.cpp
        tests/test_mmu_regs.cpp
        tests/test_hw_rng.cpp
        tests/test_hw_rng_combinator.cpp
        tests/test_otp_storage.cpp
        tests/test_block_device_ref.cpp
        tests/test_ram_disk.cpp
        tests/test_disk_layers.cpp
        tests/test_raid_disk.cpp
        tests/test_fdt_initrd.cpp
        tests/test_prng.cpp
        tests/test_debug_symtab.cpp
        tests/test_world_switch_guard.cpp
        tests/test_backref_ptr.cpp
        tests/test_backref_owner.cpp
        tests/test_vcpu_state_guard.cpp
        tests/test_vm_exit_dispatcher.cpp
        tests/test_hypercall_dispatcher.cpp
        tests/test_arm_smccc.cpp
        tests/test_arm_psci.cpp
        tests/test_mmio_device_ref.cpp
        tests/test_mmio_print_device.cpp
        tests/test_mmio_text_console.cpp
        tests/test_mmio_framebuffer_device.cpp
        tests/test_gpu_accel_ref.cpp
        tests/test_mmio_gpu_command_buffer_device.cpp
        tests/test_virtq_types.cpp
        tests/test_virtq_layout.cpp
        tests/test_virtq_memory.cpp
        tests/test_split_ring.cpp
        tests/test_split_ring_features.cpp
        tests/test_packed_ring.cpp
        tests/test_virtq_ref.cpp
        tests/test_virtio_blk.cpp
        tests/test_virtio_mmio.cpp
        tests/test_virtio_rpmsg.cpp
        tests/test_virtio_rng.cpp
        tests/test_virtio_console.cpp
        tests/test_virtio_balloon.cpp
        tests/test_virtio_gpu.cpp
        tests/test_pci.cpp
        tests/test_virtio_net.cpp
        tests/test_nvme.cpp
        tests/test_ahci.cpp
        tests/test_acpi.cpp
        tests/test_power.cpp
        tests/test_tpm.cpp
        tests/test_iommu.cpp
        tests/test_pci_passthrough.cpp
        tests/test_i2c.cpp
        tests/test_spi.cpp
        tests/test_mmc.cpp
        tests/test_nand.cpp
        tests/test_ab_loader.cpp
        tests/test_cfi_flash.cpp
        tests/test_rpmb.cpp
        tests/test_rpmb_files.cpp
        tests/test_hid_report.cpp
    )
    target_link_libraries(jplcz_structo_tests PRIVATE
        jplcz_structo jplcz_structo_warnings GTest::gtest_main)
    target_include_directories(jplcz_structo_tests PRIVATE tests examples)
    gtest_discover_tests(jplcz_structo_tests)

    # Scripted (Lua 5.4) hardware blocks: user-space only, built when liblua5.4-dev is available.
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(JPLCZ_STRUCTO_LUA54 QUIET IMPORTED_TARGET lua5.4)
    endif()
    if(TARGET PkgConfig::JPLCZ_STRUCTO_LUA54)
        add_executable(jplcz_structo_sim_lua_tests tests/test_sim_lua.cpp)
        target_link_libraries(jplcz_structo_sim_lua_tests PRIVATE
            jplcz_structo jplcz_structo_warnings GTest::gtest_main PkgConfig::JPLCZ_STRUCTO_LUA54)
        gtest_discover_tests(jplcz_structo_sim_lua_tests)

        add_executable(jplcz_structo_sim_lua_run tools/sim_lua_run.cpp)
        target_link_libraries(jplcz_structo_sim_lua_run PRIVATE
            jplcz_structo PkgConfig::JPLCZ_STRUCTO_LUA54)
    endif()

    # Coroutine-based devices need C++20; own target so the main suite stays C++17.
    add_executable(jplcz_structo_coroutine_tests
        tests/test_polled_net_device.cpp
        tests/test_slip_device.cpp
        tests/test_ipv4.cpp
        tests/test_tcp.cpp
        tests/test_tcp_socket.cpp
        tests/test_gdb_udp_port.cpp
        tests/test_dhcp.cpp
        tests/test_tftp.cpp
        tests/test_arp.cpp
        tests/test_ipv6.cpp
        tests/test_ethernet_device.cpp
        tests/test_ethernet_nic.cpp
        tests/test_usb_gadget.cpp
        tests/test_usb_host.cpp
        tests/test_ohci_hcd.cpp
        tests/test_ehci_hcd.cpp
        tests/test_xhci_hcd.cpp
        tests/test_dwc2_hcd.cpp
        tests/test_netstack.cpp
        tests/test_ppp.cpp
        tests/test_shell.cpp
        tests/test_debug_menu.cpp
        # microfmt's extended log sinks need C++20 concepts.
        tests/test_crash_log.cpp
        tests/test_log_ring_sink.cpp
        tests/test_log_stream_sink.cpp
        tests/test_log_line_buffer.cpp)
    target_link_libraries(jplcz_structo_coroutine_tests PRIVATE
        jplcz_structo jplcz_structo_warnings GTest::gtest_main)
    # The boot loader's components run on reloco::io::reactor; tests run it on simulated time.
    target_compile_definitions(jplcz_structo_coroutine_tests PRIVATE
        RELOCO_IO_PLATFORM=::reloco::io::manual_platform
        "RELOCO_IO_PLATFORM_HEADER=<reloco/io/manual_platform.hpp>")
    # "At least C++20", not exactly 20: a newer global standard is kept.
    target_compile_features(jplcz_structo_coroutine_tests PRIVATE cxx_std_20)
    gtest_discover_tests(jplcz_structo_coroutine_tests TEST_PREFIX "Coroutine.")

    # tests/test_ipc_ring_fault_injection.cpp defines
    # RELOCO_ENABLE_FAULT_INJECTION, which changes the *body* of
    # reloco_ipc_ring.hpp's implicitly-inline (external/vague linkage)
    # ipc_producer::write_slices()/ipc_consumer::read_slices() member
    # functions. Linking that translation unit into the same binary as
    # any other TU that includes reloco_ipc_ring.hpp *without* the macro
    # (e.g. test_ipc_buffer.cpp, in jplcz_structo_tests) would be an ODR
    # violation, so it gets its own, fully separate binary.
    add_executable(jplcz_structo_ipc_ring_fault_injection_tests tests/test_ipc_ring_fault_injection.cpp)
    target_link_libraries(jplcz_structo_ipc_ring_fault_injection_tests PRIVATE
        jplcz_structo jplcz_structo_warnings GTest::gtest_main)
    gtest_discover_tests(jplcz_structo_ipc_ring_fault_injection_tests)

    # The ring with a port for caches that the other side does not see: a binary of its own, as the macro changes the
    # classes of reloco_ipc_ring.hpp. other_side.cpp has no port, and so only uses the C functions. test_ipc_ring_c.c
    # shows that the header is C.
    enable_language(C)
    add_library(jplcz_structo_ipc_ring_c OBJECT tests/test_ipc_ring_c.c)
    target_include_directories(jplcz_structo_ipc_ring_c PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
    add_executable(jplcz_structo_ipc_ring_port_tests
        tests/test_ipc_ring_port.cpp tests/ipc_ring_port/other_side.cpp $<TARGET_OBJECTS:jplcz_structo_ipc_ring_c>)
    set_source_files_properties(tests/test_ipc_ring_port.cpp PROPERTIES COMPILE_DEFINITIONS RELOCO_IPC_PORT_CUSTOM)
    target_include_directories(jplcz_structo_ipc_ring_port_tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/ipc_ring_port")
    target_link_libraries(jplcz_structo_ipc_ring_port_tests PRIVATE
        jplcz_structo jplcz_structo_warnings GTest::gtest_main)
    gtest_discover_tests(jplcz_structo_ipc_ring_port_tests)

    # runtime/ubsan.hpp and runtime/stack_protector.hpp define compiler ABI symbols (__ubsan_handle_*,
    # __stack_chk_fail, __stack_chk_guard), so each gets its own binary built with the matching instrumentation.
    # Skipped when the build already uses a sanitizer runtime, whose definitions would clash.
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU" AND NOT CMAKE_CXX_FLAGS MATCHES "-fsanitize"
       AND NOT CMAKE_CROSSCOMPILING)
        add_executable(jplcz_structo_ubsan_runtime_tests
            tests/test_ubsan_runtime_integration.cpp tests/runtime/ubsan_handlers.cpp)
        target_link_libraries(jplcz_structo_ubsan_runtime_tests PRIVATE
            jplcz_structo jplcz_structo_warnings GTest::gtest_main)
        # Only this source is instrumented; the link line has no -fsanitize, so no sanitizer runtime is pulled in.
        # reloco makes arithmetic UB trap (JPLCZ_RELOCO_TRAP_UB); this test needs those checks to reach the handlers.
        set_source_files_properties(tests/test_ubsan_runtime_integration.cpp PROPERTIES
            COMPILE_OPTIONS "-fsanitize=undefined,vptr;-fno-sanitize-recover=unreachable;$<$<CXX_COMPILER_ID:Clang,AppleClang>:-fno-sanitize-trap=all>;$<$<CXX_COMPILER_ID:GNU>:-fno-sanitize-undefined-trap-on-error>")
        # The handler file defines the __ubsan_handle_* ABI, so it is built without -fsanitize, reloco's trap flags
        # included: under any -fsanitize GCC predeclares those functions as builtins, with other parameter types.
        set_source_files_properties(tests/runtime/ubsan_handlers.cpp PROPERTIES COMPILE_OPTIONS "-fno-sanitize=all")
        gtest_discover_tests(jplcz_structo_ubsan_runtime_tests TEST_PREFIX "UbsanRuntime.")

        include(CheckCXXCompilerFlag)
        check_cxx_compiler_flag("-mstack-protector-guard=global" JPLCZ_STRUCTO_HAS_GLOBAL_STACK_GUARD)
        add_executable(jplcz_structo_stack_protector_tests tests/test_stack_protector_integration.cpp)
        target_link_libraries(jplcz_structo_stack_protector_tests PRIVATE
            jplcz_structo jplcz_structo_warnings GTest::gtest_main)
        target_compile_options(jplcz_structo_stack_protector_tests PRIVATE -fstack-protector-all)
        if(JPLCZ_STRUCTO_HAS_GLOBAL_STACK_GUARD)
            target_compile_options(jplcz_structo_stack_protector_tests PRIVATE -mstack-protector-guard=global)
        endif()
        gtest_discover_tests(jplcz_structo_stack_protector_tests TEST_PREFIX "StackProtector.")

        # runtime/kasan.hpp: the instrumented sources use a fixed x86-64 user-space shadow (see
        # tests/runtime/kasan_test_hooks.hpp), so this binary is x86-64 Linux only.
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
            if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
                set(_kasan "-fsanitize=kernel-address;-mllvm;-asan-mapping-offset=0x7fff8000;-mllvm;-asan-stack=1;-mllvm;-asan-globals=1")
                set(_kasan_outline "-mllvm;-asan-instrumentation-with-call-threshold=0")
                set(_kasan_inline "-mllvm;-asan-instrumentation-with-call-threshold=100000")
            else()
                set(_kasan "-fsanitize=kernel-address;-fasan-shadow-offset=0x7fff8000;--param=asan-stack=1;--param=asan-globals=1;-fsanitize-address-use-after-scope")
                set(_kasan_outline "--param=asan-instrumentation-with-call-threshold=0")
                set(_kasan_inline "--param=asan-instrumentation-with-call-threshold=100000")
            endif()
            add_executable(jplcz_structo_kasan_runtime_tests
                tests/test_kasan_runtime_integration.cpp tests/runtime/kasan_handlers.cpp
                tests/runtime/kasan_targets_outline.cpp tests/runtime/kasan_targets_inline.cpp
                tests/runtime/kasan_targets_fatal.cpp)
            target_include_directories(jplcz_structo_kasan_runtime_tests PRIVATE tests)
            target_link_libraries(jplcz_structo_kasan_runtime_tests PRIVATE
                jplcz_structo jplcz_structo_warnings GTest::gtest_main)
            # The handler file defines the __asan_* ABI: no -fsanitize, as for ubsan_handlers.cpp above.
            set_source_files_properties(tests/runtime/kasan_handlers.cpp PROPERTIES COMPILE_OPTIONS "-fno-sanitize=all")
            set_source_files_properties(tests/runtime/kasan_targets_outline.cpp PROPERTIES
                COMPILE_OPTIONS "${_kasan};${_kasan_outline}")
            set_source_files_properties(tests/runtime/kasan_targets_inline.cpp PROPERTIES
                COMPILE_OPTIONS "${_kasan};${_kasan_inline}")
            # Clang rejects -fno-sanitize-recover=kernel-address; its backend option gives the same abort ABI.
            if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
                set(_kasan_fatal "-mllvm;-asan-recover=0")
            else()
                set(_kasan_fatal "-fno-sanitize-recover=kernel-address")
            endif()
            set_source_files_properties(tests/runtime/kasan_targets_fatal.cpp PROPERTIES
                COMPILE_OPTIONS "${_kasan};${_kasan_outline};${_kasan_fatal}")
            # libstdc++ annotates std::vector capacity only when asked to.
            set_property(SOURCE tests/runtime/kasan_targets_outline.cpp tests/runtime/kasan_targets_inline.cpp
                tests/runtime/kasan_targets_fatal.cpp APPEND PROPERTY COMPILE_DEFINITIONS _GLIBCXX_SANITIZE_VECTOR=1)
            if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
                target_sources(jplcz_structo_kasan_runtime_tests PRIVATE tests/runtime/kasan_targets_gcc.cpp)
                set_source_files_properties(tests/runtime/kasan_targets_gcc.cpp PROPERTIES COMPILE_OPTIONS
                    "${_kasan};${_kasan_outline};-fsanitize=pointer-compare,pointer-subtract;--param=asan-use-after-return=1")
                set_property(SOURCE tests/test_kasan_runtime_integration.cpp APPEND PROPERTY
                    COMPILE_DEFINITIONS KASAN_TEST_GCC_TARGETS=1)
            endif()
            gtest_discover_tests(jplcz_structo_kasan_runtime_tests TEST_PREFIX "KasanRuntime.")
        endif()

        # runtime/kcsan.hpp defines the __tsan_* functions, for one source with -fsanitize=thread. The link line has no
        # -fsanitize, so there is no ThreadSanitizer.
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
                set(_kcsan "-fsanitize=thread;-mllvm;-tsan-distinguish-volatile=1;-mllvm;-tsan-instrument-func-entry-exit=0;-mllvm;-tsan-compound-read-before-write=1")
            else()
                set(_kcsan "-fsanitize=thread;--param=tsan-distinguish-volatile=1;--param=tsan-instrument-func-entry-exit=0;-Wno-tsan")
            endif()
            add_executable(jplcz_structo_kcsan_runtime_tests
                tests/test_kcsan_runtime_integration.cpp tests/runtime/kcsan_handlers.cpp
                tests/runtime/kcsan_targets.cpp)
            target_link_libraries(jplcz_structo_kcsan_runtime_tests PRIVATE
                jplcz_structo jplcz_structo_warnings GTest::gtest_main)
            set_source_files_properties(tests/runtime/kcsan_handlers.cpp PROPERTIES COMPILE_OPTIONS "-fno-sanitize=all")
            set_source_files_properties(tests/runtime/kcsan_targets.cpp PROPERTIES COMPILE_OPTIONS "${_kcsan}")
            gtest_discover_tests(jplcz_structo_kcsan_runtime_tests TEST_PREFIX "KcsanRuntime.")
        endif()
    endif()

    # crypto/backends/reloco.hpp and the disks again, with a crypto library, if this machine has one.
    find_package(OpenSSL 1.1.1 QUIET COMPONENTS Crypto)
    if(TARGET OpenSSL::Crypto)
        add_executable(jplcz_structo_reloco_crypto_tests tests/test_crypto_reloco.cpp tests/test_disk_layers.cpp)
        target_compile_definitions(jplcz_structo_reloco_crypto_tests PRIVATE RELOCO_CRYPTO_OPENSSL=1)
        target_link_libraries(jplcz_structo_reloco_crypto_tests PRIVATE
            jplcz_structo GTest::gtest_main OpenSSL::Crypto)
        gtest_discover_tests(jplcz_structo_reloco_crypto_tests TEST_PREFIX "OpenSSL.")
    endif()

    # Optional: exercises crypto/backends/mbedtls.hpp against a real mbedTLS 3.x. Point the two cache
    # variables at its include directory and a library containing mbedcrypto (e.g. libmbedcrypto.a).
    set(JPLCZ_STRUCTO_MBEDTLS_INCLUDE_DIR "" CACHE PATH "mbedTLS include directory (enables crypto backend test)")
    set(JPLCZ_STRUCTO_MBEDTLS_LIBRARY "" CACHE FILEPATH "mbedTLS library to link (enables crypto backend test)")
    if(JPLCZ_STRUCTO_MBEDTLS_INCLUDE_DIR AND JPLCZ_STRUCTO_MBEDTLS_LIBRARY)
        add_executable(jplcz_structo_mbedtls_tests tests/test_crypto_mbedtls.cpp)
        target_link_libraries(jplcz_structo_mbedtls_tests PRIVATE
            jplcz_structo GTest::gtest_main "${JPLCZ_STRUCTO_MBEDTLS_LIBRARY}")
        target_include_directories(jplcz_structo_mbedtls_tests SYSTEM PRIVATE "${JPLCZ_STRUCTO_MBEDTLS_INCLUDE_DIR}")
        gtest_discover_tests(jplcz_structo_mbedtls_tests TEST_PREFIX "Mbedtls.")
    endif()

    # RPMB simulator (sim/rpmb/rpmb.hpp) needs mbedTLS' HMAC. Unless JPLCZ_STRUCTO_FETCH_MBEDTLS is OFF it is
    # fetched from GitHub and built as a static library (crypto only, no programs/tests).
    option(JPLCZ_STRUCTO_FETCH_MBEDTLS "Fetch mbedTLS from GitHub for the RPMB simulator tests" ON)
    if(JPLCZ_STRUCTO_FETCH_MBEDTLS)
        set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
        set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
        set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
        set(USE_SHARED_MBEDTLS_LIBRARY OFF CACHE BOOL "" FORCE)
        set(USE_STATIC_MBEDTLS_LIBRARY ON CACHE BOOL "" FORCE)
        FetchContent_Declare(
            jplcz_mbedtls
            GIT_REPOSITORY https://github.com/Mbed-TLS/mbedtls.git
            GIT_TAG v3.6.7
            GIT_SHALLOW TRUE
            GIT_SUBMODULES "framework"
        )
        FetchContent_MakeAvailable(jplcz_mbedtls)
        add_executable(jplcz_structo_sim_rpmb_tests tests/test_sim_rpmb.cpp tests/test_sim_mmc_rpmb.cpp tests/test_sim_emmc_chip.cpp)
        target_link_libraries(jplcz_structo_sim_rpmb_tests PRIVATE
            jplcz_structo jplcz_structo_warnings GTest::gtest_main mbedcrypto)
        gtest_discover_tests(jplcz_structo_sim_rpmb_tests)
    endif()
endif()

if(JPLCZ_STRUCTO_BUILD_TESTS AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT CMAKE_CROSSCOMPILING)
    # debug/coverage.hpp and debug/coverage_gcov.hpp: a program compiled for coverage, whose data the tools of this very
    # compiler have to read.
    string(REGEX MATCH "^[0-9]+" JPLCZ_COMPILER_MAJOR "${CMAKE_CXX_COMPILER_VERSION}")
    set(JPLCZ_COVERAGE_CHECK "${CMAKE_CURRENT_SOURCE_DIR}/tests/coverage_check.sh")
    if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND JPLCZ_COMPILER_MAJOR GREATER_EQUAL 17)
        find_program(JPLCZ_LLVM_PROFDATA NAMES llvm-profdata-${JPLCZ_COMPILER_MAJOR})
        find_program(JPLCZ_LLVM_COV NAMES llvm-cov-${JPLCZ_COMPILER_MAJOR})
        if(JPLCZ_LLVM_PROFDATA AND JPLCZ_LLVM_COV)
            add_executable(jplcz_structo_coverage_image tests/coverage_image.cpp)
            target_compile_options(jplcz_structo_coverage_image PRIVATE
                -O0 -fprofile-instr-generate -fcoverage-mapping -fno-sanitize=all)
            add_test(NAME Coverage.llvm COMMAND "${JPLCZ_COVERAGE_CHECK}" llvm
                $<TARGET_FILE:jplcz_structo_coverage_image> "${JPLCZ_LLVM_PROFDATA}" "${JPLCZ_LLVM_COV}")
        endif()
    elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND JPLCZ_COMPILER_MAJOR GREATER_EQUAL 13)
        find_program(JPLCZ_GCOV_TOOL NAMES gcov-tool-${JPLCZ_COMPILER_MAJOR})
        find_program(JPLCZ_GCOV NAMES gcov-${JPLCZ_COMPILER_MAJOR})
        if(JPLCZ_GCOV_TOOL AND JPLCZ_GCOV)
            add_executable(jplcz_structo_coverage_image tests/coverage_image.cpp)
            target_compile_options(jplcz_structo_coverage_image PRIVATE
                -O0 -fprofile-arcs -ftest-coverage -fprofile-info-section -fno-sanitize=all)
            target_link_options(jplcz_structo_coverage_image PRIVATE
                "LINKER:-T,${CMAKE_CURRENT_SOURCE_DIR}/tests/coverage_image.ld")
            target_link_libraries(jplcz_structo_coverage_image PRIVATE gcov)
            add_test(NAME Coverage.gcov COMMAND "${JPLCZ_COVERAGE_CHECK}" gcc
                $<TARGET_FILE:jplcz_structo_coverage_image> "${JPLCZ_GCOV_TOOL}" "${JPLCZ_GCOV}"
                $<TARGET_OBJECTS:jplcz_structo_coverage_image>)
        endif()
    endif()
    if(TARGET jplcz_structo_coverage_image)
        target_link_libraries(jplcz_structo_coverage_image PRIVATE jplcz_structo)
    endif()
endif()

if(JPLCZ_STRUCTO_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

if(JPLCZ_STRUCTO_BUILD_FUZZERS)
    enable_testing()
    add_subdirectory(fuzz)
endif()

if(JPLCZ_STRUCTO_BUILD_HEADER_CHECKS)
    # Recurse into every public subdirectory (arch/, sync/, hw/, hypervisor/, virtio/, ...)
    # alongside the top-level headers; include/structo/detail/ is
    # deliberately excluded -- it holds private implementation headers,
    # never included directly by consumers, and is not part of the public
    # API surface this target verifies.
    #
    # arch/ uses GLOB_RECURSE (rather than a flat "arch/*.hpp" pattern
    # like the other subdirectories) because it itself has per-
    # architecture subdirectories (arch/arm64/, arch/arm/, arch/riscv/,
    # arch/x86/, ...) that would otherwise need a new explicit pattern
    # added here every time one is introduced.
    file(GLOB_RECURSE JPLCZ_STRUCTO_ARCH_HEADERS CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/include/structo/arch/*.hpp"
    )
    file(GLOB JPLCZ_STRUCTO_PUBLIC_HEADERS CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/include/structo/*.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/structo/sync/*.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/structo/hw/*.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/structo/hypervisor/*.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/structo/sim/*.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/structo/sim/blocks/*.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/structo/virtio/*.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/structo/boot/*.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/structo/crypto/*.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/structo/fs/*.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/structo/bootldr/*.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/structo/net/*.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/structo/usb/*.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/structo/kobj/*.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/structo/runtime/*.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/structo/io/*.hpp"
    )
    list(APPEND JPLCZ_STRUCTO_PUBLIC_HEADERS ${JPLCZ_STRUCTO_ARCH_HEADERS})

    function(add_jplcz_structo_header_check std)
        set(check_dir "${CMAKE_CURRENT_BINARY_DIR}/header_check_cxx${std}")
        file(MAKE_DIRECTORY "${check_dir}")
        # One translation unit per header category (directory under
        # include/structo/, e.g. "arch/arm64", "bootldr"; "root" for the
        # top-level headers) rather than one per header: hundreds of tiny
        # TUs each re-parse reloco/microfmt and cost far more than they
        # check. Headers are included in sorted order, so a header relying
        # on an earlier sibling's includes can go unnoticed within its
        # category.
        set(sources "")
        set(categories "")
        foreach(header ${JPLCZ_STRUCTO_PUBLIC_HEADERS})
            file(RELATIVE_PATH rel_header "${CMAKE_CURRENT_SOURCE_DIR}/include/structo" "${header}")
            get_filename_component(category "${rel_header}" DIRECTORY)
            if(category STREQUAL "")
                set(category "root")
            endif()
            list(APPEND categories "${category}")
            list(APPEND headers_of_${category} "${rel_header}")
        endforeach()
        list(REMOVE_DUPLICATES categories)
        # log_ring_sink.hpp, log_stream_sink.hpp and log_line_buffer.hpp build on microfmt's extended log sinks, which need C++20.
        if(std LESS 20)
            list(REMOVE_ITEM headers_of_root "log_ring_sink.hpp" "log_stream_sink.hpp" "log_line_buffer.hpp")
            list(REMOVE_ITEM headers_of_debug "debug/crash_log.hpp")
        endif()
        foreach(category ${categories})
            string(REPLACE "/" "_" flat_name "${category}")
            set(src "${check_dir}/${flat_name}.cpp")
            list(SORT headers_of_${category})
            set(content "")
            foreach(rel_header ${headers_of_${category}})
                string(APPEND content "#include <structo/${rel_header}>\n")
            endforeach()
            file(WRITE "${src}" "${content}")
            list(APPEND sources "${src}")
        endforeach()
        add_library(jplcz_structo_headers_cxx${std} OBJECT ${sources})
        target_link_libraries(jplcz_structo_headers_cxx${std} PRIVATE jplcz_structo)
        target_compile_features(jplcz_structo_headers_cxx${std} PRIVATE cxx_std_${std})
    endfunction()

    set(JPLCZ_STRUCTO_HEADER_CHECK_TARGETS
        jplcz_structo_headers_cxx17
        jplcz_structo_headers_cxx20
    )
    add_jplcz_structo_header_check(17)
    add_jplcz_structo_header_check(20)
    if(JPLCZ_STRUCTO_COMPILER_SUPPORTS_CXX23)
        add_jplcz_structo_header_check(23)
        list(APPEND JPLCZ_STRUCTO_HEADER_CHECK_TARGETS jplcz_structo_headers_cxx23)
    endif()

    # Part of the default `all` target: every ordinary build compiles all
    # public headers under C++17/20/23.
    add_custom_target(jplcz_structo_check_public_headers ALL
        DEPENDS ${JPLCZ_STRUCTO_HEADER_CHECK_TARGETS}
    )
endif()

if(JPLCZ_STRUCTO_CHECK_NO_STD_TYPES)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)

    file(GLOB_RECURSE JPLCZ_STRUCTO_PUBLIC_HEADERS CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/*.ipp"
    )

    # Hard build-time gate (part of the default `all` target, not an opt-in
    # target like jplcz_structo_check_public_headers above): fails the build
    # the moment a header introduces disallowed std:: usage, so regressions
    # are caught on every ordinary `cmake --build` rather than only in CI.
    add_custom_command(
        OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/jplcz_structo_check_no_std_types.stamp"
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-no-std-types.py"
            --include-dir "${CMAKE_CURRENT_SOURCE_DIR}/include"
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-no-floats.py"
            --include-dir "${CMAKE_CURRENT_SOURCE_DIR}/include"
        COMMAND "${CMAKE_COMMAND}" -E touch
            "${CMAKE_CURRENT_BINARY_DIR}/jplcz_structo_check_no_std_types.stamp"
        DEPENDS ${JPLCZ_STRUCTO_PUBLIC_HEADERS}
            "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-no-std-types.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-no-floats.py"
        COMMENT "Checking include/ for disallowed std:: usage (scripts/check-no-std-types.py)"
        VERBATIM
    )
    add_custom_target(jplcz_structo_check_no_std_types ALL
        DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/jplcz_structo_check_no_std_types.stamp"
    )
endif()

if(JPLCZ_STRUCTO_INSTALL)
    # GNUInstallDirs was already include()d unconditionally near the
    # JPLCZ_STRUCTO_INSTALL_*DIR option() block above; this second
    # include() is harmless (idempotent) and kept so this block remains
    # self-contained if ever reordered.
    include(GNUInstallDirs)
    include(CMakePackageConfigHelpers)

    if(NOT JPLCZ_STRUCTO_INSTALL_HEADERS_ONLY)
        install(
            TARGETS jplcz_structo
            EXPORT jplcz_structoTargets
            INCLUDES DESTINATION "${JPLCZ_STRUCTO_INSTALL_INCLUDEDIR}"
        )
    endif()

    install(
        DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/"
        DESTINATION "${JPLCZ_STRUCTO_INSTALL_INCLUDEDIR}"
        COMPONENT Development
    )

    if(JPLCZ_STRUCTO_PORTING_HEADERS AND EXISTS "${JPLCZ_STRUCTO_PORTING_DEST_DIR}/structo_user_config.hpp")
        install(
            FILES "${JPLCZ_STRUCTO_PORTING_DEST_DIR}/structo_user_config.hpp"
            DESTINATION "${JPLCZ_STRUCTO_INSTALL_INCLUDEDIR}/structo/detail/porting"
            COMPONENT Development
        )
    endif()

    if(NOT JPLCZ_STRUCTO_INSTALL_HEADERS_ONLY)
        install(
            FILES
                "${CMAKE_CURRENT_SOURCE_DIR}/README.md"
                "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE"
            DESTINATION "${JPLCZ_STRUCTO_INSTALL_DOCDIR}"
            COMPONENT Documentation
        )

        install(
            DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/docs/"
            DESTINATION "${JPLCZ_STRUCTO_INSTALL_DOCDIR}/docs"
            COMPONENT Documentation
        )

        configure_package_config_file(
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/jplcz_structoConfig.cmake.in"
            "${CMAKE_CURRENT_BINARY_DIR}/jplcz_structoConfig.cmake"
            INSTALL_DESTINATION "${JPLCZ_STRUCTO_INSTALL_CMAKEDIR}"
            NO_SET_AND_CHECK_MACRO
            NO_CHECK_REQUIRED_COMPONENTS_MACRO
        )

        # Header-only INTERFACE library: the package config is architecture
        # independent (no compiled binaries to match ABI/bitness against), so
        # skip the platform check and install under share/, not lib/.
        write_basic_package_version_file(
            "${CMAKE_CURRENT_BINARY_DIR}/jplcz_structoConfigVersion.cmake"
            VERSION "${PROJECT_VERSION}"
            COMPATIBILITY SameMajorVersion
            ARCH_INDEPENDENT
        )

        install(
            EXPORT jplcz_structoTargets
            FILE jplcz_structoTargets.cmake
            NAMESPACE jplcz_structo::
            DESTINATION "${JPLCZ_STRUCTO_INSTALL_CMAKEDIR}"
            COMPONENT Development
        )

        install(
            FILES
                "${CMAKE_CURRENT_BINARY_DIR}/jplcz_structoConfig.cmake"
                "${CMAKE_CURRENT_BINARY_DIR}/jplcz_structoConfigVersion.cmake"
            DESTINATION "${JPLCZ_STRUCTO_INSTALL_CMAKEDIR}"
            COMPONENT Development
        )

        # kif compiler: the CMake module plus the kiflang Python package it runs (stdlib only).
        install(FILES cmake/Kif.cmake
            DESTINATION "${JPLCZ_STRUCTO_INSTALL_CMAKEDIR}"
            COMPONENT Development)
        install(DIRECTORY kif/kiflang
            DESTINATION "${JPLCZ_STRUCTO_INSTALL_CMAKEDIR}/kif"
            COMPONENT Development
            FILES_MATCHING PATTERN "*.py")
    endif()
endif()

if(JPLCZ_STRUCTO_IS_TOP_LEVEL AND JPLCZ_STRUCTO_INSTALL)
    set(CPACK_PACKAGE_NAME "jplcz-structo")
    set(CPACK_PACKAGE_VENDOR "Jaroslaw Pelczar")
    set(CPACK_PACKAGE_CONTACT "Jaroslaw Pelczar <jarek@jpelczar.com>")
    set(CPACK_PACKAGE_DESCRIPTION_SUMMARY
        "Header-only OS/kernel/hypervisor building blocks (device-tree decoding, physical memory region management) built on jplcz_reloco and jplcz_microfmt")
    set(CPACK_PACKAGE_HOMEPAGE_URL "https://github.com/jplcz/structo")
    set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
    set(CPACK_PACKAGE_VERSION_MAJOR "${PROJECT_VERSION_MAJOR}")
    set(CPACK_PACKAGE_VERSION_MINOR "${PROJECT_VERSION_MINOR}")
    set(CPACK_PACKAGE_VERSION_PATCH "${PROJECT_VERSION_PATCH}")
    set(CPACK_PACKAGE_INSTALL_DIRECTORY "jplcz_structo")
    set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
    set(CPACK_RESOURCE_FILE_README "${CMAKE_CURRENT_SOURCE_DIR}/README.md")
    set(CPACK_VERBATIM_VARIABLES ON)
    set(CPACK_THREADS 0)

    set(CPACK_SOURCE_GENERATOR "TGZ;ZIP")
    set(CPACK_SOURCE_IGNORE_FILES
        "/\\.git/"
        "/\\.idea/"
        "/\\.vscode/"
        "/build[^/]*/"
        "/cmake-build-[^/]*/"
        "/_deps/"
    )

    # Header-only package: archives always work everywhere; DEB/RPM are added
    # only when their packaging tools are available on the host.
    set(CPACK_GENERATOR "TGZ;ZIP")

    find_program(JPLCZ_STRUCTO_DPKG_DEB_EXECUTABLE dpkg-deb)
    if(JPLCZ_STRUCTO_DPKG_DEB_EXECUTABLE)
        list(APPEND CPACK_GENERATOR "DEB")
    endif()

    find_program(JPLCZ_STRUCTO_RPMBUILD_EXECUTABLE rpmbuild)
    if(JPLCZ_STRUCTO_RPMBUILD_EXECUTABLE)
        list(APPEND CPACK_GENERATOR "RPM")
    endif()

    set(CPACK_DEBIAN_PACKAGE_MAINTAINER "${CPACK_PACKAGE_CONTACT}")
    set(CPACK_DEBIAN_PACKAGE_SECTION "libdevel")
    set(CPACK_DEBIAN_PACKAGE_HOMEPAGE "${CPACK_PACKAGE_HOMEPAGE_URL}")
    set(CPACK_DEBIAN_PACKAGE_ARCHITECTURE "all")
    set(CPACK_DEBIAN_FILE_NAME "DEB-DEFAULT")

    set(CPACK_RPM_PACKAGE_LICENSE "BSD-2-Clause")
    set(CPACK_RPM_PACKAGE_URL "${CPACK_PACKAGE_HOMEPAGE_URL}")
    set(CPACK_RPM_PACKAGE_ARCHITECTURE "noarch")
    set(CPACK_RPM_FILE_NAME "RPM-DEFAULT")
    set(CPACK_RPM_PACKAGE_DESCRIPTION "${CPACK_PACKAGE_DESCRIPTION_SUMMARY}")

    include(CPack)
endif()
