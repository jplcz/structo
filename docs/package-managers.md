<!--
SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>

SPDX-License-Identifier: BSD-2-Clause
-->

# Package-manager integration

`jplcz_structo` provides native metadata for Conan 2, a vcpkg overlay port,
and direct CPM.cmake/FetchContent integration, mirroring `jplcz_reloco`'s
own setup exactly (see reloco's
[docs/package-managers.md](https://github.com/jplcz/reloco/blob/master/docs/package-managers.md)).
Every integration exposes the same CMake target:

```cmake
find_package(jplcz_structo CONFIG REQUIRED)
target_link_libraries(my_target PRIVATE jplcz_structo::structo)
```

The package is header-only, requires C++17 or later, and depends on
`jplcz_reloco` and `jplcz_microfmt` (both resolved transitively by every
integration below).

## Conan 2

The repository root contains a Conan 2 recipe:

```sh
conan profile detect --force
conan create . --build=missing
```

No public index has `jplcz_reloco` and `jplcz_microfmt`: run `conan create` in
their checkouts first.

The resulting reference is `jplcz_structo/<version>`, depending on
`jplcz_reloco` and `jplcz_microfmt`. A consuming `conanfile.txt`:

```ini
[requires]
jplcz_structo/0.8.0

[generators]
CMakeDeps
CMakeToolchain
```

## vcpkg

`packaging/vcpkg/ports/jplcz-structo` is a vcpkg overlay port. It depends on
`jplcz-reloco` and `jplcz-microfmt`, whose ports are in the
`packaging/vcpkg/ports` of their own repositories, so name all three:

```sh
vcpkg install jplcz-structo \
  --overlay-ports=packaging/vcpkg/ports \
  --overlay-ports=../reloco/packaging/vcpkg/ports \
  --overlay-ports=../microfmt/packaging/vcpkg/ports
```

or list them in `vcpkg-configuration.json`'s `overlay-ports` for a
manifest-mode build.

`scripts/check-packages.sh conan` and `scripts/check-packages.sh vcpkg` make
the packages and build a consumer against them, as CI does.

## CPM.cmake / FetchContent

structo's own `CMakeLists.txt` is a valid `add_subdirectory`/
`FetchContent`/CPM target directly:

```cmake
include(FetchContent) # or CPMAddPackage
FetchContent_Declare(
    jplcz_structo
    GIT_REPOSITORY https://github.com/jplcz/structo.git
    GIT_TAG master
)
set(JPLCZ_STRUCTO_BUILD_TESTS OFF CACHE BOOL "")
set(JPLCZ_STRUCTO_BUILD_EXAMPLES OFF CACHE BOOL "")
FetchContent_MakeAvailable(jplcz_structo)

target_link_libraries(my_target PRIVATE jplcz_structo::structo)
```

This transitively fetches `jplcz_reloco` and `jplcz_microfmt` the same
way (see `JPLCZ_STRUCTO_RELOCO_SOURCE_DIR`/`JPLCZ_STRUCTO_RELOCO_GIT_REPOSITORY`/
`JPLCZ_STRUCTO_RELOCO_GIT_TAG` and their `JPLCZ_STRUCTO_MICROFMT_*`
counterparts in structo's `CMakeLists.txt`) unless a `jplcz_reloco::reloco`
and/or `jplcz_microfmt::microfmt` target already exists in the combined
build (e.g. a parent project's own earlier `add_subdirectory`/`FetchContent`
of reloco/microfmt), in which case that target is reused as-is.

## `add_subdirectory`

Vendoring structo directly (e.g. as a git submodule) works the same way:

```cmake
set(JPLCZ_STRUCTO_BUILD_TESTS OFF CACHE BOOL "")
set(JPLCZ_STRUCTO_BUILD_EXAMPLES OFF CACHE BOOL "")
add_subdirectory(third_party/structo)

target_link_libraries(my_target PRIVATE jplcz_structo::structo)
```
