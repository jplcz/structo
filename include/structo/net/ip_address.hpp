// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file ip_address.hpp
 * @brief `structo::net::ip_address`: an IPv4 or an IPv6 address, as sockets take them, and packets of either kind.
 * C++20 only.
 *
 * @code
 * structo::net::ip_address a = structo::net::ipv4_address{10, 0, 0, 1};
 * a = structo::net::ipv6_address{0x2001, 0xdb8, 0, 0, 0, 0, 0, 1};
 * if (const auto v6 = a.ipv6()) use(*v6);
 * @endcode
 */

#include "ipv6.hpp"

#if RELOCO_HAS_COROUTINES

#include <reloco/optional.hpp>

namespace structo::net {

class ip_address {
public:
  /** @brief 0.0.0.0. */
  constexpr ip_address() noexcept = default;
  constexpr ip_address(const ipv4_address &a) noexcept {
    for (std::size_t i = 0; i < 4; ++i)
      bytes_[i] = a.octets[i];
  }
  constexpr ip_address(const ipv6_address &a) noexcept : bytes_(a.octets), v6_(true) {}
  constexpr ip_address(std::uint8_t a, std::uint8_t b, std::uint8_t c, std::uint8_t d) noexcept
      : ip_address(ipv4_address(a, b, c, d)) {}

  [[nodiscard]] constexpr bool is_ipv4() const noexcept { return !v6_; }
  [[nodiscard]] constexpr bool is_ipv6() const noexcept { return v6_; }
  /** @brief The address, if it is an IPv4 one. */
  [[nodiscard]] constexpr reloco::optional<ipv4_address> ipv4() const noexcept {
    if (v6_)
      return reloco::nullopt;
    return ipv4_address(bytes_[0], bytes_[1], bytes_[2], bytes_[3]);
  }
  /** @brief The address, if it is an IPv6 one. */
  [[nodiscard]] constexpr reloco::optional<ipv6_address> ipv6() const noexcept {
    if (!v6_)
      return reloco::nullopt;
    return ipv6_address(bytes_);
  }
  /** @brief Its 4 or 16 bytes. */
  [[nodiscard]] constexpr span<const std::uint8_t> octets() const noexcept RELOCO_LIFETIMEBOUND {
    return bytes_.as_span().first(v6_ ? 16 : 4);
  }
  [[nodiscard]] constexpr bool is_unspecified() const noexcept { return bytes_ == reloco::array<std::uint8_t, 16>{}; }
  [[nodiscard]] constexpr bool is_multicast() const noexcept {
    return v6_ ? bytes_[0] == 0xFF : (bytes_[0] & 0xF0) == 0xE0;
  }

  [[nodiscard]] friend constexpr bool operator==(const ip_address &a, const ip_address &b) noexcept {
    return a.v6_ == b.v6_ && a.bytes_ == b.bytes_;
  }
  [[nodiscard]] friend constexpr bool operator!=(const ip_address &a, const ip_address &b) noexcept {
    return !(a == b);
  }

private:
  reloco::array<std::uint8_t, 16> bytes_{};
  bool v6_ = false;
};

/** @brief Partial sum of the pseudo-header of TCP and UDP for either kind of address; both are of the same. */
[[nodiscard]] constexpr std::uint32_t ip_pseudo_header_sum(const ip_address &src, const ip_address &dst,
                                                           std::uint8_t protocol, std::size_t length) noexcept {
  std::uint32_t sum = protocol + static_cast<std::uint32_t>(length >> 16) + static_cast<std::uint32_t>(length & 0xFFFF);
  for (const span<const std::uint8_t> a : {src.octets(), dst.octets()})
    for (std::size_t i = 0; i + 1 < a.size(); i += 2)
      sum += static_cast<std::uint32_t>((a[i] << 8) | a[i + 1]);
  return sum;
}

/** @brief A received IPv4 or IPv6 packet; `payload` views the buffer it was received into. */
struct RELOCO_POINTER ip_packet {
  std::uint8_t protocol = 0;
  ip_address src{};
  ip_address dst{};
  span<const std::uint8_t> payload{};

  constexpr ip_packet() noexcept = default;
  constexpr ip_packet(const ipv4_packet &p) noexcept
      : protocol(p.header.protocol), src(p.header.src), dst(p.header.dst), payload(p.payload) {}
  constexpr ip_packet(const ipv6_packet &p) noexcept
      : protocol(p.header.protocol), src(p.header.src), dst(p.header.dst), payload(p.payload) {}
};

} // namespace structo::net

#endif // RELOCO_HAS_COROUTINES
