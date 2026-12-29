// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file coverage.hpp
 * @brief Which lines of a kernel its tests have run, with Clang: `structo::debug::write_coverage` writes what
 * `llvm-profdata` and `llvm-cov` read, without a C library or files. For GCC see `coverage_gcov.hpp`.
 *
 * Compile the kernel with `-fprofile-instr-generate -fcoverage-mapping` (and `-fprofile-update=atomic` if several CPUs
 * run it), put `STRUCTO_COVERAGE_RUNTIME` into one source file, outside all namespaces, and write the data at the end:
 *
 * @code
 * auto ok = structo::debug::write_coverage(structo::debug::coverage_sections::of_image(),
 *                                          [](reloco::span<const std::byte> piece) noexcept -> reloco::result<void> {
 *                                            return serial_write(piece); // or semihosting, a disk, a virtio console
 *                                          });
 * @endcode
 *
 * @code{.sh}
 * llvm-profdata merge -o kernel.profdata raw1 raw2...
 * llvm-cov report kernel.elf -instr-profile=kernel.profdata      # or show, export
 * @endcode
 *
 * The tools must be those of the compiler. Clang 17 to 24 were tried; others give `error::unsupported_operation`.
 *
 * The linker finds the sections by itself, unless its script throws them away or merges them. Then keep them:
 *
 * @code
 * __llvm_prf_cnts : { *(__llvm_prf_cnts) }     // the same with _data, _names, _bits: writable, as the counters are
 * @endcode
 *
 * and nothing for `__llvm_covmap` and `__llvm_covfun`, which only have to be in the ELF file. Code that runs before the
 * data section is there, or in another address space, must not be compiled for coverage.
 */

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

#if defined(__ELF__) && (defined(__clang__) || defined(__GNUC__))
#define STRUCTO_DETAIL_COVERAGE_SECTIONS 1
// Of the linker, if there is such a section.
#define STRUCTO_DETAIL_SECTION_END(NAME, SYMBOL)                                                                       \
  RELOCO_UNSAFE("only its address is used, by coverage_sections::of_image")                                            \
  extern std::byte NAME[] __asm__(SYMBOL) __attribute__((weak, visibility("hidden")))
extern "C" {
STRUCTO_DETAIL_SECTION_END(structo_prf_data_begin, "__start___llvm_prf_data");
STRUCTO_DETAIL_SECTION_END(structo_prf_data_end, "__stop___llvm_prf_data");
STRUCTO_DETAIL_SECTION_END(structo_prf_cnts_begin, "__start___llvm_prf_cnts");
STRUCTO_DETAIL_SECTION_END(structo_prf_cnts_end, "__stop___llvm_prf_cnts");
STRUCTO_DETAIL_SECTION_END(structo_prf_bits_begin, "__start___llvm_prf_bits");
STRUCTO_DETAIL_SECTION_END(structo_prf_bits_end, "__stop___llvm_prf_bits");
STRUCTO_DETAIL_SECTION_END(structo_prf_names_begin, "__start___llvm_prf_names");
STRUCTO_DETAIL_SECTION_END(structo_prf_names_end, "__stop___llvm_prf_names");
}
#undef STRUCTO_DETAIL_SECTION_END
#endif

#if defined(__clang_major__) && __clang_major__ >= 23 && defined(__has_include)
#if __has_include(<profile/InstrProfData.inc>)
#include <profile/InstrProfData.inc> // for INSTR_PROF_RAW_VERSION
#endif
#endif

/** @brief What the compiler expects somebody to define. For one source file, outside all namespaces. */
#define STRUCTO_COVERAGE_RUNTIME                                                                                       \
  extern "C" {                                                                                                         \
  RELOCO_UNSAFE_ATTR("a name of the compiler, defined once in the image") int __llvm_profile_runtime = 0;              \
  }

namespace structo::debug {

/** @brief The version of raw profiles that the compiler of this file wants; 0 if it is not Clang. */
inline constexpr std::uint32_t coverage_version =
#if !defined(__clang_major__) || defined(__apple_build_version__) || __clang_major__ < 17
    0;
#elif __clang_major__ == 17
    8;
#elif __clang_major__ == 18
    9;
#elif __clang_major__ <= 22
    10;
#elif defined(INSTR_PROF_RAW_VERSION)
    INSTR_PROF_RAW_VERSION;
#else
    11;
#endif

/** @brief The data of a program that was compiled for coverage. */
struct RELOCO_POINTER coverage_sections {
  std::uint32_t version = coverage_version;
  reloco::span<const std::byte> data{};  ///< `__llvm_prf_data`: a record for each function.
  reloco::span<std::byte> counters{};    ///< `__llvm_prf_cnts`.
  reloco::span<std::byte> bitmap{};      ///< `__llvm_prf_bits`, with `-fcoverage-mcdc`.
  reloco::span<const std::byte> names{}; ///< `__llvm_prf_names`.
  static constexpr std::size_t address_size = sizeof(void *);

#if defined(STRUCTO_DETAIL_COVERAGE_SECTIONS)
  /** @brief Those of this program. */
  [[nodiscard]] static coverage_sections of_image() noexcept {
    coverage_sections s;
    RELOCO_UNSAFE("the linker defines both ends of a section, or neither, and they live as long as the program") {
      s.data = {structo_prf_data_begin, static_cast<std::size_t>(structo_prf_data_end - structo_prf_data_begin)};
      s.counters = {structo_prf_cnts_begin, static_cast<std::size_t>(structo_prf_cnts_end - structo_prf_cnts_begin)};
      s.bitmap = {structo_prf_bits_begin, static_cast<std::size_t>(structo_prf_bits_end - structo_prf_bits_begin)};
      s.names = {structo_prf_names_begin, static_cast<std::size_t>(structo_prf_names_end - structo_prf_names_begin)};
    }
    return s;
  }
#endif
};

namespace detail {
/** @brief Collects words of 8 bytes for the sink. */
template <typename Sink> [[nodiscard]] reloco::result<void> put_word(Sink &sink, std::uint64_t v) noexcept {
  reloco::array<std::byte, 8> b{};
  for (std::size_t i = 0; i < 8; ++i) {
    b[i] = static_cast<std::byte>(v >> (8 * i) & 0xFF); // the CPUs structo is for are all little-endian
  }
  return sink(reloco::span<const std::byte>(b));
}
template <typename Sink>
[[nodiscard]] reloco::result<void> put_padded(Sink &sink, reloco::span<const std::byte> s) noexcept {
  if (s.empty()) {
    return {};
  }
  RELOCO_RETURN_IF_ERROR(sink(s));
  const reloco::array<std::byte, 8> zeros{};
  const std::size_t rest = (8 - s.size() % 8) % 8;
  return rest == 0 ? reloco::result<void>() : sink(reloco::span<const std::byte>(zeros).first(rest));
}
} // namespace detail

/**
 * @brief Writes a raw profile: @p sink is `reloco::result<void>(reloco::span<const std::byte>)`, and gets it in pieces.
 *
 * `not_found` if the program was not compiled for coverage, `unsupported_operation` if by a compiler that this does not
 * know. Counting goes on meanwhile, also what this function does itself if it is compiled for coverage.
 */
template <typename Sink>
[[nodiscard]] reloco::result<void> write_coverage(const coverage_sections &s, Sink &&sink) noexcept {
  if (s.data.empty() || s.counters.empty()) {
    return reloco::unexpected(reloco::error::not_found);
  }
  const std::uint32_t version = s.version;
  if (version < 8 || version > 11) {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  // The size of a function's record: two words, some addresses, and numbers behind them.
  const std::size_t addresses = version == 8 ? 3 : version == 11 ? 5 : 4;
  const std::size_t numbers = version == 8 ? 8 : version == 9 ? 12 : 16;
  const std::size_t record = (16 + addresses * coverage_sections::address_size + numbers + 7) / 8 * 8;
  const std::size_t missing = (record - s.data.size() % record) % record; // the last one may lack what aligns the next
  if (missing > 4) {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  const auto pad = [](std::size_t n) noexcept { return std::uint64_t{(8 - n % 8) % 8}; };
  const auto address = [](reloco::span<const std::byte> at) noexcept {
    return at.empty() ? std::uintptr_t{0} : reinterpret_cast<std::uintptr_t>(at.data());
  };
  const auto put = [&sink](std::uint64_t v) noexcept { return detail::put_word(sink, v); };
  // Differences are as wide as addresses, also below zero.
  const auto from_data = [&](reloco::span<const std::byte> at) noexcept {
    return std::uint64_t{static_cast<std::uintptr_t>(address(at) - address(s.data))};
  };

  RELOCO_RETURN_IF_ERROR(put(coverage_sections::address_size == 8 ? 0xFF6C70726F667281U : 0xFF6C70726F665281U));
  RELOCO_RETURN_IF_ERROR(put(s.version));
  RELOCO_RETURN_IF_ERROR(put(0)); // no build ID
  RELOCO_RETURN_IF_ERROR(put((s.data.size() + missing) / record));
  RELOCO_RETURN_IF_ERROR(put(0));
  RELOCO_RETURN_IF_ERROR(put(s.counters.size() / 8));
  RELOCO_RETURN_IF_ERROR(put(pad(s.counters.size())));
  if (version >= 9) {
    RELOCO_RETURN_IF_ERROR(put(s.bitmap.size()));
    RELOCO_RETURN_IF_ERROR(put(pad(s.bitmap.size())));
  }
  if (version >= 11) { // counters of GPUs
    RELOCO_RETURN_IF_ERROR(put(0));
    RELOCO_RETURN_IF_ERROR(put(0));
    RELOCO_RETURN_IF_ERROR(put(0));
  }
  RELOCO_RETURN_IF_ERROR(put(s.names.size()));
  RELOCO_RETURN_IF_ERROR(put(from_data(s.counters)));
  if (version >= 9) {
    RELOCO_RETURN_IF_ERROR(put(from_data(s.bitmap)));
  }
  RELOCO_RETURN_IF_ERROR(put(std::uint64_t{address(s.names)}));
  if (version >= 10) { // virtual tables, which only profiles for the optimizer have
    RELOCO_RETURN_IF_ERROR(put(0));
    RELOCO_RETURN_IF_ERROR(put(0));
  }
  RELOCO_RETURN_IF_ERROR(put(version >= 10 ? 2 : 1)); // the last kind of values that may be there

  RELOCO_RETURN_IF_ERROR(detail::put_padded(sink, s.data));
  RELOCO_RETURN_IF_ERROR(detail::put_padded(sink, s.counters));
  RELOCO_RETURN_IF_ERROR(detail::put_padded(sink, s.bitmap));
  return detail::put_padded(sink, s.names);
}

/** @brief Nothing has run yet: for the coverage of one test, or of what comes after the boot. */
inline void reset_coverage(const coverage_sections &s) noexcept {
  s.counters.fill(std::byte{0});
  s.bitmap.fill(std::byte{0});
}

} // namespace structo::debug
