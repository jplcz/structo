// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file virtio_pci.hpp
 * @brief `structo::virtio::virtio_pci_device<Device>`: presents a `virtio_mmio_device` to a guest as a PCI function
 * with the modern virtio-pci interface and MSI-X.
 *
 * The hypervisor traps the guest's configuration space and memory accesses and passes them on:
 *
 * - `config_read`/`config_write` for the function's configuration space;
 * - `bar_read`/`bar_write` for its one memory BAR (BAR 0, `bar_size` bytes, 64-bit prefetchable), which the guest
 *   placed at `bar_address()`.
 *
 * After every access, and after `try_kick()`, deliver interrupts: send each message `take_message()` returns, and
 * drive the INTx line from `intx_asserted()`.
 *
 * @code
 * structo::virtio::virtio_mmio_device<guest_phys_space, mem_t, net_t> net_device(mem, net);
 * structo::virtio::virtio_pci_device pci_net(net_device, structo::virtio::pci_identity{0x02'00'00});
 * @endcode
 */

#include "driver_transport.hpp"
#include "le_bytes.hpp"
#include "pci_transport.hpp"
#include "virtio_mmio.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <structo/pci/config_space.hpp>
#include <structo/pci/function.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::virtio {

/** @brief What the function's configuration space says it is. */
struct pci_identity {
  std::uint32_t class_code = 0xFF'00'00; ///< Class, subclass, interface: 0x020000 network, 0x018000 block, ...
  std::uint8_t interrupt_pin = 1;        ///< INTx pin: 1 (INTA#) to 4, or 0 for none.
};

/** @tparam Device A `virtio_mmio_device`. @tparam Vectors MSI-X vectors offered (at most 32). */
template <typename Device, std::size_t Vectors = 4> class RELOCO_POINTER virtio_pci_device {
public:
  static constexpr std::uint32_t bar_size = 0x4000;
  static constexpr std::size_t max_queues = 16;

  static_assert(Vectors >= 1 && Vectors <= 32, "1 to 32 MSI-X vectors");

  virtio_pci_device(Device &device RELOCO_LIFETIMEBOUND, const pci_identity &id) noexcept : device_(device) {
    for (std::size_t v = 0; v < Vectors; ++v)
      table_[v * 4 + 3] = 1; // Vectors start masked.
    build_config(id);
  }

  /** @brief The guest reads 1, 2 or 4 bytes of configuration space. Beyond the first 256 bytes it is all zero. */
  void config_read(std::uint32_t offset, reloco::span<std::byte> dst) const noexcept {
    for (std::size_t i = 0; i < dst.size(); ++i)
      dst[i] = offset + i < config_.size() ? config_[offset + i] : std::byte{0};
  }
  /** @brief The guest writes 1, 2 or 4 bytes of configuration space; only what hardware lets it change changes. */
  void config_write(std::uint32_t offset, reloco::span<const std::byte> src) noexcept {
    for (std::size_t i = 0; i < src.size() && offset + i < config_.size(); ++i) {
      const std::size_t at = offset + i;
      const auto mask = static_cast<std::byte>(writable_mask(at));
      config_[at] = (config_[at] & ~mask) | (src[i] & mask);
    }
    raise_pending();
  }

  /** @brief The guest physical address of the BAR, or nothing while the guest has memory decoding off. */
  [[nodiscard]] reloco::optional<std::uint64_t> bar_address() const noexcept {
    if ((config16(pci::reg::command) & pci::command::memory_space) == 0)
      return reloco::nullopt;
    const auto s = config_.as_span().subspan(pci::reg::bar0, 8);
    return load_le<std::uint64_t>(s) & ~std::uint64_t{0xF};
  }

  /** @brief The guest reads the BAR. Accesses of a size the structure there does not take fail. */
  [[nodiscard]] reloco::result<void> bar_read(std::uint64_t offset, reloco::span<std::byte> dst) noexcept {
    if (offset >= bar_size || dst.size() > bar_size - offset)
      return reloco::unexpected(reloco::error::out_of_range);
    if (offset >= device_at)
      return offset < notify_at ? device_.try_read(mmio_reg::config + (offset - device_at), dst) : zero(dst);
    if (offset >= isr_at) {
      // Reading the ISR byte acknowledges the interrupt.
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t cause, reg_read(mmio_reg::interrupt_status));
      RELOCO_RETURN_IF_ERROR(reg_write(mmio_reg::interrupt_ack, cause));
      store_le(dst, cause);
      return {};
    }
    if (offset >= pending_at) {
      store_le(dst, offset == pending_at ? pending_ : 0u);
      return {};
    }
    if (offset >= table_at) {
      const std::uint64_t word = (offset - table_at) / 4;
      store_le(dst, word < table_.size() && offset % 4 == 0 ? table_[static_cast<std::size_t>(word)] : 0u);
      return {};
    }
    if (offset >= pci_reg::common_size)
      return zero(dst);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, common_read(static_cast<std::uint32_t>(offset)));
    store_le(dst, v);
    return {};
  }

  /** @brief The guest writes the BAR. */
  [[nodiscard]] reloco::result<void> bar_write(std::uint64_t offset, reloco::span<const std::byte> src) noexcept {
    if (offset >= bar_size || src.size() > bar_size - offset)
      return reloco::unexpected(reloco::error::out_of_range);
    if (src.size() == 8) {
      // A 64-bit write of an address, or of a vector's address, is two 32-bit ones.
      RELOCO_RETURN_IF_ERROR(bar_write(offset, src.first(4)));
      return bar_write(offset + 4, src.subspan(4, 4));
    }
    const auto v = load_le<std::uint32_t>(src);
    if (offset >= notify_at)
      return notify(static_cast<std::uint32_t>((offset - notify_at) / notify_step));
    if (offset >= device_at)
      return device_.try_write(mmio_reg::config + (offset - device_at), src);
    if (offset >= pending_at)
      return {}; // read-only
    if (offset >= table_at) {
      const std::uint64_t word = (offset - table_at) / 4;
      if (word < table_.size() && offset % 4 == 0 && src.size() == 4)
        table_[static_cast<std::size_t>(word)] = v;
      raise_pending();
      return {};
    }
    return common_write(static_cast<std::uint32_t>(offset), v);
  }

  /** @brief Services queue @p queue, e.g. after input for the guest was staged. */
  [[nodiscard]] reloco::result<void> try_kick(std::uint32_t queue) noexcept {
    const auto r = device_.try_kick(queue);
    collect(queue);
    return r;
  }
  /** @brief Tells the guest the device's configuration changed. */
  void notify_config_changed() noexcept {
    device_.notify_config_changed();
    collect(max_queues);
  }

  /** @brief The next MSI-X message to inject into the guest, if any. */
  [[nodiscard]] reloco::optional<pci::msi_message> take_message() noexcept {
    for (std::size_t v = 0; v < Vectors; ++v) {
      if ((ready_ & (1u << v)) == 0)
        continue;
      ready_ &= ~(1u << v);
      return pci::msi_message{(std::uint64_t{table_[v * 4 + 1]} << 32) | table_[v * 4], table_[v * 4 + 2]};
    }
    return reloco::nullopt;
  }
  /** @brief Whether the INTx line is asserted (never while MSI-X is on). */
  [[nodiscard]] bool intx_asserted() const noexcept {
    return !msix_enabled() && (config16(pci::reg::command) & pci::command::interrupt_disable) == 0 &&
           device_.irq_asserted();
  }

private:
  // BAR 0.
  static constexpr std::uint32_t table_at = 0x0800;
  static constexpr std::uint32_t pending_at = 0x0C00;
  static constexpr std::uint32_t isr_at = 0x1000;
  static constexpr std::uint32_t device_at = 0x2000;
  static constexpr std::uint32_t notify_at = 0x3000;
  static constexpr std::uint32_t notify_step = 4;
  // Configuration space.
  static constexpr std::uint32_t msix_cap = 0x40;
  static constexpr std::uint32_t virtio_caps = 0x50;

  static reloco::result<void> zero(reloco::span<std::byte> dst) noexcept {
    for (std::byte &b : dst)
      b = std::byte{0};
    return {};
  }

  template <typename T> void put(std::size_t offset, T v) noexcept {
    store_le<T>(config_.as_span().subspan(offset, sizeof(T)), v);
  }
  [[nodiscard]] std::uint16_t config16(std::size_t offset) const noexcept {
    return load_le<std::uint16_t>(config_.as_span().subspan(offset, 2));
  }
  [[nodiscard]] bool msix_enabled() const noexcept { return (config16(msix_cap + 2) & 0x8000) != 0; }
  [[nodiscard]] bool msix_masked() const noexcept { return (config16(msix_cap + 2) & 0x4000) != 0; }

  void build_config(const pci_identity &id) noexcept {
    put<std::uint16_t>(pci::reg::vendor_id, pci_reg::vendor_id);
    const auto type = reg_read(mmio_reg::device_id);
    put<std::uint16_t>(pci::reg::device_id, static_cast<std::uint16_t>(pci_reg::device_id_base + type.value_or(0)));
    put<std::uint16_t>(pci::reg::status, 0x10); // has capabilities
    put<std::uint32_t>(pci::reg::class_revision, (id.class_code << 8) | 1);
    put<std::uint32_t>(pci::reg::bar0, 0xC); // 64-bit, prefetchable
    put<std::uint16_t>(pci::reg::subsystem_vendor_id, pci_reg::vendor_id);
    put<std::uint16_t>(pci::reg::subsystem_id, 0x40);
    put<std::uint8_t>(pci::reg::interrupt_pin, id.interrupt_pin);
    put<std::uint8_t>(pci::reg::capabilities, msix_cap);
    put<std::uint8_t>(msix_cap, pci::capability::msi_x);
    put<std::uint8_t>(msix_cap + 1, virtio_caps);
    put<std::uint16_t>(msix_cap + 2, static_cast<std::uint16_t>(Vectors - 1));
    put<std::uint32_t>(msix_cap + 4, table_at);
    put<std::uint32_t>(msix_cap + 8, pending_at);
    std::uint32_t at = virtio_caps;
    auto structure = [this, &at](std::uint8_t kind, std::uint32_t offset, std::uint32_t length, bool last) {
      const std::uint8_t size = kind == pci_reg::cfg_notify ? 20 : 16;
      put<std::uint8_t>(at, pci::capability::vendor_specific);
      put<std::uint8_t>(at + 1, last ? std::uint8_t{0} : static_cast<std::uint8_t>(at + size));
      put<std::uint8_t>(at + 2, size);
      put<std::uint8_t>(at + 3, kind);
      put<std::uint32_t>(at + 8, offset);
      put<std::uint32_t>(at + 12, length);
      if (kind == pci_reg::cfg_notify)
        put<std::uint32_t>(at + 16, notify_step);
      at += size;
    };
    structure(pci_reg::cfg_common, 0, pci_reg::common_size, false);
    structure(pci_reg::cfg_notify, notify_at, max_queues * notify_step, false);
    structure(pci_reg::cfg_isr, isr_at, 1, false);
    structure(pci_reg::cfg_device, device_at, static_cast<std::uint32_t>(device_.size() - mmio_reg::config), true);
  }

  [[nodiscard]] static std::uint8_t writable_mask(std::size_t at) noexcept {
    if (at == pci::reg::command)
      return pci::command::memory_space | pci::command::bus_master;
    if (at == pci::reg::command + 1)
      return pci::command::interrupt_disable >> 8;
    if (at >= pci::reg::bar0 && at < pci::reg::bar0 + 8) {
      constexpr std::uint64_t mask = ~std::uint64_t{bar_size - 1};
      return static_cast<std::uint8_t>(mask >> (8 * (at - pci::reg::bar0)));
    }
    if (at == pci::reg::interrupt_line)
      return 0xFF;
    return at == msix_cap + 3 ? 0xC0 : 0;
  }

  [[nodiscard]] reloco::result<std::uint32_t> reg_read(std::uint64_t reg) noexcept {
    reloco::array<std::byte, 4> raw{};
    RELOCO_RETURN_IF_ERROR(device_.try_read(reg, raw.as_span()));
    return load_le<std::uint32_t>(raw.as_span());
  }
  [[nodiscard]] reloco::result<void> reg_write(std::uint64_t reg, std::uint32_t v) noexcept {
    reloco::array<std::byte, 4> raw{};
    store_le<std::uint32_t>(raw.as_span(), v);
    return device_.try_write(reg, raw.as_span());
  }

  [[nodiscard]] reloco::result<std::uint32_t> common_read(std::uint32_t reg) noexcept {
    const queue_shadow q = queue_ < max_queues ? queues_[queue_] : queue_shadow{};
    switch (reg) {
    case pci_reg::device_feature_select:
      return device_select_;
    case pci_reg::device_feature:
      return reg_read(mmio_reg::device_features);
    case pci_reg::driver_feature_select:
      return driver_select_;
    case pci_reg::config_msix_vector:
      return std::uint32_t{config_vector_};
    case pci_reg::num_queues:
      return count_queues();
    case pci_reg::device_status:
      return reg_read(mmio_reg::status);
    case pci_reg::config_generation:
      return reg_read(mmio_reg::config_generation);
    case pci_reg::queue_select:
      return queue_;
    case pci_reg::queue_size:
      return q.size != 0 ? reloco::result<std::uint32_t>(q.size) : reg_read(mmio_reg::queue_num_max);
    case pci_reg::queue_msix_vector:
      return std::uint32_t{q.vector};
    case pci_reg::queue_enable:
      return reg_read(mmio_reg::queue_ready);
    case pci_reg::queue_notify_off:
      return queue_;
    default:
      return 0u;
    }
  }

  [[nodiscard]] reloco::result<void> common_write(std::uint32_t reg, std::uint32_t v) noexcept {
    const bool known = queue_ < max_queues;
    switch (reg) {
    case pci_reg::device_feature_select:
      device_select_ = v;
      return reg_write(mmio_reg::device_features_sel, v);
    case pci_reg::driver_feature_select:
      driver_select_ = v;
      return reg_write(mmio_reg::driver_features_sel, v);
    case pci_reg::driver_feature:
      return reg_write(mmio_reg::driver_features, v);
    case pci_reg::config_msix_vector:
      config_vector_ = checked_vector(v);
      return {};
    case pci_reg::device_status:
      if ((v & 0xFF) == 0)
        reset_vectors();
      RELOCO_RETURN_IF_ERROR(reg_write(mmio_reg::status, v & 0xFF));
      return {};
    case pci_reg::queue_select:
      queue_ = v & 0xFFFF;
      return reg_write(mmio_reg::queue_sel, queue_);
    case pci_reg::queue_size:
      if (known)
        queues_[queue_].size = static_cast<std::uint16_t>(v);
      return {};
    case pci_reg::queue_msix_vector:
      if (known)
        queues_[queue_].vector = checked_vector(v);
      return {};
    case pci_reg::queue_enable: {
      if ((v & 0xFFFF) != 1 || !known)
        return {}; // Only a reset turns a queue off.
      std::uint32_t size = queues_[queue_].size;
      if (size == 0) {
        RELOCO_ASSIGN_OR_RETURN(size, reg_read(mmio_reg::queue_num_max));
      }
      RELOCO_RETURN_IF_ERROR(reg_write(mmio_reg::queue_num, size));
      return reg_write(mmio_reg::queue_ready, 1);
    }
    case pci_reg::queue_desc:
      return reg_write(mmio_reg::queue_desc_low, v);
    case pci_reg::queue_desc + 4:
      return reg_write(mmio_reg::queue_desc_high, v);
    case pci_reg::queue_driver:
      return reg_write(mmio_reg::queue_driver_low, v);
    case pci_reg::queue_driver + 4:
      return reg_write(mmio_reg::queue_driver_high, v);
    case pci_reg::queue_device:
      return reg_write(mmio_reg::queue_device_low, v);
    case pci_reg::queue_device + 4:
      return reg_write(mmio_reg::queue_device_high, v);
    default:
      return {};
    }
  }

  // Queues are counted by asking for each one's size; the selection is put back.
  [[nodiscard]] reloco::result<std::uint32_t> count_queues() noexcept {
    std::uint32_t n = 0;
    for (; n < max_queues; ++n) {
      RELOCO_RETURN_IF_ERROR(reg_write(mmio_reg::queue_sel, n));
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t size, reg_read(mmio_reg::queue_num_max));
      if (size == 0)
        break;
    }
    RELOCO_RETURN_IF_ERROR(reg_write(mmio_reg::queue_sel, queue_));
    return n;
  }

  [[nodiscard]] reloco::result<void> notify(std::uint32_t queue) noexcept {
    RELOCO_RETURN_IF_ERROR(reg_write(mmio_reg::queue_notify, queue));
    collect(queue);
    return {};
  }

  /** Turns the interrupt causes raised by @p queue into its vector (all causes stay for INTx). */
  void collect(std::uint32_t queue) noexcept {
    if (!msix_enabled())
      return;
    const auto cause = reg_read(mmio_reg::interrupt_status);
    if (!cause || *cause == 0)
      return;
    (void)reg_write(mmio_reg::interrupt_ack, *cause);
    if ((*cause & mmio_reg::irq_used_buffer) != 0 && queue < max_queues)
      pend(queues_[queue].vector);
    if ((*cause & mmio_reg::irq_config_change) != 0)
      pend(config_vector_);
    raise_pending();
  }
  void pend(std::uint16_t vector) noexcept {
    if (vector < Vectors)
      pending_ |= 1u << vector;
  }
  /** Moves pending vectors nothing masks to the messages to send. */
  void raise_pending() noexcept {
    // A message is a memory write by the function, so it also needs bus mastering.
    if (!msix_enabled() || msix_masked() || (config16(pci::reg::command) & pci::command::bus_master) == 0)
      return;
    for (std::size_t v = 0; v < Vectors; ++v)
      if ((pending_ & (1u << v)) != 0 && (table_[v * 4 + 3] & 1) == 0) {
        pending_ &= ~(1u << v);
        ready_ |= 1u << v;
      }
  }

  [[nodiscard]] static std::uint16_t checked_vector(std::uint32_t v) noexcept {
    return (v & 0xFFFF) < Vectors ? static_cast<std::uint16_t>(v) : no_vector;
  }
  void reset_vectors() noexcept {
    config_vector_ = no_vector;
    pending_ = ready_ = 0;
    for (queue_shadow &q : queues_)
      q = {};
    queue_ = device_select_ = driver_select_ = 0;
  }

  struct queue_shadow {
    std::uint16_t size = 0; ///< As the guest set it; 0 for the largest.
    std::uint16_t vector = no_vector;
  };

  Device &device_;
  reloco::array<std::byte, 256> config_{};
  reloco::array<std::uint32_t, Vectors * 4> table_{};
  reloco::array<queue_shadow, max_queues> queues_{};
  std::uint32_t pending_ = 0;
  std::uint32_t ready_ = 0;
  std::uint32_t queue_ = 0;
  std::uint32_t device_select_ = 0;
  std::uint32_t driver_select_ = 0;
  std::uint16_t config_vector_ = no_vector;
};

} // namespace structo::virtio
