// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file virtio_net_driver.hpp
 * @brief `structo::virtio::virtio_net_driver<Transport>`: a network driver for virtio-net over PCI or MMIO, shaped as
 * the `Driver` of `hw::ethernet_nic`, so it plugs into `polled_net_device`, `ethernet_device` and `bootldr::netstack`.
 *
 * One receive and one transmit queue with split rings; no checksum or segmentation offload. All memory is the
 * caller's: a `virtio_net_workspace` for the driver's own state and a `dma_region` of `dma_bytes()` for rings and
 * packet buffers.
 *
 * @code
 * using driver_t = structo::virtio::virtio_net_driver<structo::virtio::pci_transport<>>;
 * driver_t::workspace work;
 * auto drv = driver_t::try_create(*transport, work, dma);
 * structo::hw::ethernet_nic<driver_t> nic(*drv);
 * @endcode
 *
 * The driver polls by default. With MSI-X, pass vectors in `virtio_net_options` and call `polled_net_device::poll()`
 * when they fire. The device side of virtio-net, for a hypervisor, is `virtio/virtio_net.hpp`.
 */

#include "driver_transport.hpp"
#include "split_ring.hpp"
#include "virtio_net.hpp"
#include "virtq_layout.hpp"
#include "virtq_memory.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <structo/dma_region.hpp>

#include <cstddef>
#include <cstdint>
#include <utility>

namespace structo::virtio {

struct virtio_net_options {
  std::uint16_t rx_vector = no_vector;
  std::uint16_t tx_vector = no_vector;
};

/** @brief Driver state the rings refer to; must outlive the driver and stay where it is. */
template <std::size_t QueueSize> struct virtio_net_workspace {
  direct_virtq_memory<dma_bus_space> rx_memory{};
  direct_virtq_memory<dma_bus_space> tx_memory{};
  reloco::array<split_driver_slot, QueueSize> rx_slots{};
  reloco::array<split_driver_slot, QueueSize> tx_slots{};
};

/**
 * @tparam Transport `pci_transport` or `mmio_transport`.
 * @tparam QueueSize Buffers in each direction, a power of two. The device must offer queues at least this long.
 * @tparam Barriers Ordering against the device. The default orders CPUs with each other, which is enough for an
 * emulated device; for a hardware one use barriers that reach the device (`VIRTIO_F_ORDER_PLATFORM`).
 */
template <typename Transport, std::size_t QueueSize = 16, typename Barriers = smp_virtq_barriers>
class RELOCO_POINTER virtio_net_driver {
public:
  using workspace = virtio_net_workspace<QueueSize>;
  using mac_address = reloco::array<std::uint8_t, 6>;

  static constexpr std::size_t max_frame_size = 1514;

  static_assert(is_valid_split_queue_size(QueueSize), "QueueSize must be a power of two");

  /** @brief Bytes of DMA memory the driver needs, whatever the alignment of what it is given. */
  [[nodiscard]] static constexpr std::size_t dma_bytes() noexcept {
    return 2 * (ring_bytes + split_desc_align) + 2 * QueueSize * buffer_size + buffer_align;
  }

  /**
   * @brief Resets the device, sets up both queues, posts the receive buffers and starts it. Fails with
   * `error::not_found` if it is no network device, `error::unsupported_operation` if its queues are too short.
   */
  [[nodiscard]] static reloco::result<virtio_net_driver>
  try_create(const Transport &transport RELOCO_LIFETIMEBOUND, workspace &work RELOCO_LIFETIMEBOUND,
             dma_region dma RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY(work),
             const virtio_net_options &opts = {}) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t type, transport.device_type());
    if (type != net::device_id)
      return reloco::unexpected(reloco::error::not_found);
    constexpr std::uint64_t wanted =
        (std::uint64_t{1} << net::feature_mac) | (std::uint64_t{1} << net::feature_status) |
        (std::uint64_t{1} << feature_ring_event_idx) | (std::uint64_t{1} << feature_access_platform);
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t features, begin_setup(transport, wanted));
    const bool event_idx = has_feature(features, feature_ring_event_idx);

    RELOCO_ASSIGN_OR_RETURN(const dma_region rx_ring, dma.take_front(ring_bytes, split_desc_align));
    RELOCO_ASSIGN_OR_RETURN(const dma_region tx_ring, dma.take_front(ring_bytes, split_desc_align));
    RELOCO_ASSIGN_OR_RETURN(const dma_region rx_buffers, dma.take_front(QueueSize * buffer_size, buffer_align));
    RELOCO_ASSIGN_OR_RETURN(const dma_region tx_buffers, dma.take_front(QueueSize * buffer_size, buffer_align));

    RELOCO_ASSIGN_OR_RETURN(
        queue_end rx, open(transport, 0, rx_ring, work.rx_memory, work.rx_slots.as_span(), event_idx, opts.rx_vector));
    RELOCO_ASSIGN_OR_RETURN(
        queue_end tx, open(transport, 1, tx_ring, work.tx_memory, work.tx_slots.as_span(), event_idx, opts.tx_vector));
    virtio_net_driver d(transport, std::move(rx), std::move(tx), rx_buffers, tx_buffers, features);
    // Completions of transmits are collected on the next transmit, so they need no interrupt unless one was asked for.
    RELOCO_RETURN_IF_ERROR(d.tx_.ring.try_set_interrupts_enabled(opts.tx_vector != no_vector));
    d.rx_interrupts_ = opts.rx_vector != no_vector;
    RELOCO_RETURN_IF_ERROR(d.rx_.ring.try_set_interrupts_enabled(d.rx_interrupts_));
    RELOCO_RETURN_IF_ERROR(finish_setup(transport));
    for (std::size_t i = 0; i < QueueSize; ++i)
      RELOCO_RETURN_IF_ERROR(d.post(i));
    RELOCO_RETURN_IF_ERROR(kick(transport, d.rx_));
    return d;
  }

  /** @brief Resets the device, which gives the DMA memory back. Drop the driver afterwards. */
  [[nodiscard]] reloco::result<void> stop() noexcept { return transport_.set_status(0); }

  // --- hw::ethernet_nic's driver interface ---

  /** @brief The address the device was given, or a fixed locally administered one if it has none. */
  [[nodiscard]] mac_address read_mac() const noexcept {
    mac_address mac{0x02, 0, 0, 0, 0, 0x01};
    if (!has_feature(features_, net::feature_mac))
      return mac;
    for (std::uint32_t i = 0; i < 6; ++i)
      if (const auto b = transport_.template read_config<std::uint8_t>(i))
        mac[i] = *b;
    return mac;
  }

  [[nodiscard]] bool link_up() const noexcept {
    if (!has_feature(features_, net::feature_status))
      return true;
    const auto status = transport_.template read_config<std::uint16_t>(net::config_status);
    return status && (*status & net::status_link_up) != 0;
  }

  /** @brief Queues @p frame. `error::try_again` when every buffer is in flight. */
  [[nodiscard]] reloco::result<void> tx_submit(reloco::span<const std::uint8_t> frame) noexcept {
    if (frame.size() > max_frame_size)
      return reloco::unexpected(reloco::error::out_of_range);
    RELOCO_RETURN_IF_ERROR(collect_sent());
    if (tx_free_count_ == 0)
      return reloco::unexpected(reloco::error::try_again);
    const std::size_t buffer = tx_free_[tx_free_count_ - 1];
    const std::size_t at = buffer * buffer_size;
    // The header stays zero: no offload.
    tx_buffers_.write(at + net::header_size, frame);
    const reloco::array<sg, 1> out{{{sg_address{tx_buffers_.bus_at(at)}, net::header_size + frame.size()}}};
    RELOCO_RETURN_IF_ERROR(tx_.ring.try_add(reloco::span<const sg>(out), {}, buffer));
    --tx_free_count_;
    return kick(transport_, tx_);
  }

  /** @brief The oldest received frame. `error::try_again` when there is none. */
  [[nodiscard]] reloco::result<reloco::span<const std::uint8_t>> rx_peek() noexcept RELOCO_LIFETIMEBOUND {
    if (!rx_held_) {
      RELOCO_ASSIGN_OR_RETURN(auto done, rx_.ring.try_get_used());
      if (!done && rx_interrupts_) {
        // Ask for an interrupt for the next frame, then look again: one may have come in between.
        RELOCO_RETURN_IF_ERROR(rx_.ring.try_set_interrupts_enabled(true));
        Barriers::mb();
        RELOCO_ASSIGN_OR_RETURN(done, rx_.ring.try_get_used());
      }
      if (!done)
        return reloco::unexpected(reloco::error::try_again);
      held_buffer_ = static_cast<std::size_t>(done->token);
      // The ring already limits the length to the buffer's. A short one is a frame of no bytes.
      held_size_ = done->len < net::header_size ? 0 : done->len - net::header_size;
      rx_held_ = true;
    }
    return reloco::span<const std::uint8_t>(
        rx_buffers_.bytes(held_buffer_ * buffer_size + net::header_size, held_size_));
  }

  /** @brief Gives the frame's buffer back to the device. */
  void rx_release() noexcept {
    if (!rx_held_)
      return;
    rx_held_ = false;
    // Failing means the ring is broken, which the next rx_peek() reports.
    if (post(held_buffer_))
      (void)kick(transport_, rx_);
  }

private:
  using memory = direct_virtq_memory<dma_bus_space>;
  using ring_type = split_virtq_driver<dma_bus_space, dma_bus_space, memory, Barriers>;
  using sg = typename ring_type::sg_type;
  using sg_address = phys_addr<void, dma_bus_space>;

  static constexpr std::size_t buffer_size = 2048;
  static constexpr std::size_t buffer_align = 64;
  static constexpr std::size_t ring_bytes = split_desc_bytes(QueueSize) + split_avail_bytes(QueueSize, true) +
                                            split_used_bytes(QueueSize, true) + split_used_align;

  struct RELOCO_POINTER queue_end {
    ring_type ring;
    queue_doorbell doorbell;
  };

  virtio_net_driver(const Transport &transport RELOCO_LIFETIMEBOUND, queue_end rx RELOCO_LIFETIMEBOUND,
                    queue_end tx RELOCO_LIFETIMEBOUND, dma_region rx_buffers RELOCO_LIFETIMEBOUND,
                    dma_region tx_buffers RELOCO_LIFETIMEBOUND, std::uint64_t features) noexcept
      : transport_(transport), rx_(std::move(rx)), tx_(std::move(tx)), rx_buffers_(rx_buffers), tx_buffers_(tx_buffers),
        features_(features) {
    for (std::size_t i = 0; i < QueueSize; ++i)
      tx_free_[i] = static_cast<std::uint16_t>(i);
  }

  [[nodiscard]] static reloco::result<queue_end>
  open(const Transport &transport, std::uint16_t index,
       dma_region ring RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY(mem), memory &mem RELOCO_LIFETIMEBOUND,
       reloco::span<split_driver_slot> slots RELOCO_LIFETIMEBOUND, bool event_idx, std::uint16_t vector) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint16_t longest, transport.queue_max_size(index));
    if (longest < QueueSize)
      return reloco::unexpected(reloco::error::unsupported_operation);
    mem = memory(ring.bytes(0, ring.size()).as_writable_bytes(), sg_address{ring.bus()});
    RELOCO_ASSIGN_OR_RETURN(const split_layout layout,
                            try_split_layout(static_cast<std::uint32_t>(QueueSize), event_idx));
    RELOCO_ASSIGN_OR_RETURN(const auto addrs,
                            split_ring_addrs<dma_bus_space>::try_from_contiguous(sg_address{ring.bus()}, layout));
    RELOCO_ASSIGN_OR_RETURN(ring_type driver,
                            ring_type::try_create(mem, addrs, static_cast<std::uint32_t>(QueueSize), slots, event_idx));
    queue_config cfg;
    cfg.index = index;
    cfg.size = static_cast<std::uint16_t>(QueueSize);
    cfg.descriptors = addrs.desc.value;
    cfg.driver_area = addrs.avail.value;
    cfg.device_area = addrs.used.value;
    cfg.vector = vector;
    RELOCO_ASSIGN_OR_RETURN(const queue_doorbell bell, transport.enable_queue(cfg));
    return queue_end{std::move(driver), bell};
  }

  [[nodiscard]] reloco::result<void> post(std::size_t buffer) noexcept {
    const reloco::array<sg, 1> in{{{sg_address{rx_buffers_.bus_at(buffer * buffer_size)}, buffer_size}}};
    return rx_.ring.try_add({}, reloco::span<const sg>(in), buffer);
  }
  [[nodiscard]] static reloco::result<void> kick(const Transport &transport, queue_end &q) noexcept {
    RELOCO_RETURN_IF_ERROR(q.ring.try_publish());
    RELOCO_ASSIGN_OR_RETURN(const bool wanted, q.ring.needs_notify());
    return wanted ? transport.notify(q.doorbell) : reloco::result<void>{};
  }
  [[nodiscard]] reloco::result<void> collect_sent() noexcept {
    for (;;) {
      RELOCO_ASSIGN_OR_RETURN(const auto done, tx_.ring.try_get_used());
      if (!done)
        return {};
      tx_free_[tx_free_count_++] = static_cast<std::uint16_t>(done->token);
    }
  }

  const Transport &transport_;
  queue_end rx_;
  queue_end tx_;
  dma_region rx_buffers_;
  dma_region tx_buffers_;
  std::uint64_t features_;
  reloco::array<std::uint16_t, QueueSize> tx_free_{};
  std::size_t tx_free_count_ = QueueSize;
  std::size_t held_buffer_ = 0;
  std::size_t held_size_ = 0;
  bool rx_held_ = false;
  bool rx_interrupts_ = false;
};

} // namespace structo::virtio
