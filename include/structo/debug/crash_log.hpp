// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file crash_log.hpp
 * @brief `structo::debug::save_log`: the end of what is in a `log_ring_sink` as the log of a crash dump. C++20, as the
 * sink is.
 */

#include "../log_ring_sink.hpp"
#include "crash_dump.hpp"

#include <reloco/array.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::debug {

/**
 * @brief Moves the records of @p sink into @p dump, one line each: `12.345678 warning net: no carrier`. Keeps the last
 * @p limit bytes. False if the crash left the sink locked, or something did not fit.
 */
template <typename Lock>
bool save_log(crash_writer &dump, const log_ring_sink<Lock> &sink, std::size_t limit) noexcept {
  auto held = sink.try_lock();
  if (!held)
    return false;
  log_ring_state &records = **held;
  return dump.log(limit, [&records](auto &&put) noexcept {
    const auto part = [&put](const log_ring_text &text, std::size_t at, std::size_t size) noexcept {
      reloco::array<char, 64> piece{};
      while (size != 0) {
        const std::size_t n = text.copy_to(at, piece.as_span().first(size < piece.size() ? size : piece.size()));
        if (n == 0)
          return;
        put(reloco::string_view(reloco::span<const char>(piece).first(n)));
        at += n;
        size -= n;
      }
    };
    const auto number = [&put](std::uint64_t v, std::size_t least) noexcept {
      reloco::array<char, 20> s{};
      std::size_t at = s.size();
      do {
        s[--at] = static_cast<char>('0' + v % 10);
        v /= 10;
      } while (v != 0 || reloco::saturating_sum(at, least) > s.size());
      put(reloco::string_view(s.data(), s.size()).substr(at));
    };
    for (;;) {
      const auto more = records.read_one([&](const log_ring_header &h, const log_ring_text &text) noexcept {
        const auto time = h.time.duration_since(microfmt::instant{});
        number(time.as_secs(), 1);
        put(".");
        number(time.subsec_nanos() / 1000, 6);
        put(" ");
        put(to_string_view(h.level()));
        put(" ");
        if (h.name_len != 0) {
          part(text, 0, h.name_len);
          put(": ");
        }
        part(text, std::size_t{h.name_len} + h.file_len, h.message_len);
        put("\n");
      });
      if (!more || !*more)
        return;
    }
  });
}

} // namespace structo::debug
