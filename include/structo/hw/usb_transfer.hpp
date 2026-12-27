// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file usb_transfer.hpp
 * @brief What USB host and device controllers have in common: speeds, pipes, setup packets, and a transfer in flight
 * that a coroutine awaits. C++20 only (empty otherwise).
 */

#include <reloco/coroutine.hpp>
#include <reloco/detail/compat.hpp>

#if RELOCO_HAS_COROUTINES

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/function_ref.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>

#include <atomic>
#include <coroutine>
#include <cstddef>
#include <cstdint>

namespace structo::hw {

enum class usb_speed : std::uint8_t { low, full, high, super, super_plus };
enum class usb_direction : std::uint8_t { out = 0, in = 1 };
enum class usb_transfer_type : std::uint8_t { control = 0, isochronous = 1, bulk = 2, interrupt = 3 };

/** @brief The 8-byte SETUP stage of a control transfer. */
struct usb_setup_packet {
  std::uint8_t request_type = 0;
  std::uint8_t request = 0;
  std::uint16_t value = 0;
  std::uint16_t index = 0;
  std::uint16_t length = 0;

  [[nodiscard]] constexpr bool device_to_host() const noexcept { return (request_type & 0x80) != 0; }

  /** @brief The packet that @p b says in wire format. */
  [[nodiscard]] static constexpr usb_setup_packet from_bytes(const reloco::array<std::uint8_t, 8> &b) noexcept {
    return {b[0], b[1], static_cast<std::uint16_t>(b[2] | (b[3] << 8)), static_cast<std::uint16_t>(b[4] | (b[5] << 8)),
            static_cast<std::uint16_t>(b[6] | (b[7] << 8))};
  }
  /** @brief Little-endian wire format. */
  [[nodiscard]] reloco::array<std::uint8_t, 8> to_bytes() const noexcept {
    return {request_type,
            request,
            static_cast<std::uint8_t>(value),
            static_cast<std::uint8_t>(value >> 8),
            static_cast<std::uint8_t>(index),
            static_cast<std::uint8_t>(index >> 8),
            static_cast<std::uint8_t>(length),
            static_cast<std::uint8_t>(length >> 8)};
  }
};

/** @brief How a device is reached: its root port and the hubs in between. A default route is a root port's device. */
struct usb_route {
  static constexpr unsigned max_depth = 5; ///< Hubs in a row that USB allows.

  std::uint32_t path = 0;      ///< Hub ports from the root on, 1-based, 4 bits each, the first hub's lowest.
  std::uint8_t root_port = 0;  ///< 0-based.
  std::uint8_t tt_address = 0; ///< The high-speed hub that translates for this full/low-speed device; 0 if none does.
  std::uint8_t tt_port = 0;    ///< The port of that hub the device is reached through, 1-based.
  bool tt_multi = false;       ///< That hub has a translator per port, and they are on.

  /** @brief The number of hubs in between. */
  [[nodiscard]] constexpr unsigned depth() const noexcept {
    unsigned n = 0;
    for (std::uint32_t p = path; p != 0; p >>= 4)
      ++n;
    return n;
  }
  /** @brief Whether @p o is this device or behind it. */
  [[nodiscard]] constexpr bool contains(const usb_route &o) const noexcept {
    const std::uint32_t mask = (std::uint32_t{1} << (4 * depth())) - 1;
    return root_port == o.root_port && (o.path & mask) == path;
  }
};

/** @brief What a controller needs to know about a hub before it talks to devices behind it. */
struct usb_hub_info {
  std::uint8_t ports = 0;
  std::uint8_t think_time = 0; ///< Of the transaction translator: 0 to 3 (wHubCharacteristics bits 6:5).
  bool multi_tt = false;       ///< One transaction translator per port, and they are on.
};

/** @brief Where a transfer goes: device address + endpoint + how it behaves. */
struct usb_pipe {
  std::uint8_t address = 0;                     ///< 0 = not yet addressed (default control pipe during enumeration).
  std::uint8_t endpoint = 0;                    ///< Endpoint number 0..15, without the direction bit.
  usb_direction direction = usb_direction::out; ///< Ignored for control pipes (taken from the setup packet).
  usb_transfer_type type = usb_transfer_type::control;
  std::uint16_t max_packet = 8;
  usb_speed speed = usb_speed::full;
  std::uint8_t interval = 0; ///< Interrupt/isochronous polling interval as in the endpoint descriptor.
  usb_route route{};
};

struct usb_port_status {
  bool connected = false;
  bool enabled = false;
  bool changed = false; ///< Connect/disconnect happened since the last read (cleared by the read).
  usb_speed speed = usb_speed::full;
};

enum class usb_status : std::uint8_t {
  ok,
  stall,     ///< Endpoint STALLed (protocol error: control request unsupported, MSC command failed ...).
  timeout,   ///< No response / NAK timeout.
  babble,    ///< Device sent more data than the buffer.
  bus_error, ///< CRC, bit stuffing, PID, DMA ... errors.
  cancelled,
  disconnected, ///< The device went away.
};

/** @brief Outcome of one transfer. */
struct usb_completion {
  usb_status status = usb_status::ok;
  std::size_t actual = 0;

  [[nodiscard]] constexpr bool ok() const noexcept { return status == usb_status::ok; }

  /** @brief `actual` on success, else an `error` (stall/bus errors -> `io_error`, timeout -> `timed_out`, gone ->
   * `operation_canceled`). */
  [[nodiscard]] reloco::result<std::size_t> to_result() const noexcept {
    switch (status) {
    case usb_status::ok:
      return actual;
    case usb_status::timeout:
      return reloco::unexpected(reloco::error::timed_out);
    case usb_status::cancelled:
    case usb_status::disconnected:
      return reloco::unexpected(reloco::error::operation_canceled);
    case usb_status::stall:
    case usb_status::babble:
    case usb_status::bus_error:
    default:
      return reloco::unexpected(reloco::error::io_error);
    }
  }
};

/**
 * @brief One transfer in flight. Lives in the awaiting coroutine's frame; the controller driver reads the
 * request fields and calls `complete()` exactly once.
 */
class RELOCO_POINTER usb_transfer {
public:
  usb_pipe pipe;
  usb_setup_packet setup; ///< Control transfers only.
  /** @brief Source for OUT, destination for IN (or the data stage of a control transfer); its size is the bytes to
   * send or the most to receive. May be empty. A host's driver writes it only when `is_in()`, a device's only when
   * not. */
  reloco::span<std::uint8_t> buffer{};

  usb_transfer() noexcept = default;
  usb_transfer(const usb_transfer &) = delete;
  usb_transfer &operator=(const usb_transfer &) = delete;

  /** @brief True for IN transfers, or control transfers whose setup packet is device-to-host. */
  [[nodiscard]] bool is_in() const noexcept {
    return pipe.type == usb_transfer_type::control ? setup.device_to_host() : pipe.direction == usb_direction::in;
  }

  /** @brief Optional observer, called from `complete()` before the waiter resumes (used by `bootldr::usb_stack`).
   * Borrows its callable, which must outlive the transfer in flight. */
  reloco::optional<reloco::function_ref<void(usb_transfer &)>> done_hook{};

  /** @brief Called by the controller driver (IRQ or inline) to finish the transfer; resumes the waiter. */
  void complete(usb_status status, std::size_t actual) noexcept {
    result_ = usb_completion{status, actual};
    if (done_hook)
      (*done_hook)(*this);
    if (state_.exchange(done, std::memory_order_acq_rel) == waiting)
      waiter_.resume();
  }

protected:
  static constexpr std::uint8_t idle = 0;
  static constexpr std::uint8_t waiting = 1;
  static constexpr std::uint8_t done = 2;

  std::atomic<std::uint8_t> state_{idle};
  std::coroutine_handle<> waiter_{};
  usb_completion result_{};
};

/**
 * @brief Awaits a transfer of a controller handle (`usb_host_controller_ref`, `usb_device_controller_ref`): submits it,
 * and cancels it if the waiting coroutine is destroyed first.
 */
template <typename Ref> class [[nodiscard]] RELOCO_POINTER usb_transfer_awaiter : public usb_transfer {
public:
  usb_transfer_awaiter(const Ref &ref RELOCO_LIFETIMEBOUND, const usb_pipe &p, const usb_setup_packet &s,
                       reloco::span<std::uint8_t> buf RELOCO_LIFETIMEBOUND) noexcept
      : ref_(ref) {
    pipe = p;
    setup = s;
    buffer = buf;
  }
  usb_transfer_awaiter(const usb_transfer_awaiter &) = delete;
  usb_transfer_awaiter &operator=(const usb_transfer_awaiter &) = delete;
  usb_transfer_awaiter(usb_transfer_awaiter &&) = delete;
  usb_transfer_awaiter &operator=(usb_transfer_awaiter &&) = delete;
  ~usb_transfer_awaiter() {
    if (submitted_ && state_.load(std::memory_order_acquire) != done)
      ref_.cancel(*this);
  }

  bool await_ready() const noexcept { return false; }
  bool await_suspend(std::coroutine_handle<> h RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    waiter_ = h;
    auto r = ref_.submit(*this);
    if (!r) {
      result_ =
          usb_completion{r.error() == reloco::error::not_found ? usb_status::disconnected : usb_status::bus_error, 0};
      return false;
    }
    submitted_ = true;
    // Completion may already have happened (inline completion, or an IRQ on another CPU).
    return state_.exchange(waiting, std::memory_order_acq_rel) != done;
  }
  usb_completion await_resume() noexcept {
    submitted_ = false;
    return result_;
  }

private:
  const Ref &ref_;
  bool submitted_ = false;
};

} // namespace structo::hw

#endif // RELOCO_HAS_COROUTINES
