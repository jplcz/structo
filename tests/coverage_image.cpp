// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// A program compiled for coverage that writes its data through structo, as a kernel would; coverage_check.sh has the
// compiler's tools read them.

#include <reloco/array.hpp>
#include <reloco/expected.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdio>

#if defined(__clang__)
#include <structo/debug/coverage.hpp>
STRUCTO_COVERAGE_RUNTIME
#else
#include <structo/debug/coverage_gcov.hpp>
#endif

int coverage_used(int x) {
  if (x > 3) {
    return x * 2;
  }
  return x + 1;
}
int coverage_unused(int x) { return x - 1; }

namespace {
reloco::result<void> to_stdout(reloco::span<const std::byte> piece) noexcept {
  RELOCO_UNSAFE("the pointer and the size are of one span") {
    return std::fwrite(piece.data(), 1, piece.size(), stdout) == piece.size()
               ? reloco::result<void>()
               : reloco::unexpected(reloco::error::io_error);
  }
}
} // namespace

int main() {
  int sum = 0;
  for (int i = 0; i < 10; ++i) {
    sum += coverage_used(i);
  }
#if defined(__clang__)
  const auto ok = structo::debug::write_coverage(structo::debug::coverage_sections::of_image(), to_stdout);
#else
  alignas(16) static reloco::array<std::byte, 256> work;
  const auto ok = structo::debug::write_gcov(structo::debug::gcov_objects(), work, to_stdout);
#endif
  return ok && sum == 88 ? 0 : 1;
}
