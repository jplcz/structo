# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
#
# CMake integration for the kif compiler (python3 -m kiflang.kifc). See docs/kif-cmake.md.
#
#   include(Kif)
#   add_kif_library(<name> SOURCES a.kif ... [BACKENDS cpp|freebsd ...] [INCLUDE_DIRS dir...]
#                   [OUTPUT_DIR dir] [LINK_LIBRARIES lib...] [CHECK_WITH target...] [WERROR])
#   kif_target_sources(<target> SOURCES a.kif ... [BACKEND cpp|freebsd] [INCLUDE_DIRS dir...] [OUTPUT_DIR dir])
#   kif_install_headers(<target> DESTINATION <sdk-include-dir> [COMPONENT c])

include_guard(GLOBAL)

find_package(Python3 REQUIRED COMPONENTS Interpreter)

# Directory holding the kiflang package. Override to use another checkout.
# Installed layout: kiflang sits in <Kif.cmake dir>/kif; source tree: <repo>/kif.
if(NOT KIF_ROOT)
    if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/kif/kiflang")
        set(KIF_ROOT "${CMAKE_CURRENT_LIST_DIR}/kif")
    else()
        get_filename_component(KIF_ROOT "${CMAKE_CURRENT_LIST_DIR}/../kif" ABSOLUTE)
    endif()
endif()

# Runs `kifc` for one set of sources and one backend. Generated files are written to <out>/<backend>.
# Sets <prefix>_OUTPUTS (all files), <prefix>_HEADERS, <prefix>_SOURCES and <prefix>_INCLUDE_DIR.
function(_kif_generate prefix backend out_dir)
    cmake_parse_arguments(A "WERROR" "MANIFEST" "SOURCES;INCLUDE_DIRS;CHECK_WITH" ${ARGN})

    if(backend STREQUAL "cpp")
        set(flag --cpp)
        set(hdr_ext hpp)
        set(src_ext cpp)
    else()
        set(flag --freebsd)
        set(hdr_ext h)
        set(src_ext c)
    endif()
    set(gen_dir "${out_dir}/${backend}")

    set(args ${flag} "${gen_dir}")
    set(outputs)
    set(headers)
    set(sources)
    set(inputs)
    foreach(src IN LISTS A_SOURCES)
        get_filename_component(abs "${src}" ABSOLUTE)
        get_filename_component(stem "${abs}" NAME_WE)
        string(REGEX REPLACE "_if$" "" stem "${stem}")
        list(APPEND inputs "${abs}")
        list(APPEND headers "${gen_dir}/${stem}_if.${hdr_ext}")
        list(APPEND sources "${gen_dir}/${stem}_if.${src_ext}")
    endforeach()
    set(outputs ${headers} ${sources})

    foreach(dir IN LISTS A_INCLUDE_DIRS)
        list(APPEND args -I "${dir}")
    endforeach()
    if(A_WERROR)
        list(APPEND args --Werror)
    endif()
    set(extra_depends)
    if(A_MANIFEST)
        list(APPEND args --manifest "${A_MANIFEST}")
        list(APPEND outputs "${A_MANIFEST}")
    endif()
    foreach(m IN LISTS A_CHECK_WITH)
        list(APPEND args --check-with "${m}")
        list(APPEND extra_depends "${m}")
    endforeach()

    set(depfile "${gen_dir}/kif_${backend}.d")
    # DEPFILE is only supported by Ninja and Makefile generators; others fall back to the explicit sources.
    if(CMAKE_GENERATOR MATCHES "Ninja|Makefiles")
        list(APPEND args --depfile "${depfile}")
        set(depfile_arg DEPFILE "${depfile}")
    else()
        set(depfile_arg)
    endif()

    file(GLOB_RECURSE kif_python CONFIGURE_DEPENDS "${KIF_ROOT}/kiflang/*.py")
    add_custom_command(
        OUTPUT ${outputs}
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${gen_dir}"
        COMMAND "${CMAKE_COMMAND}" -E env "PYTHONPATH=${KIF_ROOT}"
                "${Python3_EXECUTABLE}" -m kiflang.kifc ${args} ${inputs}
        DEPENDS ${inputs} ${kif_python} ${extra_depends}
        ${depfile_arg}
        COMMENT "kifc (${backend}): ${A_SOURCES}"
        VERBATIM)

    set(${prefix}_OUTPUTS ${outputs} PARENT_SCOPE)
    set(${prefix}_HEADERS ${headers} PARENT_SCOPE)
    set(${prefix}_SOURCES ${sources} PARENT_SCOPE)
    set(${prefix}_INCLUDE_DIR "${gen_dir}" PARENT_SCOPE)
endfunction()

# Compiles the sources of a library. The C++ backend yields `<stem>_if.hpp/.cpp`; FreeBSD yields `<stem>_if.h/.c`.
function(add_kif_library name)
    cmake_parse_arguments(A "WERROR" "OUTPUT_DIR" "SOURCES;BACKENDS;INCLUDE_DIRS;LINK_LIBRARIES;CHECK_WITH" ${ARGN})
    if(NOT A_SOURCES)
        message(FATAL_ERROR "add_kif_library(${name}): SOURCES is required")
    endif()
    if(NOT A_BACKENDS)
        set(A_BACKENDS cpp)
    endif()
    if(NOT A_OUTPUT_DIR)
        set(A_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/kif/${name}")
    endif()

    # Manifests of the libraries this one must not collide with (see --check-with).
    set(check_manifests)
    foreach(other IN LISTS A_CHECK_WITH)
        get_target_property(m ${other} KIF_MANIFEST)
        if(m)
            list(APPEND check_manifests "${m}")
        endif()
    endforeach()
    set(manifest "${A_OUTPUT_DIR}/${name}.manifest.json")

    set(all_sources)
    set(all_includes)
    set(all_headers)
    set(first TRUE)
    foreach(backend IN LISTS A_BACKENDS)
        if(NOT backend MATCHES "^(cpp|freebsd)$")
            message(FATAL_ERROR "add_kif_library(${name}): unknown backend '${backend}' (cpp or freebsd)")
        endif()
        set(opts SOURCES ${A_SOURCES} INCLUDE_DIRS ${A_INCLUDE_DIRS} CHECK_WITH ${check_manifests})
        if(A_WERROR)
            list(APPEND opts WERROR)
        endif()
        if(first)
            # One manifest per library; the first backend writes it.
            list(APPEND opts MANIFEST "${manifest}")
            set(first FALSE)
        endif()
        _kif_generate(gen ${backend} "${A_OUTPUT_DIR}" ${opts})
        list(APPEND all_sources ${gen_SOURCES})
        list(APPEND all_headers ${gen_HEADERS})
        list(APPEND all_includes "${gen_INCLUDE_DIR}")
        set_property(GLOBAL APPEND PROPERTY _KIF_${name}_HEADERS ${gen_HEADERS})
    endforeach()

    add_library(${name} ${all_sources} ${all_headers})
    target_include_directories(${name} PUBLIC "$<BUILD_INTERFACE:${all_includes}>")
    if(A_LINK_LIBRARIES)
        target_link_libraries(${name} PUBLIC ${A_LINK_LIBRARIES})
    endif()
    set_target_properties(${name} PROPERTIES
        KIF_MANIFEST "${manifest}"
        KIF_GENERATED_HEADERS "${all_headers}"
        LINKER_LANGUAGE CXX)
    if(NOT A_BACKENDS STREQUAL "cpp")
        # FreeBSD output is C; make sure C is enabled for it.
        enable_language(C)
        set_target_properties(${name} PROPERTIES LINKER_LANGUAGE CXX)
    endif()
endfunction()

# Adds generated files for the given sources to an existing target (which keeps its own name and properties).
function(kif_target_sources target)
    cmake_parse_arguments(A "WERROR" "BACKEND;OUTPUT_DIR" "SOURCES;INCLUDE_DIRS" ${ARGN})
    if(NOT A_SOURCES)
        message(FATAL_ERROR "kif_target_sources(${target}): SOURCES is required")
    endif()
    if(NOT A_BACKEND)
        set(A_BACKEND cpp)
    endif()
    if(NOT A_OUTPUT_DIR)
        set(A_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/kif/${target}")
    endif()
    set(opts SOURCES ${A_SOURCES} INCLUDE_DIRS ${A_INCLUDE_DIRS})
    if(A_WERROR)
        list(APPEND opts WERROR)
    endif()
    _kif_generate(gen ${A_BACKEND} "${A_OUTPUT_DIR}" ${opts})
    target_sources(${target} PRIVATE ${gen_SOURCES} ${gen_HEADERS})
    target_include_directories(${target} PUBLIC "$<BUILD_INTERFACE:${gen_INCLUDE_DIR}>")
    set_property(TARGET ${target} APPEND PROPERTY KIF_GENERATED_HEADERS ${gen_HEADERS})
endfunction()

# Installs the generated headers of a target into an SDK include directory.
function(kif_install_headers target)
    cmake_parse_arguments(A "" "DESTINATION;COMPONENT" "" ${ARGN})
    if(NOT A_DESTINATION)
        message(FATAL_ERROR "kif_install_headers(${target}): DESTINATION is required")
    endif()
    get_target_property(headers ${target} KIF_GENERATED_HEADERS)
    if(NOT headers)
        message(FATAL_ERROR "kif_install_headers(${target}): target has no generated headers")
    endif()
    set(comp)
    if(A_COMPONENT)
        set(comp COMPONENT ${A_COMPONENT})
    endif()
    install(FILES ${headers} DESTINATION "${A_DESTINATION}" ${comp})
endfunction()
