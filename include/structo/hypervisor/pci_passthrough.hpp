// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file pci_passthrough.hpp
 * @brief `structo::hypervisor::passthrough_function` and `passthrough_msix`: gives a PCI function to a guest.
 *
 * The guest gets the function's memory BARs directly, through its second stage of translation, and the function
 * reaches the guest's memory through an IOMMU (`structo::iommu`). What stays with the hypervisor is what these classes
 * emulate when the guest's accesses trap:
 *
 * - **Configuration space**: the guest places the BARs in *its* address space; it sees the capabilities that are safe
 *   to use and none of the others.
 * - **MSI and MSI-X**: the guest says which of its interrupts the function raises; the hypervisor has the function
 *   raise one of the host's, and injects the guest's when it arrives.
 *
 * What a hypervisor does with them:
 *
 * @code
 * passthrough_function fn(config, device); // from pci::enumerate
 * RELOCO_RETURN_IF_ERROR(fn.reset(env));
 * // All guest memory at the guest's physical addresses, in tables the vCPUs may use as well:
 * RELOCO_RETURN_IF_ERROR(structo::iommu::map(iommu, guest_table, guest_phys, host_phys, size, access::read_write));
 * RELOCO_RETURN_IF_ERROR(iommu.attach(device.where.requester_id(), guest_table.domain()));
 *
 * // On a trap in the guest's configuration space (its ECAM window, or ports 0xCF8 and 0xCFC):
 * RELOCO_ASSIGN_OR_RETURN(const passthrough_change changed, fn.write(offset, size, value));
 * if (changed == passthrough_change::memory)
 *   ...; // Map or unmap each fn.bar(i) in the second stage.
 * if (changed == passthrough_change::interrupts)
 *   ...; // Look at fn.guest_msi() and fn.guest_msix(); see enable_msi() and passthrough_msix.
 * @endcode
 *
 * Mind that
 * - all functions an IOMMU cannot tell apart, or that can reach each other below a bridge without access control
 *   services, must go to the same guest;
 * - a BAR smaller than a page shares its page with others: trap it, and forward only what is inside;
 * - INTx, I/O port BARs, the expansion ROM and extended capabilities are not passed on.
 */

#include <structo/io_address.hpp>
#include <structo/io_space_ref.hpp>
#include <structo/pci/enumerate.hpp>
#include <structo/pci/function.hpp>

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::hypervisor {

/** @brief What the hypervisor has to look at after a guest's write. */
enum class passthrough_change : std::uint8_t { none, memory, interrupts };

/** @brief A BAR as the guest and the host see it. */
struct passthrough_bar {
  bool enabled = false; ///< The guest turned memory decoding on: map the BAR.
  std::uint64_t guest_address = 0;
  std::uint64_t host_address = 0; ///< For the CPU.
  std::uint64_t size = 0;         ///< 0 if there is no such BAR.
};

/** @brief The MSI the guest wants. */
struct passthrough_msi {
  pci::msi_message message{};
  std::uint8_t vectors_log2 = 0; ///< The low bits of the data are the number of the vector.
};

class RELOCO_POINTER passthrough_function {
public:
  /** @param device As found by `pci::scan()`, with addresses from `pci::assign_resources()`. */
  passthrough_function(pci::config_ref config RELOCO_LIFETIMEBOUND, const pci::device &device) noexcept
      : function_(config, device.where) {
    for (std::size_t i = 0; i < bars_.size(); ++i) {
      const pci::device_bar &from = device.bars[i];
      if (from.decoded.kind == pci::bar_kind::memory32 || from.decoded.kind == pci::bar_kind::memory64)
        bars_[i] = {from.decoded, from.cpu_address, 0};
    }
  }

  /**
   * @brief Prepares the function for a guest: no DMA, no interrupts, and the guest's view as after a reset. Call it
   * before anything else and whenever the guest is reset; `reset()` does it as well.
   */
  [[nodiscard]] reloco::result<void> start() noexcept {
    RELOCO_RETURN_IF_ERROR(function_.set_command(pci::command::memory_space | pci::command::interrupt_disable,
                                                 pci::command::bus_master | pci::command::io_space));
    RELOCO_ASSIGN_OR_RETURN(msi_, function_.find_msi());
    RELOCO_ASSIGN_OR_RETURN(msix_, function_.find_msix());
    if (msi_)
      RELOCO_RETURN_IF_ERROR(function_.disable_msi(*msi_));
    if (msix_)
      RELOCO_RETURN_IF_ERROR(function_.disable_msix(*msix_));
    command_ = 0;
    line_ = 0;
    msi_control_ = 0;
    msi_message_ = {};
    msix_control_ = 0;
    for (window &w : bars_)
      w.guest_address = 0;
    return find_capabilities();
  }

  /**
   * @brief Resets the function (a PCI Express function level reset), so that nothing of its last user is left, and
   * calls `start()`. `error::unsupported_operation` if it cannot be reset like this. @p env has `now_ms()` and
   * `relax()`.
   */
  template <typename Env> [[nodiscard]] reloco::result<void> reset(const Env &env) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const auto express, function_.find_capability(pci::capability::pci_express));
    if (!express)
      return reloco::unexpected(reloco::error::unsupported_operation);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t able, function_.read<std::uint32_t>(*express + 4u));
    if ((able & function_level_reset) == 0)
      return reloco::unexpected(reloco::error::unsupported_operation);
    RELOCO_RETURN_IF_ERROR(function_.set_command(0, pci::command::bus_master));
    // Let the DMA under way finish, but not for ever.
    for (const std::uint64_t start = env.now_ms(); env.now_ms() - start < 100; env.relax()) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint16_t status, function_.read<std::uint16_t>(*express + 10u));
      if ((status & (1u << 5)) == 0)
        break;
    }
    RELOCO_ASSIGN_OR_RETURN(const std::uint16_t control, function_.read<std::uint16_t>(*express + 8u));
    RELOCO_RETURN_IF_ERROR(function_.write(*express + 8u, static_cast<std::uint16_t>((control & 0x7FFF) | (1u << 15))));
    // It must not be touched for 100 ms, and answers within a second.
    for (const std::uint64_t start = env.now_ms(); env.now_ms() - start <= 100;)
      env.relax();
    for (const std::uint64_t start = env.now_ms();; env.relax()) {
      const bool late = env.now_ms() - start > 1000;
      RELOCO_ASSIGN_OR_RETURN(const bool present, function_.present());
      if (present)
        break;
      if (late)
        return reloco::unexpected(reloco::error::timed_out);
    }
    RELOCO_RETURN_IF_ERROR(function_.write(*express + 8u, control));
    for (unsigned i = 0; i < bars_.size(); ++i)
      if (bars_[i].decoded.size != 0)
        RELOCO_RETURN_IF_ERROR(function_.write_bar(i, bars_[i].decoded, bars_[i].decoded.address));
    return start();
  }

  /** @brief The guest reads @p size (1, 2 or 4) bytes at @p offset of the configuration space. */
  [[nodiscard]] reloco::result<std::uint32_t> read(std::uint32_t offset, std::uint32_t size) const noexcept {
    RELOCO_RETURN_IF_ERROR(check(offset, size));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t word, read_word(offset & ~3u));
    return (word >> ((offset & 3) * 8)) & mask_of(size);
  }

  /** @brief The guest writes @p size (1, 2 or 4) bytes at @p offset of the configuration space. */
  [[nodiscard]] reloco::result<passthrough_change> write(std::uint32_t offset, std::uint32_t size,
                                                         std::uint32_t value) noexcept {
    RELOCO_RETURN_IF_ERROR(check(offset, size));
    const std::uint32_t shift = (offset & 3) * 8, mask = mask_of(size) << shift;
    return write_word(offset & ~3u, (value << shift) & mask, mask);
  }

  [[nodiscard]] passthrough_bar bar(std::size_t index) const noexcept {
    const window &w = bars_[index];
    return {w.decoded.size != 0 && (command_ & pci::command::memory_space) != 0, w.guest_address, w.host_address,
            w.decoded.size};
  }

  /** @brief The MSI the guest enabled, or nothing. */
  [[nodiscard]] reloco::optional<passthrough_msi> guest_msi() const noexcept {
    if ((msi_control_ & 1) == 0)
      return reloco::nullopt;
    return passthrough_msi{msi_message_, static_cast<std::uint8_t>((msi_control_ >> 4) & 7)};
  }
  /** @brief Has the function send @p host_message, plus the number of the vector, for the MSI the guest enabled. */
  [[nodiscard]] reloco::result<void> enable_msi(const pci::msi_message &host_message) const noexcept {
    const reloco::optional<passthrough_msi> wanted = guest_msi();
    if (!wanted || !msi_)
      return reloco::unexpected(reloco::error::invalid_state);
    return function_.enable_msi(*msi_, host_message, wanted->vectors_log2);
  }
  [[nodiscard]] reloco::result<void> disable_msi() const noexcept {
    return msi_ ? function_.disable_msi(*msi_) : reloco::result<void>{};
  }

  /** @brief The MSI-X capability, for `passthrough_msix`. */
  [[nodiscard]] reloco::optional<pci::msix_info> msix() const noexcept { return msix_; }
  /** @brief Whether the guest turned MSI-X on and does not mask all of it. */
  [[nodiscard]] bool guest_msix() const noexcept { return (msix_control_ & 0xC000) == 0x8000; }
  /** @brief Turns the function's MSI-X on or off, to follow `guest_msix()`. */
  [[nodiscard]] reloco::result<void> set_msix(bool on) const noexcept {
    if (!msix_)
      return reloco::unexpected(reloco::error::invalid_state);
    return on ? function_.enable_msix(*msix_) : function_.disable_msix(*msix_);
  }

private:
  static constexpr std::uint32_t function_level_reset = 1u << 28;
  /// Command bits the guest can set and read back.
  static constexpr std::uint32_t command_bits =
      pci::command::memory_space | pci::command::bus_master | pci::command::interrupt_disable | (1u << 6) | (1u << 8);
  static constexpr std::uint8_t end_of_list = 0;

  struct window {
    pci::bar decoded{};
    std::uint64_t host_address = 0;
    std::uint64_t guest_address = 0;
  };
  /** A capability the guest sees. */
  struct shown {
    std::uint8_t offset = 0;
    std::uint8_t id = 0;
    std::uint8_t size = 0;
    std::uint8_t next = end_of_list;
  };

  [[nodiscard]] static constexpr std::uint32_t mask_of(std::uint32_t size) noexcept {
    return size == 4 ? 0xFFFF'FFFFu : (1u << (size * 8)) - 1;
  }
  [[nodiscard]] static reloco::result<void> check(std::uint32_t offset, std::uint32_t size) noexcept {
    if ((size != 1 && size != 2 && size != 4) || offset % size != 0 || offset >= 0x1000)
      return reloco::unexpected(reloco::error::invalid_argument);
    return {};
  }

  [[nodiscard]] reloco::result<void> find_capabilities() noexcept {
    capabilities_ = {};
    RELOCO_ASSIGN_OR_RETURN(const std::uint16_t status, function_.read<std::uint16_t>(pci::reg::status));
    if ((status & (1u << 4)) == 0)
      return {};
    std::size_t count = 0;
    RELOCO_ASSIGN_OR_RETURN(std::uint8_t at, function_.read<std::uint8_t>(pci::reg::capabilities));
    for (int i = 0; i < 48 && (at & 0xFC) >= 0x40 && count < capabilities_.size(); ++i) {
      at &= 0xFC;
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t head, function_.read<std::uint32_t>(at));
      const std::uint8_t size = size_of(head);
      if (size != 0) {
        if (count != 0)
          capabilities_[count - 1].next = at;
        capabilities_[count++] = {at, static_cast<std::uint8_t>(head), size, end_of_list};
      }
      at = static_cast<std::uint8_t>(head >> 8);
    }
    return {};
  }

  /** The size of the capability that starts with @p head, or 0 for one the guest must not see. */
  [[nodiscard]] static constexpr std::uint8_t size_of(std::uint32_t head) noexcept {
    switch (head & 0xFF) {
    case pci::capability::power_management:
      return 8;
    case pci::capability::msi:
      return (head & (1u << 23)) != 0 ? 16 : 12;
    case pci::capability::msi_x:
      return 12;
    case pci::capability::pci_express:
      return ((head >> 16) & 15) >= 2 ? 60 : 20;
    case pci::capability::vendor_specific:
      return static_cast<std::uint8_t>((head >> 16) & 0xFC);
    default:
      return 0;
    }
  }

  [[nodiscard]] reloco::optional<shown> capability_at(std::uint32_t offset) const noexcept {
    for (const shown &c : capabilities_)
      if (c.size != 0 && offset >= c.offset && offset < std::uint32_t{c.offset} + c.size)
        return c;
    return reloco::nullopt;
  }

  /** The BAR register at @p offset: which BAR, and whether it is its upper half. */
  struct bar_half {
    std::size_t index = 0;
    bool upper = false;
  };
  [[nodiscard]] reloco::optional<bar_half> bar_at(std::uint32_t offset) const noexcept {
    const std::size_t i = (offset - pci::reg::bar0) / 4;
    if (bars_[i].decoded.size != 0)
      return bar_half{i, false};
    if (i != 0 && bars_[i - 1].decoded.kind == pci::bar_kind::memory64)
      return bar_half{i - 1, true};
    return reloco::nullopt;
  }

  [[nodiscard]] reloco::result<std::uint32_t> read_word(std::uint32_t offset) const noexcept {
    if (offset >= 0x100)
      return std::uint32_t{0}; // The end of the list of extended capabilities.
    if (offset >= pci::reg::bar0 && offset < pci::reg::bar0 + 24) {
      const reloco::optional<bar_half> b = bar_at(offset);
      if (!b)
        return std::uint32_t{0};
      const window &w = bars_[b->index];
      if (b->upper)
        return static_cast<std::uint32_t>(w.guest_address >> 32);
      return static_cast<std::uint32_t>(w.guest_address) | (w.decoded.kind == pci::bar_kind::memory64 ? 4u : 0u) |
             (w.decoded.prefetchable ? 8u : 0u);
    }
    switch (offset) {
    case pci::reg::vendor_id:
    case pci::reg::class_revision:
    case pci::reg::subsystem_vendor_id:
      return function_.read<std::uint32_t>(offset);
    case pci::reg::command: {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, function_.read<std::uint32_t>(offset));
      return (v & 0xFFE7'0000u) | (capabilities_[0].size != 0 ? 1u << 20 : 0u) | command_;
    }
    case 0x0C: { // One function, no self-test.
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, function_.read<std::uint32_t>(offset));
      return v & 0x007F'FFFFu;
    }
    case pci::reg::capabilities:
      return std::uint32_t{capabilities_[0].offset};
    case pci::reg::interrupt_line: // No interrupt pin.
      return std::uint32_t{line_};
    default:
      break;
    }
    const reloco::optional<shown> c = capability_at(offset);
    if (!c)
      return std::uint32_t{0};
    const std::uint32_t inside = offset - c->offset;
    if (c->id == pci::capability::msi && inside != 0)
      return read_msi(*c, inside);
    RELOCO_ASSIGN_OR_RETURN(std::uint32_t v, function_.read<std::uint32_t>(offset));
    if (inside == 0) {
      v = (v & ~0xFF00u) | (std::uint32_t{c->next} << 8);
      if (c->id == pci::capability::msi)
        v = (v & 0x008E'FFFFu) | (msi_control_ << 16); // Without masks for single vectors.
      else if (c->id == pci::capability::msi_x)
        v = (v & 0x3FFF'FFFFu) | (msix_control_ << 16);
    } else if (inside == 4 && c->id == pci::capability::pci_express) {
      v &= ~function_level_reset;
    }
    return v;
  }

  [[nodiscard]] std::uint32_t read_msi(const shown &c, std::uint32_t inside) const noexcept {
    if (inside == 4)
      return static_cast<std::uint32_t>(msi_message_.address);
    if (inside == 8 && c.size == 16)
      return static_cast<std::uint32_t>(msi_message_.address >> 32);
    return msi_message_.data;
  }

  [[nodiscard]] reloco::result<passthrough_change> write_word(std::uint32_t offset, std::uint32_t value,
                                                              std::uint32_t mask) noexcept {
    const auto merge = [value, mask](std::uint32_t old) { return (old & ~mask) | value; };
    if (offset >= 0x100)
      return passthrough_change::none;
    if (offset == pci::reg::command) {
      const std::uint32_t before = command_;
      command_ = merge(command_) & command_bits; // The status half cannot be cleared.
      const std::uint16_t master = command_ & pci::command::bus_master;
      RELOCO_RETURN_IF_ERROR(function_.set_command(master, master ^ pci::command::bus_master));
      return ((before ^ command_) & pci::command::memory_space) != 0 ? passthrough_change::memory
                                                                     : passthrough_change::none;
    }
    if (offset >= pci::reg::bar0 && offset < pci::reg::bar0 + 24) {
      const reloco::optional<bar_half> b = bar_at(offset);
      if (!b)
        return passthrough_change::none;
      window &w = bars_[b->index];
      const std::uint64_t before = w.guest_address;
      std::uint64_t next =
          b->upper ? (before & 0xFFFF'FFFFu) | (std::uint64_t{merge(static_cast<std::uint32_t>(before >> 32))} << 32)
                   : (before & ~std::uint64_t{0xFFFF'FFFFu}) | merge(static_cast<std::uint32_t>(before));
      next &= ~(w.decoded.size - 1);
      w.guest_address = next;
      return next != before && (command_ & pci::command::memory_space) != 0 ? passthrough_change::memory
                                                                            : passthrough_change::none;
    }
    if (offset == pci::reg::interrupt_line) {
      line_ = static_cast<std::uint8_t>(merge(line_));
      return passthrough_change::none;
    }
    const reloco::optional<shown> c = capability_at(offset);
    if (!c)
      return passthrough_change::none;
    const std::uint32_t inside = offset - c->offset;
    switch (c->id) {
    case pci::capability::msi:
      return write_msi(*c, inside, value, mask);
    case pci::capability::msi_x: {
      if (inside != 0)
        return passthrough_change::none;
      const std::uint32_t before = msix_control_;
      msix_control_ = (merge(before << 16) >> 16) & 0xC000;
      return before != msix_control_ ? passthrough_change::interrupts : passthrough_change::none;
    }
    case pci::capability::vendor_specific:
      if (inside != 0 || (mask & 0xFFFF'0000u) != 0) {
        RELOCO_RETURN_IF_ERROR(write_through(offset, value, mask));
      }
      return passthrough_change::none;
    default: // Power and link management are the host's.
      return passthrough_change::none;
    }
  }

  [[nodiscard]] reloco::result<passthrough_change> write_msi(const shown &c, std::uint32_t inside, std::uint32_t value,
                                                             std::uint32_t mask) noexcept {
    const auto merge = [value, mask](std::uint32_t old) { return (old & ~mask) | value; };
    const passthrough_msi before{msi_message_, 0};
    const std::uint32_t control = msi_control_;
    if (inside == 0) {
      const std::uint32_t most = msi_ ? msi_->vectors_log2 : 0u;
      const std::uint32_t next = merge(control << 16) >> 16;
      const std::uint32_t vectors = (next >> 4) & 7;
      msi_control_ = (next & 1) | ((vectors < most ? vectors : most) << 4);
    } else if (inside == 4) {
      msi_message_.address = (msi_message_.address & ~std::uint64_t{0xFFFF'FFFFu}) | (merge(read_msi(c, inside)) & ~3u);
    } else if (inside == 8 && c.size == 16) {
      msi_message_.address = (msi_message_.address & 0xFFFF'FFFFu) | (std::uint64_t{merge(read_msi(c, inside))} << 32);
    } else {
      msi_message_.data = merge(msi_message_.data) & 0xFFFF;
    }
    // While it is off, the guest may still be filling it in.
    const bool on = ((control | msi_control_) & 1) != 0;
    const bool changed = control != msi_control_ || before.message.address != msi_message_.address ||
                         before.message.data != msi_message_.data;
    return on && changed ? passthrough_change::interrupts : passthrough_change::none;
  }

  /** Writes the bytes selected by @p mask, which are the 1, 2 or 4 of one access. */
  [[nodiscard]] reloco::result<void> write_through(std::uint32_t offset, std::uint32_t value,
                                                   std::uint32_t mask) const noexcept {
    std::uint32_t shift = 0;
    while (((mask >> shift) & 0xFF) == 0)
      shift += 8;
    const std::uint32_t at = offset + shift / 8;
    switch (mask >> shift) {
    case 0xFF:
      return function_.write(at, static_cast<std::uint8_t>(value >> shift));
    case 0xFFFF:
      return function_.write(at, static_cast<std::uint16_t>(value >> shift));
    default:
      return function_.write(at, value);
    }
  }

  pci::function function_;
  reloco::array<window, 6> bars_{};
  reloco::array<shown, 16> capabilities_{};
  reloco::optional<pci::msi_info> msi_{};
  reloco::optional<pci::msix_info> msix_{};
  std::uint32_t command_ = 0;
  std::uint32_t msi_control_ = 0;  ///< Enable and number of vectors, as in the capability.
  std::uint32_t msix_control_ = 0; ///< Enable and mask, as in the capability.
  pci::msi_message msi_message_{};
  std::uint8_t line_ = 0;
};

/** @brief One MSI-X vector as the guest set it. */
struct passthrough_vector {
  pci::msi_message message{};
  bool masked = true;
};

/**
 * @brief The pages of a BAR that hold the MSI-X table. They must trap instead of being mapped: the guest gets a table
 * of its own in @p vectors, and the function's table holds the host's interrupts.
 */
template <typename Space = device_io_space> class RELOCO_POINTER passthrough_msix {
public:
  /**
   * @param bar The host's mapping of the BAR `info.table_bar`. @param vectors At least `info.vectors` of them.
   * Leaves all vectors of the function masked.
   */
  [[nodiscard]] static reloco::result<passthrough_msix>
  try_create(io_space_ref<Space> bar RELOCO_LIFETIMEBOUND, const pci::msix_info &info,
             reloco::span<passthrough_vector> vectors RELOCO_LIFETIMEBOUND) noexcept {
    if (vectors.size() < info.vectors)
      return reloco::unexpected(reloco::error::invalid_argument);
    passthrough_msix m(bar, info, vectors.first(info.vectors));
    RELOCO_RETURN_IF_ERROR(m.reset());
    return m;
  }

  /** @brief Forgets what the guest set and masks all vectors. */
  [[nodiscard]] reloco::result<void> reset() noexcept {
    for (std::uint16_t i = 0; i < vectors_.size(); ++i) {
      vectors_[i] = {};
      RELOCO_RETURN_IF_ERROR(host_.set_masked(i, true));
    }
    return {};
  }

  /** @brief The part of the BAR that must trap, in whole 4 KiB pages. */
  [[nodiscard]] std::uint64_t trap_offset() const noexcept { return table_ & ~std::uint64_t{0xFFF}; }
  [[nodiscard]] std::uint64_t trap_size() const noexcept {
    return ((table_ + vectors_.size() * 16 + 0xFFF) & ~std::uint64_t{0xFFF}) - trap_offset();
  }

  /** @brief The guest reads @p size (4 or 8; next to the table also 1 or 2) bytes at @p offset of the BAR. */
  [[nodiscard]] reloco::result<std::uint64_t> read(std::uint64_t offset, std::uint32_t size) const noexcept {
    if (!in_table(offset, size))
      return pass_read(offset, size);
    RELOCO_RETURN_IF_ERROR(check(offset, size));
    const std::uint64_t low = word(offset - table_);
    return size == 4 ? low : low | (std::uint64_t{word(offset - table_ + 4)} << 32);
  }

  /**
   * @brief The guest writes @p size bytes at @p offset of the BAR. Returns the vector that changed, if one did: look at
   * `guest()` and call `set_host()` or `mask_host()`.
   */
  [[nodiscard]] reloco::result<reloco::optional<std::uint16_t>> write(std::uint64_t offset, std::uint32_t size,
                                                                      std::uint64_t value) noexcept {
    if (!in_table(offset, size)) {
      RELOCO_RETURN_IF_ERROR(pass_write(offset, size, value));
      return reloco::optional<std::uint16_t>{};
    }
    RELOCO_RETURN_IF_ERROR(check(offset, size));
    const std::uint64_t at = offset - table_;
    const auto index = static_cast<std::uint16_t>(at / 16);
    const passthrough_vector before = vectors_[index];
    set_word(at, static_cast<std::uint32_t>(value));
    if (size == 8)
      set_word(at + 4, static_cast<std::uint32_t>(value >> 32));
    const passthrough_vector &now = vectors_[index];
    // A masked vector is still being filled in.
    if (before.masked && now.masked)
      return reloco::optional<std::uint16_t>{};
    const bool changed = before.masked != now.masked || before.message.address != now.message.address ||
                         before.message.data != now.message.data;
    return changed ? reloco::optional<std::uint16_t>(index) : reloco::optional<std::uint16_t>{};
  }

  [[nodiscard]] std::uint16_t vectors() const noexcept { return static_cast<std::uint16_t>(vectors_.size()); }
  [[nodiscard]] const passthrough_vector &guest(std::uint16_t vector) const & noexcept RELOCO_LIFETIMEBOUND {
    return vectors_[vector];
  }
  [[nodiscard]] const passthrough_vector &guest(std::uint16_t) const && = delete;

  /** @brief Has the function send @p message for @p vector, and unmasks it. */
  [[nodiscard]] reloco::result<void> set_host(std::uint16_t vector, const pci::msi_message &message) const noexcept {
    return host_.set(vector, message);
  }
  [[nodiscard]] reloco::result<void> mask_host(std::uint16_t vector) const noexcept {
    return host_.set_masked(vector, true);
  }

private:
  passthrough_msix(io_space_ref<Space> bar RELOCO_LIFETIMEBOUND, const pci::msix_info &info,
                   reloco::span<passthrough_vector> vectors RELOCO_LIFETIMEBOUND) noexcept
      : bar_(bar), host_(bar, info.table_offset, info.vectors), table_(info.table_offset), vectors_(vectors) {}

  [[nodiscard]] bool in_table(std::uint64_t offset, std::uint32_t size) const noexcept {
    return reloco::saturating_sum(offset, size) > table_ && offset < table_ + vectors_.size() * 16;
  }
  [[nodiscard]] static reloco::result<void> check(std::uint64_t offset, std::uint32_t size) noexcept {
    if ((size != 4 && size != 8) || offset % size != 0)
      return reloco::unexpected(reloco::error::invalid_argument);
    return {};
  }

  [[nodiscard]] std::uint32_t word(std::uint64_t at) const noexcept {
    const passthrough_vector &v = vectors_[static_cast<std::size_t>(at / 16)];
    switch ((at / 4) % 4) {
    case 0:
      return static_cast<std::uint32_t>(v.message.address);
    case 1:
      return static_cast<std::uint32_t>(v.message.address >> 32);
    case 2:
      return v.message.data;
    default:
      return v.masked ? 1 : 0;
    }
  }
  void set_word(std::uint64_t at, std::uint32_t value) noexcept {
    passthrough_vector &v = vectors_[static_cast<std::size_t>(at / 16)];
    switch ((at / 4) % 4) {
    case 0:
      v.message.address = (v.message.address & ~std::uint64_t{0xFFFF'FFFFu}) | (value & ~3u);
      break;
    case 1:
      v.message.address = (v.message.address & 0xFFFF'FFFFu) | (std::uint64_t{value} << 32);
      break;
    case 2:
      v.message.data = value;
      break;
    default:
      v.masked = (value & 1) != 0;
      break;
    }
  }

  template <typename T> [[nodiscard]] reloco::result<std::uint64_t> pass_read_as(std::uint64_t offset) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const T v, bar_.read(io_address<T, Space>{offset}));
    return std::uint64_t{v};
  }
  [[nodiscard]] reloco::result<std::uint64_t> pass_read(std::uint64_t offset, std::uint32_t size) const noexcept {
    switch (size) {
    case 1:
      return pass_read_as<std::uint8_t>(offset);
    case 2:
      return pass_read_as<std::uint16_t>(offset);
    case 4:
      return pass_read_as<std::uint32_t>(offset);
    case 8:
      return pass_read_as<std::uint64_t>(offset);
    default:
      return reloco::unexpected(reloco::error::invalid_argument);
    }
  }
  [[nodiscard]] reloco::result<void> pass_write(std::uint64_t offset, std::uint32_t size,
                                                std::uint64_t value) const noexcept {
    switch (size) {
    case 1:
      return bar_.write(io_address<std::uint8_t, Space>{offset}, static_cast<std::uint8_t>(value));
    case 2:
      return bar_.write(io_address<std::uint16_t, Space>{offset}, static_cast<std::uint16_t>(value));
    case 4:
      return bar_.write(io_address<std::uint32_t, Space>{offset}, static_cast<std::uint32_t>(value));
    case 8:
      return bar_.write(io_address<std::uint64_t, Space>{offset}, value);
    default:
      return reloco::unexpected(reloco::error::invalid_argument);
    }
  }

  io_space_ref<Space> bar_;
  pci::msix_table<Space> host_;
  std::uint64_t table_;
  reloco::span<passthrough_vector> vectors_;
};

} // namespace structo::hypervisor
