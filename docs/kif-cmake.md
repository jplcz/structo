# kif command line and CMake guide

`kifc` compiles `.kif` files into C++ (`<stem>_if.hpp`/`.cpp`) and FreeBSD C (`<stem>_if.h`/`.c`, makeobjops-style).
`<stem>` is the file name without `.kif` and without a trailing `_if`.

Note: the C++ output includes `<structo/kobj/kobj.hpp>`, the kobj runtime, which is not written yet. Until it
exists, C++ output only compiles against a stand-in (see `kif/tests/stubs`). The FreeBSD output needs the
FreeBSD kobj headers (`sys/kobj.h`). `code {}` bodies are compiled as C++ in the `.cpp`, so they must be valid C++.

## kifc

```sh
# Run from the kif/ directory, or set PYTHONPATH to it.
python3 -m kiflang.kifc \
    --cpp gen/cpp            `# write <stem>_if.hpp/.cpp here` \
    --freebsd gen/bsd        `# write <stem>_if.h/.c here` \
    -I include               `# extra import directory (repeatable)` \
    --Werror                 `# warnings fail the build` \
    --manifest lib.json      `# write interface names, C symbols and method ids` \
    --check-with other.json  `# fail (KIF040/KIF041) on collisions with another library (repeatable)` \
    --depfile gen/cpp.d      `# Makefile-style depfile: outputs + transitive imports` \
    widget_if.kif

python3 -m kiflang.kifc --cpp gen --list-outputs widget_if.kif   # print the files that would be written
```

| Rule | Behaviour |
| --- | --- |
| Exit status | 0 ok, 1 diagnostics with errors (or warnings with `--Werror`) |
| Errors | Nothing is written; diagnostics go to stderr as `file:line:col: error KIFnnn: ...` |
| Unchanged output | Files are rewritten only when the content changed (no needless rebuilds) |
| `cxx_only` interfaces | Skipped by the FreeBSD backend |
| Collisions | The C symbol is `<iface>_<method>`; `a_b`+`c` collides with `a`+`b_c` (KIF040), equal method ids give KIF041 |

## CMake

```cmake
# From an installed package, find_package(jplcz_structo) already includes Kif.cmake (Python3 is required).
find_package(jplcz_structo REQUIRED)
# From the source tree instead:
#   list(APPEND CMAKE_MODULE_PATH "${structo_SOURCE_DIR}/cmake")
#   include(Kif)          # KIF_ROOT defaults to the kif/ directory next to it; override to use another checkout

# A library from .kif files. BACKENDS defaults to cpp. The generated include dirs are PUBLIC.
add_kif_library(device_ifs
    SOURCES      device_if.kif bus_if.kif
    BACKENDS     cpp freebsd        # cpp, freebsd, or both
    INCLUDE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/kif   # import search path (-I)
    OUTPUT_DIR   ${CMAKE_CURRENT_BINARY_DIR}/gen   # default: <build>/kif/<name>
    LINK_LIBRARIES some_lib         # linked PUBLIC
    CHECK_WITH   other_ifs          # fail if names/ids collide with that library's manifest
    WERROR)

# Attach generated files to a library you already have (BACKEND defaults to cpp).
add_library(mydrv drv.cpp)
kif_target_sources(mydrv SOURCES led_if.kif BACKEND cpp)

# Install the generated headers into an SDK include directory (COMPONENT is optional).
kif_install_headers(device_ifs DESTINATION sdk/include COMPONENT sdk)
```

Rebuilds happen when a `.kif`, a transitively imported file (via the depfile; Ninja and Makefile generators) or the
`kiflang` Python sources change. Target properties: `KIF_MANIFEST`, `KIF_GENERATED_HEADERS`.
Generated headers carry the input path as given; pass relative paths if reproducible output matters.

## Examples

`kif/examples/run.sh` converts the sample `.kif` and `.m` files (`.m` goes through `mimport` first) into every
output format under `kif/examples/out/` (git-ignored). See `kif/examples/README.md`.
