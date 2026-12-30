// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file virtio_net.hpp
 * @brief virtio-net device function (device ID 1) for `virtio_mmio_device` and `virtio_pci_device`: one receive and
 * one transmit queue, a MAC address, link status, no offloads.
 *
 * Frames the guest sends go to a `Link`. Frames for the guest are staged with `try_input()` and delivered when queue
 * 0 is serviced: call the transport's `try_kick(0)` afterwards. The driver side is `virtio/virtio_net_driver.hpp`.
 *
 * ### Link requirements
 * @code
 * struct my_link {
 *   // Send @p frame (Ethernet header and payload, no FCS). A frame it refuses is dropped and counted.
 *   reloco::result<void> try_send(reloco::span<const std::byte> frame) noexcept;
 * };
 * @endcode
 */

#include "le_bytes.hpp"
#include "virtq_chain.hpp"
#include "virtq_types.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::virtio {

/** @brief virtio-net constants (VIRTIO 1.x section 5.1). */
namespace net {
inline constexpr std::uint32_t device_id = 1;
inline constexpr unsigned feature_mac = 5;
inline constexpr unsigned feature_status = 16;
inline constexpr std::uint32_t config_status = 6; ///< Offset of the 16-bit link status, after the MAC address.
inline constexpr std::size_t config_size = 8;
inline constexpr std::uint16_t status_link_up = 1;
inline constexpr std::size_t header_size = 12; ///< `virtio_net_hdr` before every frame.
inline constexpr std::size_t header_gso_type = 1;
inline constexpr std::size_t header_num_buffers = 10;

/** @brief Diagnostic counters. */
struct stats {
  std::uint64_t sent = 0;            ///< Guest frames the link took.
  std::uint64_t send_dropped = 0;    ///< Guest frames that were malformed or that the link refused.
  std::uint64_t received = 0;        ///< Frames written into guest buffers.
  std::uint64_t receive_dropped = 0; ///< Frames that did not fit the guest's buffer.
};
} // namespace net

/**
 * @tparam GuestSpace Address space of the guest's ring and buffer addresses.
 * @tparam Link Where guest frames go (see the file comment).
 * @tparam Staged Frames for the guest that can wait for a buffer.
 */
template <typename GuestSpace, typename Link, std::size_t Staged = 4> class RELOCO_POINTER virtio_net_function {
public:
  static constexpr std::uint32_t device_id = net::device_id;
  static constexpr std::uint32_t queue_count = 2;
  static constexpr std::uint32_t queue_max_size = 256;
  static constexpr std::size_t max_frame_size = 1514;

  static_assert(Staged >= 1, "need room for at least one frame");

  virtio_net_function(Link &link RELOCO_LIFETIMEBOUND, const reloco::array<std::uint8_t, 6> &mac) noexcept
      : link_(link), mac_(mac) {}

  [[nodiscard]] std::uint64_t device_features() const noexcept {
    return (std::uint64_t{1} << net::feature_mac) | (std::uint64_t{1} << net::feature_status);
  }
  [[nodiscard]] std::size_t config_size() const noexcept { return net::config_size; }
  [[nodiscard]] reloco::result<void> try_read_config(std::uint64_t offset, reloco::span<std::byte> dst) noexcept {
    if (offset > net::config_size || dst.size() > net::config_size - offset)
      return reloco::unexpected(reloco::error::out_of_range);
    reloco::array<std::byte, net::config_size> raw{};
    for (std::size_t i = 0; i < 6; ++i)
      raw[i] = static_cast<std::byte>(mac_[i]);
    store_le<std::uint16_t>(raw.as_span().subspan(net::config_status, 2), link_up_ ? net::status_link_up : 0);
    for (std::size_t i = 0; i < dst.size(); ++i)
      dst[i] = raw[static_cast<std::size_t>(offset) + i];
    return {};
  }

  /** @brief Changes the link status the guest sees after the transport's `notify_config_changed()`. */
  void set_link_up(bool up) noexcept { link_up_ = up; }

  /** @brief Stages @p frame for the guest. `error::try_again` when all places are taken, `error::out_of_range` for a
   * frame that is no Ethernet frame by its size. */
  [[nodiscard]] reloco::result<void> try_input(reloco::span<const std::byte> frame) noexcept {
    if (frame.size() < 14 || frame.size() > max_frame_size)
      return reloco::unexpected(reloco::error::out_of_range);
    if (count_ == Staged)
      return reloco::unexpected(reloco::error::try_again);
    staged_frame &f = staged_[(head_ + count_) % Staged];
    f.size = frame.size();
    f.bytes.as_span().subspan(net::header_size, frame.size()).copy_from(frame);
    ++count_;
    return {};
  }
  /** @brief Frames waiting for a guest buffer. */
  [[nodiscard]] std::size_t pending_input() const noexcept { return count_; }

  [[nodiscard]] const net::stats &stats() const & noexcept RELOCO_LIFETIMEBOUND { return stats_; }
  [[nodiscard]] const net::stats &stats() const && = delete;

  /** @brief Services queue @p qidx (0: deliver staged frames, 1: send the guest's). */
  template <typename QueueView, typename Mem>
  [[nodiscard]] reloco::result<void> process(const Mem &mem, std::uint32_t qidx, QueueView &q) noexcept {
    return qidx == 0 ? deliver(mem, q) : send(mem, q);
  }

private:
  struct staged_frame {
    std::size_t size = 0;
    reloco::array<std::byte, net::header_size + max_frame_size> bytes{}; // the header stays before the frame
  };

  template <typename Mem, typename QueueView>
  [[nodiscard]] reloco::result<void> deliver(const Mem &mem, QueueView &q) noexcept {
    while (count_ != 0) {
      RELOCO_ASSIGN_OR_RETURN(const auto popped, q.try_pop(segments_.as_span()));
      if (!popped)
        return {}; // no buffer posted: the frame waits
      staged_frame &f = staged_[head_];
      const std::size_t bytes = reloco::saturating_sum(net::header_size, f.size);
      std::uint32_t written = 0;
      if (popped->writable_bytes >= bytes) {
        // The whole frame is in this one buffer.
        store_le<std::uint16_t>(f.bytes.as_span().subspan(net::header_num_buffers, 2), 1);
        if (try_write_chain(mem, popped->writable, 0, reloco::span<const std::byte>(f.bytes.as_span().first(bytes))))
          written = static_cast<std::uint32_t>(bytes);
      }
      ++(written != 0 ? stats_.received : stats_.receive_dropped);
      head_ = (head_ + 1) % Staged;
      --count_;
      RELOCO_RETURN_IF_ERROR(q.try_push_used(*popped, written));
    }
    return {};
  }

  template <typename Mem, typename QueueView>
  [[nodiscard]] reloco::result<void> send(const Mem &mem, QueueView &q) noexcept {
    for (;;) {
      RELOCO_ASSIGN_OR_RETURN(const auto popped, q.try_pop(segments_.as_span()));
      if (!popped)
        return {};
      const std::uint64_t bytes = popped->readable_bytes;
      bool sent = false;
      if (bytes >= net::header_size + 14 && bytes <= outgoing_.size()) {
        const auto whole = outgoing_.as_span().first(static_cast<std::size_t>(bytes));
        // No offload was agreed on, so the header must not ask for one.
        if (try_read_chain(mem, popped->readable, 0, whole) && whole[net::header_gso_type] == std::byte{0})
          sent = static_cast<bool>(link_.try_send(
              reloco::span<const std::byte>(whole.subspan(net::header_size, whole.size() - net::header_size))));
      }
      ++(sent ? stats_.sent : stats_.send_dropped);
      RELOCO_RETURN_IF_ERROR(q.try_push_used(*popped, 0));
    }
  }

  Link &link_;
  reloco::array<std::uint8_t, 6> mac_;
  bool link_up_ = true;
  reloco::array<staged_frame, Staged> staged_{};
  std::size_t head_ = 0;
  std::size_t count_ = 0;
  net::stats stats_{};
  reloco::array<chain_segment<GuestSpace>, queue_max_size> segments_{};
  reloco::array<std::byte, net::header_size + max_frame_size> outgoing_{};
};

} // namespace structo::virtio
