// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file timing_formula.hpp
 * @brief The formulas of `structo/display/video_timing.hpp`, and a division for small processors.
 */

#include <cstdint>

namespace structo::display {

/** @brief How the blanking times of a mode are calculated from its size and rate. */
enum class timing_formula : std::uint8_t {
  gtf,                 ///< Generalized Timing Formula, for old monitors.
  cvt,                 ///< Coordinated Video Timings, with the long blanking times that picture tubes needed.
  cvt_reduced,         ///< CVT with reduced blanking, version 1: what most flat panels have.
  cvt_reduced_2,       ///< CVT with reduced blanking, version 2: even shorter.
  cvt_reduced_2_video, ///< The same, 1000/1001 as fast, for films and television.
};

namespace detail {

/** @brief `a / b` for processors that cannot divide: no helper of the compiler's library is needed.
 *
 * One bit of the result per step, as on paper. @p b must not be 0 and must be less than 2^63. */
[[nodiscard]] constexpr std::uint64_t divide(std::uint64_t a, std::uint64_t b) noexcept {
  std::uint64_t rest = 0;
  for (unsigned i = 0; i < 64; ++i) {
    rest = rest << 1U | a >> 63U;
    a <<= 1U;
    if (rest >= b) {
      rest -= b;
      a |= 1U;
    }
  }
  return a;
}

} // namespace detail
} // namespace structo::display
