#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause
#
# check-packages.sh conan|vcpkg: makes structo's package and those of reloco and microfmt, which no public index has,
# and builds tests/package against them. reloco and microfmt come from JPLCZ_STRUCTO_RELOCO_SOURCE_DIR and
# JPLCZ_STRUCTO_MICROFMT_SOURCE_DIR, or are cloned. vcpkg needs VCPKG_ROOT.

set -euo pipefail

readonly source_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
readonly work_dir="${JPLCZ_STRUCTO_PACKAGE_BUILD_DIR:-${source_dir}/build/packages}"
mkdir -p "${work_dir}"

dependency() { # name, local checkout
  if [[ -n "$2" ]]; then
    printf '%s\n' "$2"
    return
  fi
  [[ -d "${work_dir}/$1" ]] || git clone --quiet --depth 1 "https://github.com/jplcz/$1.git" "${work_dir}/$1"
  printf '%s\n' "${work_dir}/$1"
}
reloco_dir="$(dependency reloco "${JPLCZ_STRUCTO_RELOCO_SOURCE_DIR:-}")"
microfmt_dir="$(dependency microfmt "${JPLCZ_STRUCTO_MICROFMT_SOURCE_DIR:-}")"
readonly reloco_dir microfmt_dir

build_dir="${work_dir}/consumer-$1"
rm -rf "${build_dir}"
case "$1" in
conan)
  export CONAN_HOME="${work_dir}/conan-home"
  conan profile detect --force
  for package in "${reloco_dir}" "${microfmt_dir}" "${source_dir}"; do
    conan create "${package}" --build=missing -s compiler.cppstd=17
  done
  version="$(conan inspect "${source_dir}" --format=json | python3 -c 'import json,sys; print(json.load(sys.stdin)["version"])')"
  conan install --requires="jplcz_structo/${version}" -g CMakeDeps -g CMakeToolchain -s compiler.cppstd=17 \
    --output-folder="${build_dir}"
  toolchain="${build_dir}/conan_toolchain.cmake"
  ;;
vcpkg)
  "${VCPKG_ROOT:?set it to a bootstrapped vcpkg}/vcpkg" install jplcz-structo \
    --overlay-ports="${reloco_dir}/packaging/vcpkg/ports" \
    --overlay-ports="${microfmt_dir}/packaging/vcpkg/ports" \
    --overlay-ports="${source_dir}/packaging/vcpkg/ports" \
    --x-install-root="${work_dir}/vcpkg-installed"
  toolchain="${VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake"
  ;;
*)
  printf 'usage: %s conan|vcpkg\n' "$0" >&2
  exit 2
  ;;
esac

cmake -S "${source_dir}/tests/package" -B "${build_dir}" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  "-DCMAKE_TOOLCHAIN_FILE=${toolchain}" "-DVCPKG_INSTALLED_DIR=${work_dir}/vcpkg-installed"
cmake --build "${build_dir}"
"${build_dir}/package_consumer"
