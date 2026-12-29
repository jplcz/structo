// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file coverage_gcov.hpp
 * @brief Which lines of a kernel its tests have run, with GCC 13 and later: `structo::debug::write_gcov` writes what
 * `gcov-tool` and `gcov` read, without a C library or files. For Clang see `coverage.hpp`.
 *
 * Compile the kernel with `-fprofile-arcs -ftest-coverage -fprofile-info-section` (and `-fprofile-update=atomic` if
 * several CPUs run it), link `-lgcov`, and have the linker script collect the section, between two symbols:
 *
 * @code
 * .gcov_info : { __gcov_info_start = .; KEEP(*(.gcov_info)) __gcov_info_end = .; }
 * @endcode
 *
 * @code
 * static reloco::array<std::byte, 1024> work;
 * auto ok = structo::debug::write_gcov(structo::debug::gcov_objects(), work,
 *                                      [](reloco::span<const std::byte> piece) noexcept -> reloco::result<void> {
 *                                        return serial_write(piece);
 *                                      });
 * @endcode
 *
 * @code{.sh}
 * gcov-tool merge-stream raw                 # writes the .gcda files, next to the object files
 * gcov kernel.o                              # or lcov, gcovr
 * @endcode
 *
 * The part of libgcov that this needs is made for freestanding programs: it wants nothing but `memcpy` and the like,
 * and `abort`, which it calls if a program's data are damaged.
 */

#if defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 13 // other compilers have no such data: nothing is declared

#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <type_traits>

extern "C" {
#include <gcov.h>

RELOCO_UNSAFE("the ends of an array that the linker script makes; read by gcov_objects")
extern const struct gcov_info *const __gcov_info_start[] __attribute__((weak));
extern const struct gcov_info *const __gcov_info_end[] __attribute__((weak));
}

namespace structo::debug {

/** @brief The data of each object file of this program that was compiled for coverage. */
[[nodiscard]] inline reloco::span<const struct gcov_info *const> gcov_objects() noexcept {
  RELOCO_UNSAFE("the linker script defines both symbols, or neither, and what is between them stays") {
    return {__gcov_info_start, static_cast<std::size_t>(__gcov_info_end - __gcov_info_start)};
  }
}

namespace detail {
/** @brief What libgcov's callbacks work on. */
template <typename Sink> struct RELOCO_POINTER gcov_stream {
  Sink &sink;
  reloco::span<std::byte> work;
  reloco::result<void> outcome{};

  static void write(const void *data, unsigned size, void *arg) noexcept {
    RELOCO_UNSAFE("libgcov passes back the stream that it was given, and memory of the size it says") {
      auto &self = *static_cast<gcov_stream *>(arg);
      if (self.outcome && size != 0) {
        self.outcome = self.sink(reloco::span<const std::byte>(static_cast<const std::byte *>(data), size));
      }
    }
  }
  static void name(const char *file, void *arg) noexcept { __gcov_filename_to_gcfn(file, &write, arg); }
  static void *allocate(unsigned size, void *arg) noexcept {
    RELOCO_UNSAFE("libgcov passes back the stream that it was given") {
      auto &self = *static_cast<gcov_stream *>(arg);
      const std::size_t whole = (std::size_t{size} + 15) / 16 * 16;
      if (whole > self.work.size()) {
        self.outcome = reloco::unexpected(reloco::error::capacity_exceeded);
        return nullptr; // it then leaves these counters out
      }
      void *const at = self.work.data();
      self.work = self.work.subspan(whole);
      return at;
    }
  }
};
} // namespace detail

/**
 * @brief Writes the data of all @p objects, one after the other, as `gcov-tool merge-stream` reads them.
 *
 * `not_found` if there are none.
 * @param work Aligned to 16 bytes. Needed only for code with counters of values (`-fprofile-generate`), and used anew
 * for each object; may be empty otherwise. `capacity_exceeded` if it is too small.
 * @param sink `reloco::result<void>(reloco::span<const std::byte>)`; it gets the data in pieces.
 */
template <typename Sink>
[[nodiscard]] reloco::result<void> write_gcov(reloco::span<const struct gcov_info *const> objects,
                                              reloco::span<std::byte> work, Sink &&sink) noexcept {
  if (objects.empty()) {
    return reloco::unexpected(reloco::error::not_found);
  }
  for (const struct gcov_info *const object : objects) {
    using stream = detail::gcov_stream<std::remove_reference_t<Sink>>;
    stream to{sink, work};
    RELOCO_UNSAFE("the object is one of the linker's, and the stream outlives the call") {
      __gcov_info_to_gcda(object, &stream::name, &stream::write, &stream::allocate, &to);
    }
    RELOCO_RETURN_IF_ERROR(to.outcome);
  }
  return {};
}

} // namespace structo::debug

#endif
