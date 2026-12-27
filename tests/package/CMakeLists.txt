# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause

# A consumer of the installed package (scripts/check-packages.sh).
cmake_minimum_required(VERSION 3.20)
project(jplcz_structo_package_consumer LANGUAGES CXX)

find_package(jplcz_structo CONFIG REQUIRED)
add_executable(package_consumer main.cpp)
target_link_libraries(package_consumer PRIVATE jplcz_structo::structo)
