// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file prng.hpp
 * @brief `structo::prng`: small, fast, fully deterministic pseudo-random
 * generators (`splitmix64`, `xoshiro256ss`, `pcg32`), each directly
 * seedable and each with a `from_hw_rng` factory that draws its initial
 * state from a `structo::hw::hw_rng_ref` (see `hw/rng.hpp`).
 *
 * The generators themselves are reloco's (`reloco/random.hpp`, which also
 * has the unbiased range helpers `uniform_below`, `uniform_in`,
 * `uniform_unit` and `shuffle`); each class here derives from its reloco
 * counterpart and only adds `from_hw_rng`. A structo generator is usable
 * wherever the reloco one is.
 *
 * ## Why these three
 *
 * - `splitmix64` -- a single 64-bit-state generator with excellent
 *   avalanche behavior for *seed expansion*: every other generator in
 *   this file expands a single 64-bit seed into its (wider) internal
 *   state by drawing successive `splitmix64` outputs, the standard
 *   technique recommended by `xoshiro256ss`'s own reference
 *   implementation. Also usable standalone as a minimal, very fast
 *   generator when 64 bits of state is enough.
 * - `xoshiro256ss` (xoshiro256**) -- 256 bits of state, `2^256 - 1`
 *   period, passes every standard empirical randomness test suite
 *   (BigCrush, PractRand); the recommended general-purpose default in
 *   this file for anything that isn't latency- or memory-critical.
 * - `pcg32` (PCG-XSH-RR 64/32) -- 64 bits of state plus a 64-bit stream
 *   selector, 32-bit output; smaller and faster to seed than
 *   `xoshiro256ss`, and its stream parameter gives cheaply-constructed,
 *   statistically-independent *parallel* streams from unrelated seeds
 *   (e.g. one stream per CPU) without needing extra entropy per stream.
 *
 * None of these are cryptographically secure -- do not use them to
 * generate keys, nonces, or anything else a security boundary depends
 * on. They are meant for everything else a kernel/hypervisor needs
 * randomness for: scheduling jitter, ASLR-style slot selection, hash
 * table seeding, retry backoff, test-data generation, and similar.
 *
 * ## Seeding
 *
 * Every generator supports two equally-direct ways to seed it:
 *
 * - A fixed-seed constructor, entirely deterministic and reproducible
 *   (useful for tests and any scenario that explicitly wants
 *   repeatable output).
 * - `from_hw_rng(structo::hw::hw_rng_ref, ...)`, which draws the needed
 *   number of 64-bit words from a bound hardware RNG (see `hw/rng.hpp`)
 *   and returns `reloco::result<Self>`, propagating the first draw
 *   failure (e.g. `error::unsupported_operation` if the ref is unbound,
 *   or `error::try_again` if the hardware's retry budget was
 *   exhausted).
 *
 * @code
 * #include <structo/arch/x86/hw_rng.hpp>
 * #include <structo/prng.hpp>
 *
 * structo::arch::x86::rdrand_rng rd{};
 * structo::hw::hw_rng_ref hw(rd);
 *
 * auto rng = structo::prng::xoshiro256ss::from_hw_rng(hw);
 * if (rng) {
 *   std::uint64_t word = rng->next();
 *   // ...
 * }
 * @endcode
 */

#include <structo/hw/rng.hpp>

#include <reloco/array.hpp>
#include <reloco/expected.hpp>
#include <reloco/random.hpp>

#include <cstdint>

namespace structo::prng {

/** @brief `reloco::splitmix64` plus `from_hw_rng`. */
class splitmix64 : public reloco::splitmix64 {
public:
  using reloco::splitmix64::splitmix64;

  [[nodiscard]] static reloco::result<splitmix64>
  from_hw_rng(const hw::hw_rng_ref &hw, std::uint32_t max_retries = hw::hw_rng_ref::default_max_retries) noexcept {
    auto seed = hw.try_generate64(max_retries);
    if (!seed)
      return reloco::unexpected(seed.error());
    return splitmix64(seed.value());
  }
};

/** @brief `reloco::xoshiro256ss` plus `from_hw_rng`, which uses four hardware words as the state directly. */
class xoshiro256ss : public reloco::xoshiro256ss {
public:
  using reloco::xoshiro256ss::xoshiro256ss;

  [[nodiscard]] static reloco::result<xoshiro256ss>
  from_hw_rng(const hw::hw_rng_ref &hw, std::uint32_t max_retries = hw::hw_rng_ref::default_max_retries) noexcept {
    reloco::array<std::uint64_t, 4> words{};
    for (auto &word : words) {
      auto draw = hw.try_generate64(max_retries);
      if (!draw)
        return reloco::unexpected(draw.error());
      word = draw.value();
    }
    if ((words[0] | words[1] | words[2] | words[3]) == 0)
      words[0] = 1; // the all-zero state is a fixed point; a hardware source returning it is broken anyway
    return xoshiro256ss(reloco::xoshiro256ss::from_state(words));
  }

private:
  constexpr explicit xoshiro256ss(const reloco::xoshiro256ss &state) noexcept : reloco::xoshiro256ss(state) {}
};

/** @brief `reloco::pcg32` plus `from_hw_rng`, which draws both the seed and the stream selector. */
class pcg32 : public reloco::pcg32 {
public:
  using reloco::pcg32::pcg32;

  [[nodiscard]] static reloco::result<pcg32>
  from_hw_rng(const hw::hw_rng_ref &hw, std::uint32_t max_retries = hw::hw_rng_ref::default_max_retries) noexcept {
    auto seed = hw.try_generate64(max_retries);
    if (!seed)
      return reloco::unexpected(seed.error());
    auto sequence = hw.try_generate64(max_retries);
    if (!sequence)
      return reloco::unexpected(sequence.error());
    return pcg32(seed.value(), sequence.value());
  }
};

} // namespace structo::prng
