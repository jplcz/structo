<!--
SPDX-FileCopyrightText: 2027 Jarosław Pelczar

SPDX-License-Identifier: BSD-2-Clause
-->

# Displays: modes and monitors

`include/structo/display/`

What the firmware of a display controller needs beside the registers of its hardware. Nothing here touches hardware:
it computes, and the caller reads and writes.

It is written for small processors. All of it is integers and has no allocation and no recursion. A core without
multiplication and division, such as RV32I, needs `__mulsi3`, `__muldi3` and `memcpy` from its compiler's library, and no
division. Build with `RELOCO_DISABLE_ASSERT`, so that a failed check is a trap without a text, and with
`-ffunction-sections -fdata-sections -Wl,--gc-sections`, so that only what is used takes space.

## Video modes

`display/video_timing.hpp`

`video_timing` has the numbers of a mode: the pixel clock, and for lines and pictures the visible part, the front porch,
the sync pulse and the back porch. They come from

| Source | How | Space for RV32IC |
|---|---|---|
| CTA-861, the modes of television | `all_modes::cta(16)` | 1.7 KiB |
| VESA DMT, those of computers | `all_modes::dmt(0x52)`, `all_modes::dmt(1920, 1200, 60)` | 1.6 KiB and the formulas |
| A formula: GTF, CVT, and CVT with reduced blanking 1 or 2 | `calculate_timing(timing_formula::cvt_reduced, 2560, 1440, 144'000)` | 1.3 KiB |
| The monitor | [its EDID](#what-the-monitor-says) | |

The tables are written by `scripts/gen_video_modes.py` from what `edid-decode` knows.

`output_limits` says what the hardware can do, and `mode_picker` keeps the best of the modes that it is offered, so there
is no list of them:

```cpp
structo::display::output_limits limits;
limits.max_pixel_khz = 340'000; // the least of the PLL, the link, and what the memory can deliver
limits.max_field = 8191;        // the registers have 13 bits
structo::display::mode_picker picker(limits);
picker.offer(mode, notes);      // for each mode of the monitor
const auto mode = picker.best().value_or(structo::display::safe_mode());
```

The best one is what the monitor prefers, then the native size of its panel, then the largest and the fastest. With a
`mode_wish` it is the size and rate that the user asked for, if the monitor has the size.

Modes with interlacing can be described, but are only picked if `output_limits::interlaced` is set. The formulas do not
make any, and CVT's reduced blanking version 3 is missing.

## What the monitor says

`display/edid.hpp`

A monitor has a table of itself, the EDID: blocks of 128 bytes, read over I2C (address 0x50) or the AUX channel of
DisplayPort. `edid_reader` takes them one by one, so the firmware needs space for one only, and gives on each mode as it
is found:

```cpp
structo::display::edid_reader<structo::display::tv_modes> reader;
auto offer = [&picker](const auto &mode, const auto &notes) { picker.offer(mode, notes); };
for (unsigned i = 0; i < reader.blocks(); ++i) {
  RELOCO_RETURN_IF_ERROR(read_block(i, block));
  if (!reader.add(block.as_span(), offer) && i == 0)
    break; // no EDID: safe_mode()
}
```

`reader.info()` has the rest: name, size, colours, sound, HDR, and what HDMI can do, such as the fastest clock on the
cable (`hdmi.max_tmds_khz`), which belongs into the `output_limits`. This comes from the extensions, so read them all,
set the limits, and then give the modes to the picker in a second pass, if the blocks can be read again.

The template parameter says which tables of standard modes there are. An EDID names many of its modes only by a number:

| | Modes that are found | Code and tables, RV32IC |
|---|---|---|
| `edid_reader<all_modes>` | all | 12.5 KiB |
| `edid_reader<tv_modes>` | those described in full, and those with a number of CTA-861 | 8.3 KiB |
| `edid_reader<no_modes>` | only those described in full | 5.6 KiB |

This is with the picker, and 180 bytes of memory for both.

What is read: EDID 1.0 to 1.4, CTA-861 revisions 1 to 3, and of DisplayID the detailed timings (types 1 and 7) and the
lists of standard modes. What is not: old modes of IBM and Apple, 3D, and the other types of DisplayID.

Many EDIDs are wrong somewhere. The bytes never make the reader look outside of the block, and it uses what does make
sense: a bad extension is left out, and so is a mode without a size. A pause that is too short for its sync pulse is
made longer, as Linux does. Modes that the hardware cannot do are found too: always check with `output_limits`.

`display/edid_writer.hpp` makes an EDID 1.4, for tests, simulators and devices that receive video. Nobody forbids 1.4
for HDMI in practice, but its specification asks for 1.3.

## What the source says

`display/infoframe.hpp`

A monitor must be told what the numbers of the pixels mean. `best_format()` chooses RGB with the range of numbers that
the monitor expects: televisions take 16 as black for their own modes, unless their EDID says that they can be told
otherwise. If the range is wrong, the picture is grey or loses its dark parts.

| | HDMI | DisplayPort |
|---|---|---|
| Encoding, colours, range | `avi_infoframe()`, with each picture | the bits of the MSA, or `vsc_packet()` for BT.2020 and YCbCr 4:2:0 |
| 4K up to 30 Hz, for monitors of HDMI 1.4 | `hdmi_vendor_infoframe()`, if it gives one | |
| Who sends | `spd_infoframe()` | |
| Sound (PCM) | `audio_infoframe()` | `audio_packet()` |
| HDR | `hdr_infoframe()` | `hdr_packet()` |
| Without delay, for games | `low_latency_infoframe()` | |

A `hdmi_packet` has the header of 3 bytes and the body of 28 with the checksum, a `dp_packet` has 4 and 32. What follows
them on the cable for error correction is the work of the hardware. A DVI monitor (`info().hdmi.hdmi` is false) must not
get any.

Not here: the packet that announces more than 8 bits per colour in HDMI, which follows the pixels' phase and so comes
from the hardware, and the clock packets of its sound.

## The AUX channel of DisplayPort

`display/dp_aux.hpp`

A DisplayPort source reads and sets registers of the monitor (the DPCD) over a slow pair of wires, and its EDID too.
One message has up to 16 bytes, and the monitor may answer that it is busy. `dp_aux` needs two functions of the
hardware:

```cpp
struct my_port {
  reloco::result<std::size_t> exchange(reloco::span<const std::byte> request, reloco::span<std::byte> reply);
  void wait_us(std::uint32_t time);
};
structo::display::dp_aux<my_port> aux(port);
RELOCO_RETURN_IF_ERROR(aux.read_edid(0, block.as_span()));
```

`exchange()` sends the bytes of the request as they are, with the header, and gives the size of the reply with its first
byte. If no reply comes in 400 microseconds, or a garbled one, the error is `timed_out`. Any other error is one of the
hardware, and ends the transfer.

| Error | Meaning |
|---|---|
| `timed_out` | Nobody is there, or the monitor was busy for 32 tries |
| `io_error` | The monitor refuses: it does not have this register, block or device |
| `protocol_error` | The replies make no sense |

`dp_aux` waits until a transfer is done. To do other things meanwhile, use `aux_message`: send `request()`, and give it
the reply from the interrupt. It answers with what comes next.

Some cases that are easily missed: a busy I2C bus must not get a write twice, so it is only asked for the state. It may
give fewer bytes than were asked for. And it must be freed after an error too, or the next read of the EDID fails.

## The link of DisplayPort

`display/dp_link.hpp`

Source and monitor must first agree on a rate, a number of lanes and the strength of the signal. The source sends
patterns, and the monitor tells in its registers what it sees and what it would like to have. `dp_link` needs three more
functions of the hardware than `dp_aux`:

| Function | |
|---|---|
| `set_link(rate, lanes)` | 6, 10, 20 or 30 in units of 0.27 Gbit/s, and 1, 2 or 4. It returns when the clock is stable. |
| `set_pattern(pattern)` | What all lanes send |
| `set_level(lane, level)` | Swing and pre-emphasis of one lane |

```cpp
structo::display::dp_link<my_port> link(port, source);
RELOCO_RETURN_IF_ERROR(link.connect());                    // what can it do? and wake up
RELOCO_ASSIGN_OR_RETURN(const auto got, link.train());
limits.max_pixel_khz = got.max_pixel_khz(24);              // then choose the mode
if (const auto stream = stream_for(mode, got, format))     // the MSA, and M and N of the clock
  send(*stream);
```

`train()` begins with the fastest link that both sides can do. If the monitor does not understand it, slower rates
follow, and then the same rates with half of the lanes, as a broken lane is often the cause. So a bad cable gives a
smaller picture and not none.

After a short pulse on the hot-plug wire, call `check()`. If `link_good` is false, train again, with the picture off. If
`monitor_changed` is true, a monitor was plugged into an adapter or out of it.

All calls return when they are done. A training that works at once needs about a millisecond, or 32 with a slow monitor.

Not here: several monitors on one connector (MST), compression (DSC), content protection, and the rates of
DisplayPort 2.0.
