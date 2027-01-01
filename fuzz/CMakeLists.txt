# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause

# Fuzz harnesses for what structo reads from disks, networks, devices and firmware (see docs/fuzzing.md). Included from
# the top-level CMakeLists.txt when JPLCZ_STRUCTO_BUILD_FUZZERS is ON.
#
# JPLCZ_STRUCTO_FUZZ_ENGINE picks how each harness is linked:
#   libfuzzer:  with -fsanitize=fuzzer (Clang only), for real fuzzing; add sanitizers with JPLCZ_STRUCTO_FUZZ_SANITIZERS.
#   standalone: with standalone_main.cpp, which replays the inputs it is given, and changed copies of them. Works with
#               any compiler, also when cross-compiling.
# Either way, each harness is registered with CTest to replay its seed corpus (fuzz/corpus/<name>), so the seeds and
# every crash reproducer added there run as regression tests.

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(_structo_default_fuzz_engine libfuzzer)
else()
    set(_structo_default_fuzz_engine standalone)
endif()
set(JPLCZ_STRUCTO_FUZZ_ENGINE "${_structo_default_fuzz_engine}" CACHE STRING
    "How fuzz harnesses are linked: libfuzzer (Clang) or standalone (replays inputs only)")
set_property(CACHE JPLCZ_STRUCTO_FUZZ_ENGINE PROPERTY STRINGS libfuzzer standalone)
set(JPLCZ_STRUCTO_FUZZ_SANITIZERS "address,undefined" CACHE STRING
    "Sanitizers for the libfuzzer engine (-fsanitize=fuzzer,<these>); empty for none")
set(JPLCZ_STRUCTO_FUZZ_MUTATIONS 200 CACHE STRING
    "Standalone engine: how many changed copies of each seed CTest runs, too")

if(JPLCZ_STRUCTO_FUZZ_ENGINE STREQUAL "libfuzzer" AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "JPLCZ_STRUCTO_FUZZ_ENGINE=libfuzzer needs Clang; use standalone with ${CMAKE_CXX_COMPILER_ID}")
endif()

if(JPLCZ_STRUCTO_FUZZ_ENGINE STREQUAL "standalone")
    add_library(jplcz_structo_fuzz_standalone_main OBJECT standalone_main.cpp)
    set_target_properties(jplcz_structo_fuzz_standalone_main PROPERTIES
        CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
endif()

set(JPLCZ_STRUCTO_FUZZ_TARGETS "")

# add_jplcz_structo_fuzzer(<name>): fuzz/<name>.cpp
function(add_jplcz_structo_fuzzer NAME)
    set(target jplcz_structo_${NAME})
    add_executable(${target} ${NAME}.cpp)
    target_link_libraries(${target} PRIVATE jplcz_structo::structo jplcz_structo_warnings)
    set_target_properties(${target} PROPERTIES
        CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF
        OUTPUT_NAME ${NAME}
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/fuzz")

    if(JPLCZ_STRUCTO_FUZZ_ENGINE STREQUAL "libfuzzer")
        if(JPLCZ_STRUCTO_FUZZ_SANITIZERS)
            set(flags "-fsanitize=fuzzer,${JPLCZ_STRUCTO_FUZZ_SANITIZERS}")
        else()
            set(flags "-fsanitize=fuzzer")
        endif()
        target_compile_options(${target} PRIVATE ${flags} -fno-omit-frame-pointer -fno-sanitize-recover=all)
        target_link_options(${target} PRIVATE ${flags})
        # Replay the corpus and stop: -runs=0 runs every input once and fuzzes nothing.
        set(replay_args -runs=0)
    else()
        target_sources(${target} PRIVATE $<TARGET_OBJECTS:jplcz_structo_fuzz_standalone_main>)
        set(replay_args --mutations ${JPLCZ_STRUCTO_FUZZ_MUTATIONS})
    endif()

    add_test(NAME Fuzz.${NAME}.corpus COMMAND ${target} ${replay_args} "${CMAKE_CURRENT_SOURCE_DIR}/corpus/${NAME}")
    set(JPLCZ_STRUCTO_FUZZ_TARGETS ${JPLCZ_STRUCTO_FUZZ_TARGETS} ${target} PARENT_SCOPE)
endfunction()

add_jplcz_structo_fuzzer(fuzz_acpi)
add_jplcz_structo_fuzzer(fuzz_boot_images)
add_jplcz_structo_fuzzer(fuzz_consoles)
add_jplcz_structo_fuzzer(fuzz_device_tree)
add_jplcz_structo_fuzzer(fuzz_disks)
add_jplcz_structo_fuzzer(fuzz_edid)
add_jplcz_structo_fuzzer(fuzz_display_port)
add_jplcz_structo_fuzzer(fuzz_filesystems)
add_jplcz_structo_fuzzer(fuzz_gdb_stub)
add_jplcz_structo_fuzzer(fuzz_packets)
add_jplcz_structo_fuzzer(fuzz_records)
add_jplcz_structo_fuzzer(fuzz_rpmb_files)
add_jplcz_structo_fuzzer(fuzz_usb)

add_custom_target(jplcz_structo_fuzzers DEPENDS ${JPLCZ_STRUCTO_FUZZ_TARGETS})
