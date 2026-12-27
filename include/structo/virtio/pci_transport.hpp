// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file pci_transport.hpp
 * @brief `structo::virtio::pci_transport<Space>`: the driver side of virtio over PCI (the modern interface of VIRTIO
 * 1.x). See `virtio/driver_transport.hpp`.
 *
 * The device says in vendor-specific capabilities which BARs hold its registers. The caller maps the memory BARs and
 * passes one `io_space_ref` per BAR index (unmapped ones stay unbound):
 *
 * @code
 * reloco::array<structo::io_space_ref<structo::device_io_space>, 6> bars{};
 * bars[4] = structo::io_space_ref<structo::device_io_space>(bar4_window);
 * auto transport = structo::virtio::pci_transport<>::try_create(fn, bars);
 * @endcode
 *
 * Turn on `command::memory_space | command::bus_master` before using the device. For MSI-X, program the vector table
 * and `function::enable_msix()`, then pass vector numbers in `queue_config::vector`.
 */

#include "driver_transport.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <structo/io_space_ref.hpp>
#include <structo/pci/function.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::virtio {

/** @brief The structures of a virtio PCI device (VIRTIO 1.x section 4.1.4). */
namespace pci_reg {
inline constexpr std::uint16_t vendor_id = 0x1AF4;
inline constexpr std::uint16_t device_id_base = 0x1040; ///< Modern devices: this plus the device type.

inline constexpr std::uint8_t cfg_common = 1;
inline constexpr std::uint8_t cfg_notify = 2;
inline constexpr std::uint8_t cfg_isr = 3;
inline constexpr std::uint8_t cfg_device = 4;

inline constexpr std::uint32_t device_feature_select = 0;
inline constexpr std::uint32_t device_feature = 4;
inline constexpr std::uint32_t driver_feature_select = 8;
inline constexpr std::uint32_t driver_feature = 12;
inline constexpr std::uint32_t config_msix_vector = 16;
inline constexpr std::uint32_t num_queues = 18;
inline constexpr std::uint32_t device_status = 20;
inline constexpr std::uint32_t config_generation = 21;
inline constexpr std::uint32_t queue_select = 22;
inline constexpr std::uint32_t queue_size = 24;
inline constexpr std::uint32_t queue_msix_vector = 26;
inline constexpr std::uint32_t queue_enable = 28;
inline constexpr std::uint32_t queue_notify_off = 30;
inline constexpr std::uint32_t queue_desc = 32;
inline constexpr std::uint32_t queue_driver = 40;
inline constexpr std::uint32_t queue_device = 48;
inline constexpr std::uint32_t common_size = 56;
} // namespace pci_reg

template <typename Space = device_io_space> class RELOCO_POINTER pci_transport {
public:
  using bar_regs = reloco::array<io_space_ref<Space>, 6>;

  /**
   * @brief Finds the device's register structures. `error::not_found` if @p fn is no modern virtio device,
   * `error::empty_pointer` if a BAR it needs is not bound in @p bars.
   */
  [[nodiscard]] static reloco::result<pci_transport> try_create(const pci::function &fn,
                                                                const bar_regs &bars) noexcept {
    pci_transport t;
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t id, fn.id());
    const auto device = static_cast<std::uint16_t>(id >> 16);
    if ((id & 0xFFFF) != pci_reg::vendor_id || device < 0x1000 || device > 0x107F)
      return reloco::unexpected(reloco::error::not_found);
    if (device >= pci_reg::device_id_base) {
      t.type_ = static_cast<std::uint32_t>(device - pci_reg::device_id_base);
    } else {
      // A transitional device: the type is the subsystem ID.
      RELOCO_ASSIGN_OR_RETURN(const std::uint16_t subsystem, fn.read<std::uint16_t>(pci::reg::subsystem_id));
      t.type_ = subsystem;
    }
    RELOCO_ASSIGN_OR_RETURN(auto at, fn.find_capability(pci::capability::vendor_specific));
    // The device lists its preferred structure of each type first.
    for (int i = 0; at && i < 32; ++i) {
      const std::uint32_t cap = *at;
      RELOCO_ASSIGN_OR_RETURN(const std::uint8_t kind, fn.read<std::uint8_t>(cap + 3));
      RELOCO_ASSIGN_OR_RETURN(const std::uint8_t bar, fn.read<std::uint8_t>(cap + 4));
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t offset, fn.read<std::uint32_t>(cap + 8));
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t length, fn.read<std::uint32_t>(cap + 12));
      if (kind >= pci_reg::cfg_common && kind <= pci_reg::cfg_device && bar <= 5 && t.regions_[kind - 1u].length == 0) {
        t.regions_[kind - 1u] = {bars[bar], offset, length};
        if (!bars[bar])
          return reloco::unexpected(reloco::error::empty_pointer);
        if (kind == pci_reg::cfg_notify) {
          RELOCO_ASSIGN_OR_RETURN(t.notify_multiplier_, fn.read<std::uint32_t>(cap + 16));
        }
      }
      RELOCO_ASSIGN_OR_RETURN(at, fn.find_capability(pci::capability::vendor_specific, static_cast<std::uint8_t>(cap)));
    }
    if (t.regions_[0].length < pci_reg::common_size || t.regions_[1].length < 2 || t.regions_[2].length < 1)
      return reloco::unexpected(reloco::error::not_found);
    return t;
  }

  [[nodiscard]] reloco::result<std::uint32_t> device_type() const noexcept { return type_; }

  [[nodiscard]] reloco::result<std::uint8_t> status() const noexcept {
    return get<std::uint8_t>(pci_reg::device_status);
  }
  [[nodiscard]] reloco::result<void> set_status(std::uint8_t v) const noexcept {
    RELOCO_RETURN_IF_ERROR(put(pci_reg::device_status, v));
    for (int i = 0; v == 0 && i < reset_polls; ++i) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint8_t now, status());
      if (now == 0)
        return {};
    }
    return v == 0 ? reloco::result<void>(reloco::unexpected(reloco::error::timed_out)) : reloco::result<void>{};
  }

  [[nodiscard]] reloco::result<std::uint64_t> device_features() const noexcept {
    RELOCO_RETURN_IF_ERROR(put(pci_reg::device_feature_select, std::uint32_t{1}));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t high, get<std::uint32_t>(pci_reg::device_feature));
    RELOCO_RETURN_IF_ERROR(put(pci_reg::device_feature_select, std::uint32_t{0}));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t low, get<std::uint32_t>(pci_reg::device_feature));
    return (std::uint64_t{high} << 32) | low;
  }
  [[nodiscard]] reloco::result<void> set_driver_features(std::uint64_t v) const noexcept {
    RELOCO_RETURN_IF_ERROR(put(pci_reg::driver_feature_select, std::uint32_t{1}));
    RELOCO_RETURN_IF_ERROR(put(pci_reg::driver_feature, static_cast<std::uint32_t>(v >> 32)));
    RELOCO_RETURN_IF_ERROR(put(pci_reg::driver_feature_select, std::uint32_t{0}));
    return put(pci_reg::driver_feature, static_cast<std::uint32_t>(v));
  }

  [[nodiscard]] reloco::result<std::uint16_t> queue_max_size(std::uint16_t queue) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint16_t count, get<std::uint16_t>(pci_reg::num_queues));
    if (queue >= count)
      return std::uint16_t{0};
    RELOCO_RETURN_IF_ERROR(put(pci_reg::queue_select, queue));
    return get<std::uint16_t>(pci_reg::queue_size);
  }
  [[nodiscard]] reloco::result<queue_doorbell> enable_queue(const queue_config &q) const noexcept {
    RELOCO_RETURN_IF_ERROR(put(pci_reg::queue_select, q.index));
    RELOCO_RETURN_IF_ERROR(put(pci_reg::queue_size, q.size));
    RELOCO_RETURN_IF_ERROR(put64(pci_reg::queue_desc, q.descriptors));
    RELOCO_RETURN_IF_ERROR(put64(pci_reg::queue_driver, q.driver_area));
    RELOCO_RETURN_IF_ERROR(put64(pci_reg::queue_device, q.device_area));
    RELOCO_RETURN_IF_ERROR(set_vector(pci_reg::queue_msix_vector, q.vector));
    RELOCO_ASSIGN_OR_RETURN(const std::uint16_t notify_off, get<std::uint16_t>(pci_reg::queue_notify_off));
    const std::uint64_t offset = std::uint64_t{notify_off} * notify_multiplier_;
    if (offset + 2 > regions_[1].length)
      return reloco::unexpected(reloco::error::io_error);
    RELOCO_RETURN_IF_ERROR(put(pci_reg::queue_enable, std::uint16_t{1}));
    return queue_doorbell{regions_[1].offset + offset, q.index};
  }
  [[nodiscard]] reloco::result<void> notify(const queue_doorbell &d) const noexcept {
    return regions_[1].regs.write(io_address<std::uint16_t, Space>{d.offset}, d.queue);
  }
  /** @brief Sets the MSI-X vector for configuration changes. */
  [[nodiscard]] reloco::result<void> set_config_vector(std::uint16_t vector) const noexcept {
    return set_vector(pci_reg::config_msix_vector, vector);
  }

  template <typename T> [[nodiscard]] reloco::result<T> read_config(std::uint32_t offset) const noexcept {
    const region &r = regions_[3];
    if (offset > r.length || sizeof(T) > r.length - offset)
      return reloco::unexpected(reloco::error::out_of_range);
    return r.regs.read(io_address<T, Space>{std::uint64_t{r.offset} + offset});
  }
  [[nodiscard]] reloco::result<std::uint32_t> config_generation() const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint8_t v, get<std::uint8_t>(pci_reg::config_generation));
    return std::uint32_t{v};
  }
  /** @brief INTx only: the cause, cleared by the read. With MSI-X the vector says it all. */
  [[nodiscard]] reloco::result<std::uint32_t> acknowledge_interrupt() const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint8_t v,
                            regions_[2].regs.read(io_address<std::uint8_t, Space>{regions_[2].offset}));
    return std::uint32_t{v};
  }

private:
  static constexpr int reset_polls = 1'000'000;

  struct RELOCO_POINTER region {
    io_space_ref<Space> regs{};
    std::uint32_t offset = 0;
    std::uint32_t length = 0;
  };

  pci_transport() noexcept = default;

  template <typename T> [[nodiscard]] reloco::result<T> get(std::uint32_t reg) const noexcept {
    return regions_[0].regs.read(io_address<T, Space>{std::uint64_t{regions_[0].offset} + reg});
  }
  template <typename T> [[nodiscard]] reloco::result<void> put(std::uint32_t reg, T v) const noexcept {
    return regions_[0].regs.write(io_address<T, Space>{std::uint64_t{regions_[0].offset} + reg}, v);
  }
  [[nodiscard]] reloco::result<void> put64(std::uint32_t reg, std::uint64_t v) const noexcept {
    RELOCO_RETURN_IF_ERROR(put(reg, static_cast<std::uint32_t>(v)));
    return put(reg + 4, static_cast<std::uint32_t>(v >> 32));
  }
  [[nodiscard]] reloco::result<void> set_vector(std::uint32_t reg, std::uint16_t vector) const noexcept {
    RELOCO_RETURN_IF_ERROR(put(reg, vector));
    // The device answers no_vector when it cannot give the queue an interrupt.
    RELOCO_ASSIGN_OR_RETURN(const std::uint16_t seen, get<std::uint16_t>(reg));
    return seen == vector ? reloco::result<void>{}
                          : reloco::result<void>(reloco::unexpected(reloco::error::resource_exhausted));
  }

  reloco::array<region, 4> regions_{}; // common, notify, ISR, device
  std::uint32_t notify_multiplier_ = 0;
  std::uint32_t type_ = 0;
};

} // namespace structo::virtio
