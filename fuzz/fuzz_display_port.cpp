// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// The AUX channel and the link of DisplayPort (display/dp_aux.hpp, display/dp_link.hpp) with a monitor that gives any
// replies.
//
// Input: for each reply a byte with its size, and its bytes. Once the input has ended the monitor is silent.

#include "fuzz_common.hpp"

#include <structo/display/dp_link.hpp>

namespace {

using namespace structo::display;
using structo_fuzz::check;

/** Hardware that hands out the replies. */
struct RELOCO_POINTER port {
  structo_fuzz::input &in;

  reloco::result<std::size_t> exchange(reloco::span<const std::byte> request, reloco::span<std::byte> reply) {
    check(request.size() >= 3 && request.size() <= aux_message::max_request, "a request has its size");
    structo_fuzz::touch(request);
    if (in.empty())
      return reloco::unexpected(reloco::error::timed_out);
    // Most replies are good, so that the fuzzer gets on. 0x80: any code.
    const unsigned kind = in.byte();
    const std::size_t wanted = request.size() == 4 ? std::to_integer<std::size_t>(request[3]) + 1 : 0;
    const std::size_t size = (kind & 0x40U) != 0 ? kind & 15U : wanted;
    reply[0] = (kind & 0x80U) != 0 ? static_cast<std::byte>(in.byte()) : std::byte{0};
    for (std::size_t i = 0; i < size && i + 1 < reply.size(); ++i)
      reply[i + 1] = static_cast<std::byte>(in.byte());
    return size + 1;
  }
  void wait_us(std::uint32_t time) { check(time <= 16'000, "never waits long"); }
  void set_link(std::uint8_t rate, std::uint8_t lanes) {
    check((rate == 6 || rate == 10 || rate == 20 || rate == 30) && (lanes == 1 || lanes == 2 || lanes == 4),
          "a link that there is");
  }
  void set_pattern(dp_pattern) {}
  void set_level(std::uint8_t lane, dp_level level) {
    check(lane < 4 && level.swing + level.pre_emphasis <= 3, "a level that there is");
  }
};

/** One input. */
void run(reloco::span<const std::byte> bytes) {
  structo_fuzz::input in(bytes);
  dp_source source;
  const unsigned first = in.byte();
  source.max_swing = static_cast<std::uint8_t>(first & 3U);
  source.max_pre_emphasis = static_cast<std::uint8_t>(first >> 2U & 3U);
  source.spread = (first & 16U) != 0;
  port hardware{in};
  dp_link<port> link(hardware, source);
  reloco::array<std::byte, 128> block{};
  if (link.aux().read_edid(static_cast<std::uint8_t>(first >> 5U), block.as_span()))
    structo_fuzz::touch(reloco::span<const std::byte>(block));
  if (!link.connect())
    return;
  const auto got = link.train();
  if (got) {
    check(got->rate <= link.best().rate && got->lanes <= link.best().lanes, "both sides can do it");
    check(got->carries(got->max_pixel_khz(24), 24), "the limit fits through");
  }
  static_cast<void>(link.check());
}

} // namespace

STRUCTO_FUZZ_TARGET(run)
