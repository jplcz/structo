// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file usb_hcd_env.hpp
 * @brief Platform layer shared by the generic USB host controller drivers (`ohci_hcd`, `ehci_hcd`,
 * `xhci_hcd`): the `Env` contract a board provides (MMIO registers, coherent DMA memory, a millisecond
 * delay), a RAII DMA block, and a fixed-size table that maps in-flight `usb_transfer`s to driver state.
 * C++20 only (empty otherwise).
 *
 * The controller drivers know *nothing* about the SoC: no addresses, no cache maintenance, no clocks and
 * no interrupt controller. Everything board specific goes through one `Env` class:
 *
 * @code
 * struct my_usb_env {
 *   // Reads/writes a 32-bit controller register. `offset` is a byte offset from the start of the
 *   // controller's MMIO window (for xHCI/EHCI: from the first capability register). The implementation
 *   // does the volatile access and any bus/endianness fix-up the SoC needs.
 *   std::uint32_t read32(std::size_t offset) noexcept;
 *   void write32(std::size_t offset, std::uint32_t value) noexcept;
 *
 *   // Allocates `size` bytes of ZEROED memory that the controller can DMA to and from, aligned to `align`
 *   // (a power of two, up to 4096) and physically contiguous. The memory must be coherent (uncached, or
 *   // the platform keeps it coherent): the drivers do not do cache maintenance. For OHCI/EHCI without
 *   // 64-bit support the memory must lie below 4 GiB. `phys` is the address the *controller* uses (the
 *   // bus address, after any IOMMU/offset). On failure return an empty buffer (virt == nullptr).
 *   structo::hw::usb_dma_buffer dma_alloc(std::size_t size, std::size_t align) noexcept;
 *   void dma_free(const structo::hw::usb_dma_buffer &buf) noexcept;
 *
 *   // Full memory barrier: called after descriptors are written and before the controller is told to
 *   // look at them (ring a doorbell, set a list pointer, ...), and after reading a completion flag
 *   // before reading the descriptor it covers.
 *   void barrier() noexcept;
 *
 *   // Waits `ms` milliseconds without blocking the CPU (used for the >= 50 ms port reset). Typically
 *   // `reloco::io::sleep_for(reactor, reloco::duration::from_millis(ms))` in a task, or a timer-interrupt driven
 * awaitable. reloco::local_task<void> delay_ms(unsigned ms) noexcept;
 * };
 * @endcode
 *
 * Driver conventions (all three controllers):
 * - `usb_host_traits<Driver>` is specialized, so `usb_host_controller_ref{driver}` works.
 * - `void irq() noexcept` (alias `poll()`): call it from the controller's interrupt handler *or*
 *   periodically from a polled loop (e.g. a reactor poller). It acknowledges the controller,
 *   completes finished transfers (`usb_transfer::complete`, which may resume a coroutine inline and may
 *   re-enter `submit()`/`cancel()`: update all driver state *before* completing) and reports
 *   port changes through `usb_port_status::changed`.
 * - `reloco::result<void> start() noexcept`: resets and starts the controller; call once before use.
 * - Register waits are bounded spin loops, never unbounded.
 * - The driver allocates its schedule memory with `dma_alloc` once in `start()` and each transfer's bounce
 *   buffer at `submit()`; the caller's `usb_transfer::buffer` need not be DMA-capable.
 */

#include <reloco/coroutine.hpp>
#include <reloco/detail/compat.hpp>

#if RELOCO_HAS_COROUTINES

#include <reloco/array.hpp>
#include <reloco/detail/assert.hpp>
#include <reloco/from_bytes.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>

#include "usb_host_controller_ref.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <utility>

namespace structo::hw {

/** @brief A block of DMA-able memory: CPU pointer + the address the controller uses. */
struct RELOCO_POINTER usb_dma_buffer {
  void *virt = nullptr;
  std::uint64_t phys = 0;
  std::size_t size = 0;

  [[nodiscard]] explicit operator bool() const noexcept { return virt != nullptr; }
};

namespace detail {

template <typename Env, typename = void> struct is_usb_hcd_env : std::false_type {};
template <typename Env>
struct is_usb_hcd_env<
    Env, std::void_t<decltype(std::declval<Env &>().read32(std::size_t{})),
                     decltype(std::declval<Env &>().write32(std::size_t{}, std::uint32_t{})),
                     decltype(std::declval<Env &>().dma_alloc(std::size_t{}, std::size_t{})),
                     decltype(std::declval<Env &>().dma_free(std::declval<const usb_dma_buffer &>())),
                     decltype(std::declval<Env &>().barrier()), decltype(std::declval<Env &>().delay_ms(0u))>>
    : std::true_type {};

} // namespace detail

/** @brief True if `Env` provides everything the generic USB host controller drivers need. */
template <typename Env> inline constexpr bool is_usb_hcd_env_v = detail::is_usb_hcd_env<Env>::value;

/** @brief Owning handle to zeroed DMA memory obtained from an `Env`; freed on destruction. */
template <typename Env> class RELOCO_POINTER usb_dma_block {
public:
  usb_dma_block() noexcept = default;
  usb_dma_block(const usb_dma_block &) = delete;
  usb_dma_block &operator=(const usb_dma_block &) = delete;
  usb_dma_block(usb_dma_block &&o) noexcept : env_(o.env_), buf_(o.buf_) { o.buf_ = {}; }
  usb_dma_block &operator=(usb_dma_block &&o) noexcept {
    if (this != &o) {
      reset();
      env_ = o.env_;
      buf_ = o.buf_;
      o.buf_ = {};
    }
    return *this;
  }
  ~usb_dma_block() { reset(); }

  /** @brief Allocates `size` zeroed bytes aligned to `align`; false on failure (the block stays empty). */
  [[nodiscard]] bool allocate(Env &env RELOCO_LIFETIME_CAPTURE_BY_THIS, std::size_t size, std::size_t align) noexcept {
    reset();
    usb_dma_buffer b = env.dma_alloc(size, align);
    if (b.virt == nullptr)
      return false;
    b.size = size;
    env_ = env;
    buf_ = b;
    for (auto &byte : as_span())
      byte = 0;
    return true;
  }

  void reset() noexcept {
    if (buf_.virt && env_)
      env_->dma_free(buf_);
    env_.reset();
    buf_ = {};
  }

  [[nodiscard]] explicit operator bool() const noexcept { return buf_.virt != nullptr; }
  [[nodiscard]] void *virt() const & noexcept RELOCO_LIFETIMEBOUND { return buf_.virt; }

  [[nodiscard]] void *virt() const && = delete;
  /** @brief The whole block as a byte span (empty if unallocated). */
  [[nodiscard]] reloco::span<std::uint8_t> as_span() const & noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_UNSAFE("buf_ is size bytes Env::dma_alloc gave this block, which owns them until reset()") {
      return reloco::span<std::uint8_t>(static_cast<std::uint8_t *>(buf_.virt), buf_.size);
    }
  }

  [[nodiscard]] reloco::span<std::uint8_t> as_span() const && = delete;
  /** @brief Copies `src` into the block at `offset` (bounds-checked). */
  void copy_in(std::size_t offset, reloco::span<const std::uint8_t> src) const noexcept {
    if (src.empty())
      return;
    as_span().subspan(offset, src.size()).copy_from(src);
  }
  /** @brief Copies `dst.size()` bytes starting at `offset` out of the block (bounds-checked). */
  void copy_out(std::size_t offset, reloco::span<std::uint8_t> dst) const noexcept {
    if (dst.empty())
      return;
    dst.copy_from(reloco::span<const std::uint8_t>(as_span()).subspan(offset, dst.size()));
  }
  [[nodiscard]] std::uint64_t phys() const noexcept { return buf_.phys; }
  [[nodiscard]] std::size_t size() const noexcept { return buf_.size; }
  /** @brief Bus address of byte `offset` into the block. */
  [[nodiscard]] std::uint64_t phys_at(std::size_t offset) const noexcept { return buf_.phys + offset; }
  /** @brief The hardware structure at byte `offset` (bounds- and alignment-checked). The controller writes this
   * memory too, so every bit pattern must be a `T` (zerocopy's `FromBytes`). */
  template <typename T> [[nodiscard]] T &at(std::size_t offset = 0) const & noexcept RELOCO_LIFETIMEBOUND {
    static_assert(reloco::is_from_bytes_v<T>, "the controller may leave any bit pattern in a DMA structure");
    const reloco::span<std::uint8_t> place = as_span().subspan(offset, sizeof(T));
    RELOCO_ASSERT(reinterpret_cast<std::uintptr_t>(place.data()) % alignof(T) == 0,
                  "usb_dma_block::at: offset is not aligned for T");
    RELOCO_UNSAFE("place is sizeof(T) bytes of this block, aligned for T (checked above), and every pattern is a T; "
                  "the reference borrows the block") {
      return *reinterpret_cast<T *>(place.data());
    }
  }

private:
  reloco::optional<Env &> env_{};
  usb_dma_buffer buf_{};
};

/**
 * @brief A driver's registration of one in-flight `usb_transfer` (Rust: a `NonNull<UsbTransfer>` kept under an
 * invariant). A transfer stays alive while registered: its owner (`transfer_awaiter`) cancels it before it is
 * destroyed, and the driver's cancel() clears the registration. `transfer()` is the one place that relies on it.
 */
class registered_transfer {
public:
  [[nodiscard]] bool busy() const noexcept { return xfer_ != nullptr; }
  [[nodiscard]] bool holds(const usb_transfer &t) const noexcept { return xfer_ == &t; }

  /** @brief The registered transfer (the registration must be busy). */
  [[nodiscard]] usb_transfer &transfer() const noexcept {
    RELOCO_ASSERT(xfer_ != nullptr, "registered_transfer: nothing is registered");
    RELOCO_UNSAFE("a registered transfer outlives its registration: it is cancelled, which clears it, before it is "
                  "destroyed") {
      return *xfer_;
    }
  }

  /** @brief Registers @p t, which submit() received: the registration lasts until clear(). */
  void bind(usb_transfer &t RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept { xfer_ = &t; }
  void clear() noexcept { xfer_ = nullptr; }

private:
  usb_transfer *xfer_ = nullptr;
};

/**
 * @brief Fixed-capacity table associating each in-flight `usb_transfer` with driver state `State`
 * (default-constructible). `acquire` fails (returns nullptr) when all `N` slots are busy; the driver then
 * returns `error::try_again`-like failure from `submit()`.
 */
template <typename State, std::size_t N> class usb_transfer_table {
public:
  /** @brief One registration: a transfer in flight and the driver's state for it. */
  struct slot : registered_transfer {
    State st{};

    /** @brief Frees the slot (the state is reset). A slot method, not the table's: releasing one slot borrows only
     * it (Rust rejects `table.release(&mut table[i])`). */
    void release() noexcept {
      clear();
      st = State{};
    }
  };

  [[nodiscard]] static constexpr std::size_t capacity() noexcept { return N; }

  /** @brief Claims a free slot for `t` with default-initialized state; nullptr if the table is full. */
  [[nodiscard]] reloco::optional<slot &>
  acquire(usb_transfer &t RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY_THIS) & noexcept RELOCO_LIFETIMEBOUND {
    for (auto &s : slots_) {
      if (!s.busy()) {
        s.bind(t);
        s.st = State{};
        return s;
      }
    }
    return reloco::nullopt;
  }

  [[nodiscard]] reloco::optional<slot &> find(const usb_transfer &t) & noexcept RELOCO_LIFETIMEBOUND {
    for (auto &s : slots_)
      if (s.holds(t))
        return s;
    return reloco::nullopt;
  }

  [[nodiscard]] slot &operator[](std::size_t i) & noexcept RELOCO_LIFETIMEBOUND { return slots_[i]; }
  [[nodiscard]] const slot &operator[](std::size_t i) const & noexcept RELOCO_LIFETIMEBOUND { return slots_[i]; }
  [[nodiscard]] std::size_t in_use() const noexcept {
    std::size_t n = 0;
    for (const auto &s : slots_)
      n += s.busy();
    return n;
  }

private:
  reloco::array<slot, N> slots_{};
};

} // namespace structo::hw

#endif // RELOCO_HAS_COROUTINES
