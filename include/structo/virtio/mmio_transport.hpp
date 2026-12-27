// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file mmio_transport.hpp
 * @brief `structo::virtio::mmio_transport<Space>`: the driver side of virtio over MMIO (register layout version 2),
 * found through a devicetree `compatible = "virtio,mmio"` node. See `virtio/driver_transport.hpp`.
 */

#include "driver_transport.hpp"
#include "virtio_mmio.hpp"

#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <structo/io_address.hpp>
#include <structo/io_space_ref.hpp>

#include <cstdint>

namespace structo::virtio {

template <typename Space = device_io_space> class RELOCO_POINTER mmio_transport {
public:
  /**
   * @brief Checks that a version 2 device answers at offset @p base of @p regs. `error::not_found` for an empty slot
   * (device ID 0) or something else, `error::unsupported_operation` for the legacy register layout.
   */
  [[nodiscard]] static reloco::result<mmio_transport> try_create(io_space_ref<Space> regs RELOCO_LIFETIMEBOUND,
                                                                 std::uint64_t base = 0) noexcept {
    const mmio_transport t(regs, base);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t magic, t.get(mmio_reg::magic));
    if (magic != mmio_reg::magic_value)
      return reloco::unexpected(reloco::error::not_found);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t version, t.get(mmio_reg::version));
    if (version != mmio_reg::version_value)
      return reloco::unexpected(reloco::error::unsupported_operation);
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t type, t.device_type());
    if (type == 0)
      return reloco::unexpected(reloco::error::not_found);
    return t;
  }

  [[nodiscard]] reloco::result<std::uint32_t> device_type() const noexcept { return get(mmio_reg::device_id); }

  [[nodiscard]] reloco::result<std::uint8_t> status() const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, get(mmio_reg::status));
    return static_cast<std::uint8_t>(v);
  }
  [[nodiscard]] reloco::result<void> set_status(std::uint8_t v) const noexcept {
    RELOCO_RETURN_IF_ERROR(put(mmio_reg::status, v));
    for (int i = 0; v == 0 && i < reset_polls; ++i) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint8_t now, status());
      if (now == 0)
        return {};
    }
    return v == 0 ? reloco::result<void>(reloco::unexpected(reloco::error::timed_out)) : reloco::result<void>{};
  }

  [[nodiscard]] reloco::result<std::uint64_t> device_features() const noexcept {
    RELOCO_RETURN_IF_ERROR(put(mmio_reg::device_features_sel, 1));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t high, get(mmio_reg::device_features));
    RELOCO_RETURN_IF_ERROR(put(mmio_reg::device_features_sel, 0));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t low, get(mmio_reg::device_features));
    return (std::uint64_t{high} << 32) | low;
  }
  [[nodiscard]] reloco::result<void> set_driver_features(std::uint64_t v) const noexcept {
    RELOCO_RETURN_IF_ERROR(put(mmio_reg::driver_features_sel, 1));
    RELOCO_RETURN_IF_ERROR(put(mmio_reg::driver_features, static_cast<std::uint32_t>(v >> 32)));
    RELOCO_RETURN_IF_ERROR(put(mmio_reg::driver_features_sel, 0));
    return put(mmio_reg::driver_features, static_cast<std::uint32_t>(v));
  }

  [[nodiscard]] reloco::result<std::uint16_t> queue_max_size(std::uint16_t queue) const noexcept {
    RELOCO_RETURN_IF_ERROR(put(mmio_reg::queue_sel, queue));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, get(mmio_reg::queue_num_max));
    return static_cast<std::uint16_t>(v > max_queue_size ? max_queue_size : v);
  }
  [[nodiscard]] reloco::result<queue_doorbell> enable_queue(const queue_config &q) const noexcept {
    RELOCO_RETURN_IF_ERROR(put(mmio_reg::queue_sel, q.index));
    RELOCO_RETURN_IF_ERROR(put(mmio_reg::queue_num, q.size));
    RELOCO_RETURN_IF_ERROR(put64(mmio_reg::queue_desc_low, q.descriptors));
    RELOCO_RETURN_IF_ERROR(put64(mmio_reg::queue_driver_low, q.driver_area));
    RELOCO_RETURN_IF_ERROR(put64(mmio_reg::queue_device_low, q.device_area));
    RELOCO_RETURN_IF_ERROR(put(mmio_reg::queue_ready, 1));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t ready, get(mmio_reg::queue_ready));
    if (ready == 0)
      return reloco::unexpected(reloco::error::invalid_argument);
    return queue_doorbell{base_ + mmio_reg::queue_notify, q.index};
  }
  [[nodiscard]] reloco::result<void> notify(const queue_doorbell &d) const noexcept {
    return regs_.write(io_address<std::uint32_t, Space>{d.offset}, std::uint32_t{d.queue});
  }

  template <typename T> [[nodiscard]] reloco::result<T> read_config(std::uint32_t offset) const noexcept {
    return regs_.read(io_address<T, Space>{base_ + mmio_reg::config + offset});
  }
  [[nodiscard]] reloco::result<std::uint32_t> config_generation() const noexcept {
    return get(mmio_reg::config_generation);
  }
  [[nodiscard]] reloco::result<std::uint32_t> acknowledge_interrupt() const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, get(mmio_reg::interrupt_status));
    if (v != 0)
      RELOCO_RETURN_IF_ERROR(put(mmio_reg::interrupt_ack, v));
    return v;
  }

private:
  static constexpr int reset_polls = 1'000'000;

  mmio_transport(io_space_ref<Space> regs RELOCO_LIFETIMEBOUND, std::uint64_t base) noexcept
      : regs_(regs), base_(base) {}

  [[nodiscard]] reloco::result<std::uint32_t> get(std::uint64_t reg) const noexcept {
    return regs_.read(io_address<std::uint32_t, Space>{base_ + reg});
  }
  [[nodiscard]] reloco::result<void> put(std::uint64_t reg, std::uint32_t v) const noexcept {
    return regs_.write(io_address<std::uint32_t, Space>{base_ + reg}, v);
  }
  [[nodiscard]] reloco::result<void> put64(std::uint64_t reg, std::uint64_t v) const noexcept {
    RELOCO_RETURN_IF_ERROR(put(reg, static_cast<std::uint32_t>(v)));
    return put(reg + 4, static_cast<std::uint32_t>(v >> 32));
  }

  io_space_ref<Space> regs_;
  std::uint64_t base_;
};

} // namespace structo::virtio
