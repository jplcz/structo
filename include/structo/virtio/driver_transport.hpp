// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file driver_transport.hpp
 * @brief What the driver side of a virtio device needs from its bus, and the steps every driver starts with.
 *
 * Two transports come with structo: `pci_transport` (`virtio/pci_transport.hpp`) and `mmio_transport`
 * (`virtio/mmio_transport.hpp`). A driver is a template over the transport, any class with these members:
 *
 * @code
 * struct my_transport {
 *   result<std::uint32_t> device_type() const noexcept;              // 1 = network, 2 = block, ...
 *   result<std::uint8_t> status() const noexcept;
 *   result<void> set_status(std::uint8_t) const noexcept;            // 0 resets and waits until it is done
 *   result<std::uint64_t> device_features() const noexcept;
 *   result<void> set_driver_features(std::uint64_t) const noexcept;
 *   result<std::uint16_t> queue_max_size(std::uint16_t queue) const noexcept; // 0: no such queue
 *   result<queue_doorbell> enable_queue(const queue_config &) const noexcept;
 *   result<void> notify(const queue_doorbell &) const noexcept;
 *   template <typename T> result<T> read_config(std::uint32_t offset) const noexcept; // T: 1, 2 or 4 bytes
 *   result<std::uint32_t> config_generation() const noexcept;
 *   result<std::uint32_t> acknowledge_interrupt() const noexcept;    // mmio_reg::irq_* bits, cleared
 * };
 * @endcode
 *
 * Start with `begin_setup()`, enable the queues, then `finish_setup()`.
 */

#include "virtio_mmio.hpp"
#include "virtq_types.hpp"

#include <reloco/error.hpp>

#include <cstdint>

namespace structo::virtio {

/** @brief `queue_config::vector` and `pci_transport`'s configuration vector: no MSI-X interrupt. */
inline constexpr std::uint16_t no_vector = 0xFFFF;

/** @brief A queue to turn on: ring addresses as the device sees them (packed rings: the event areas). */
struct queue_config {
  std::uint16_t index = 0;
  std::uint16_t size = 0;
  std::uint64_t descriptors = 0;
  std::uint64_t driver_area = 0;    ///< Split: the available ring.
  std::uint64_t device_area = 0;    ///< Split: the used ring.
  std::uint16_t vector = no_vector; ///< PCI: the MSI-X vector for completions.
};

/** @brief Where to tell the device about new buffers in one queue. */
struct queue_doorbell {
  std::uint64_t offset = 0;
  std::uint16_t queue = 0;
};

/**
 * @brief Resets the device and agrees on features: `VERSION_1`, whatever of @p wanted the device offers, and all of
 * @p required (`error::unsupported_operation` if it lacks one). Returns the features in force.
 */
template <typename Transport>
[[nodiscard]] reloco::result<std::uint64_t> begin_setup(const Transport &t, std::uint64_t wanted,
                                                        std::uint64_t required = 0) noexcept {
  required |= std::uint64_t{1} << feature_version_1;
  RELOCO_RETURN_IF_ERROR(t.set_status(0));
  RELOCO_RETURN_IF_ERROR(t.set_status(mmio_reg::status_acknowledge | mmio_reg::status_driver));
  RELOCO_ASSIGN_OR_RETURN(const std::uint64_t offered, t.device_features());
  if ((offered & required) != required) {
    (void)t.set_status(mmio_reg::status_failed);
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  const std::uint64_t features = offered & (wanted | required);
  RELOCO_RETURN_IF_ERROR(t.set_driver_features(features));
  constexpr std::uint8_t agreed = mmio_reg::status_acknowledge | mmio_reg::status_driver | mmio_reg::status_features_ok;
  RELOCO_RETURN_IF_ERROR(t.set_status(agreed));
  RELOCO_ASSIGN_OR_RETURN(const std::uint8_t now, t.status());
  if ((now & mmio_reg::status_features_ok) == 0) {
    (void)t.set_status(mmio_reg::status_failed);
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
  return features;
}

/** @brief Tells the device the driver is ready; it may use the queues from now on. */
template <typename Transport> [[nodiscard]] reloco::result<void> finish_setup(const Transport &t) noexcept {
  return t.set_status(mmio_reg::status_acknowledge | mmio_reg::status_driver | mmio_reg::status_features_ok |
                      mmio_reg::status_driver_ok);
}

} // namespace structo::virtio
