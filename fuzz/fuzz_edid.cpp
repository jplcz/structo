// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// The reader of EDIDs (display/edid.hpp) with any blocks, and edid_writer.hpp with any modes.
//
// Input: blocks of 128 bytes. Their header and checksums are set right, so that the fuzzer gets behind them. Modes that
// are found must be such that nothing overflows, and one that can be written again must be read as the same.

#include "fuzz_common.hpp"

#include <structo/display/edid.hpp>
#include <structo/display/edid_writer.hpp>

namespace {

using namespace structo::display;
using structo_fuzz::check;
using block = reloco::array<std::byte, edid_block_size>;

/** Writes @p t as the only mode of an EDID and reads it again. */
void again(const video_timing &t) {
  block b{};
  edid_info about;
  about.manufacturer = edid_text("FUZ");
  const reloco::array<video_timing, 1> modes{{t}};
  if (!write_edid_base(b.as_span(), about, modes.as_span(), 0))
    return; // too large for an EDID
  unsigned same = 0;
  auto look = [&same, &t](const video_timing &r, const mode_notes &n) {
    if (n.preferred && r.same_signal(t))
      ++same;
  };
  edid_reader<tv_modes> reader;
  check(reader.add(b.as_span(), look).has_value(), "what was written can be read");
  check(same == 1, "and has the mode");
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size) {
  RELOCO_UNSAFE("the fuzzer passes size readable bytes at data") {
    structo_fuzz::input in(reloco::span<const std::uint8_t>(data, size).as_bytes());
    edid_reader<> reader;
    mode_picker picker;
    unsigned modes = 0;
    auto look = [&modes, &picker](const video_timing &t, const mode_notes &n) {
      ++modes;
      check(t.pixel_khz != 0 && t.h_active != 0 && t.v_active != 0, "a mode has a size and a clock");
      check(t.h_total() > t.h_active && t.v_total() > t.v_active, "and pauses");
      check(!n.only_420 || n.ycbcr420, "the notes make sense");
      picker.offer(t, n);
      if (modes % 16 == 1)
        again(t);
    };
    for (unsigned count = 0; !in.empty() && count < 6; ++count) {
      block b{};
      for (std::size_t i = 0; i < b.size(); ++i)
        b[i] = static_cast<std::byte>(in.byte());
      if (count == 0) {
        for (std::size_t i = 0; i < 8; ++i)
          b[i] = i == 0 || i == 7 ? std::byte{0} : std::byte{0xFF};
        b[18] = std::byte{1};
      }
      structo::display::detail::write_checksum(b.as_span());
      const auto read = reader.add(b.as_span(), look);
      check(read.has_value() || count != 0, "the base block is read");
    }
    const edid_info &i = reader.info();
    check(i.name.view().size() <= 13 && i.manufacturer.view().size() <= 3, "the texts have their sizes");
    check(i.audio_formats <= i.audio.size(), "and so has the list of formats");
    structo_fuzz::touch(i.name.view());
    if (const auto best = picker.best())
      check(best->refresh_mhz() == 0 || best->line_hz() != 0 || best->v_total() < 1000, "the numbers can be computed");
  }
  return 0;
}
