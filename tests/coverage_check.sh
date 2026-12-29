#!/bin/sh
# SPDX-FileCopyrightText: 2026 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause

# coverage_check.sh llvm IMAGE LLVM-PROFDATA LLVM-COV
# coverage_check.sh gcc IMAGE GCOV-TOOL GCOV OBJECT
# Fails unless the tools say that coverage_used ran and coverage_unused did not.

set -eu
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
"$2" > "$work/raw"
if [ "$1" = llvm ]; then
  "$3" merge -o "$work/profile" "$work/raw"
  "$4" report "$2" -instr-profile="$work/profile" --show-functions "${0%/*}/coverage_image.cpp" > "$work/report"
  cat "$work/report"
  grep -E 'coverage_usedi +[0-9]+ +0 +100' "$work/report"
  grep -E 'coverage_unusedi +1 +1 +0' "$work/report"
else
  cd "$work"
  rm -f "${5%.o}.gcda" # of a run before, maybe of an older program: they would be added up
  "$3" merge-stream raw
  "$4" -f "$5" > report
  cat report
  grep -A1 "coverage_usedi" report | grep 'executed:100'
  grep -A1 "coverage_unusedi" report | grep 'executed:0.00'
fi
