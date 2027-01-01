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
| The monitor | its EDID | |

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
