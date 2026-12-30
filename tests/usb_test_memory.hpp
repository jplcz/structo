// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

// DMA memory of the simulated USB controllers: a 1 MiB arena behind phys = 0x1000 + offset. Every block is tracked, and
// a controller model accesses memory only through window(), which counts a violation for anything outside a live block
// (use-after-free detector).

#include "test_cell.hpp"

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/span.hpp>

#include <structo/hw/usb_hcd_env.hpp>

#include <cstddef>
#include <cstdint>

#if RELOCO_HAS_COROUTINES

namespace usb_sim {

struct test_memory {
  static constexpr std::size_t arena_size = 1u << 20;
  static constexpr std::uint32_t base_phys = 0x1000;

  struct block {
    std::size_t off = 0;
    std::size_t len = 0;
    bool live = false;
  };

  struct alignas(4096) storage {
    reloco::array<std::uint8_t, arena_size> bytes{};
  };
  const test_cell<storage> arena{};
  const test_cell<reloco::array<std::uint8_t, 4096>> junk{};
  reloco::ref_cell<reloco::array<block, 128>> blocks{}; // shared (`&self` env): the HCD and its DMA blocks
  reloco::cell<unsigned> violations{0};
  reloco::cell<unsigned> delay_total_ms{0};
  reloco::cell<bool> fail_alloc{false};

  structo::hw::usb_dma_buffer dma_alloc(std::size_t size, std::size_t align) const noexcept {
    if (size == 0 || fail_alloc.get())
      return {};
    std::size_t cand = 0;
    for (;;) {
      cand = reloco::saturating_next_multiple_of(cand, align);
      if (reloco::saturating_sum(cand, size) > arena_size)
        return {};
      std::size_t bump = 0;
      bool clash = false;
      const auto held = blocks.borrow();
      for (const block &b : *held) {
        if (b.live && cand < reloco::saturating_sum(b.off, b.len) && b.off < reloco::saturating_sum(cand, size)) {
          clash = true;
          bump = std::max(bump, reloco::saturating_sum(b.off, b.len));
        }
      }
      if (!clash)
        break;
      cand = bump;
    }
    const auto held = blocks.borrow_mut();
    for (block &b : *held) {
      if (!b.live) {
        b = block{cand, size, true};
        reloco::span<std::uint8_t> s = arena->bytes.as_span().subspan(cand, size);
        for (std::size_t i = 0; i < size; ++i)
          s[i] = 0;
        RELOCO_UNSAFE("the block is inside the arena, which outlives the driver") {
          return structo::hw::usb_dma_buffer{s.data(), base_phys + cand, size};
        }
      }
    }
    return {};
  }

  void dma_free(const structo::hw::usb_dma_buffer &buf) const noexcept {
    const std::size_t off = static_cast<std::size_t>(buf.phys - base_phys);
    const auto held = blocks.borrow_mut();
    for (block &b : *held) {
      if (b.live && b.off == off) {
        b.live = false;
        reloco::span<std::uint8_t> s = arena->bytes.as_span().subspan(b.off, b.len);
        for (std::size_t i = 0; i < b.len; ++i)
          s[i] = 0xDD;
        return;
      }
    }
    violations.set(violations.get() + 1);
  }

  [[nodiscard]] std::size_t live_blocks() const noexcept {
    std::size_t n = 0;
    const auto held = blocks.borrow();
    for (const block &b : *held)
      n += b.live ? 1u : 0u;
    return n;
  }

  // Bytes [phys, phys + len) as the controller sees them.
  reloco::span<std::uint8_t> window(std::uint32_t phys, std::size_t len) const noexcept {
    if (phys >= base_phys) {
      const std::size_t off = phys - base_phys;
      const auto held = blocks.borrow();
      for (const block &b : *held)
        if (b.live && off >= b.off && reloco::saturating_sum(off, len) <= reloco::saturating_sum(b.off, b.len))
          return arena->bytes.as_span().subspan(off, len);
    }
    violations.set(violations.get() + 1);
    return junk->as_span().subspan(0, len < junk->size() ? len : junk->size());
  }
};

} // namespace usb_sim

#endif // RELOCO_HAS_COROUTINES
