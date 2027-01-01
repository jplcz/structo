#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2027 Jarosław Pelczar
#
# SPDX-License-Identifier: BSD-2-Clause
"""Writes include/structo/display/detail/video_mode_tables.hpp, the standard video modes, from what edid-decode knows.

  scripts/gen_video_modes.py            write the file
  scripts/gen_video_modes.py --check    fail if it would change

It needs edid-decode (v4l-utils) and clang-format. The tables are small, for processors with little memory: modes of
CTA-861 share their shapes and clocks, and modes of VESA's DMT that CVT gives are only named there.
"""

import pathlib
import re
import shutil
import subprocess
import sys

OUT = pathlib.Path(__file__).resolve().parent.parent / "include/structo/display/detail/video_mode_tables.hpp"
ASPECTS = ["4:3", "16:9", "64:27", "256:135"]


def ask(*args):
    """One mode of edid-decode: (width, height, interlaced, rate, aspect, kHz, reduced, 6 times, 2 polarities)."""
    text = subprocess.run(["edid-decode", *args], capture_output=True, text=True, check=False).stdout
    m = re.search(
        r"(\d+)x(\d+)(i?)\s+([\d.]+) Hz\s+(\S+)\s+[\d.]+ kHz\s+([\d.]+) MHz(.*)\n"
        r"\s+Hfront\s+(\d+) Hsync\s+(\d+) Hback\s+(\d+) Hpol (\S).*\n"
        r"\s+Vfront\s+(\d+) Vsync\s+(\d+) Vback\s+(\d+) Vpol (\S)", text)
    if not m:
        return None
    g = m.groups()
    times = [int(x) for x in g[7:10] + g[11:14]]
    # A border is black, but neither part of the picture nor of the pauses: here it belongs to the pauses.
    for first, name in ((0, "Hborder"), (3, "Vborder")):
        border = re.search(name + r"\s+(\d+)", text)
        times[first] += int(border[1]) if border else 0
        times[first + 2] += int(border[1]) if border else 0
    times = tuple(times)
    width, height = int(g[0]) + sum(times[:3]), int(g[1]) + sum(times[3:])
    if g[2] != "i" and abs(float(g[5]) * 1e6 / (width * height) - float(g[3])) > 0.01:
        sys.exit(f"{args}: the times do not give the rate")
    return {"size": (int(g[0]), int(g[1])), "interlaced": g[2] == "i", "rate": round(float(g[3])), "aspect": g[4],
            "khz": round(float(g[5]) * 1000), "reduced": "RB" in g[6], "times": times,
            "pol": (g[10] == "P", g[14] == "P")}


def same(a, b):
    """Whether two modes are the same signal."""
    return b is not None and all(a[k] == b[k] for k in ("size", "interlaced", "khz", "times", "pol"))


def flags(mode):
    """The bits of `mode_shape::flags`."""
    return mode["pol"][0] | mode["pol"][1] << 1 | mode["interlaced"] << 2 | mode["reduced"] << 3


def shape(mode):
    """The fields of a mode_shape."""
    return (*mode["size"], *mode["times"], flags(mode) & 7)


def text_of_tables():
    """The whole header."""
    vics = {v: ask("--vic", str(v)) for v in range(1, 256)}
    vics = {v: m for v, m in vics.items() if m}
    assert list(vics) == [*range(1, 128), *range(193, 220)], "the codes are no longer what the lookup expects"
    shapes = sorted({shape(m) for m in vics.values()})
    clocks = sorted({m["khz"] for m in vics.values()})
    assert len(shapes) <= 64
    codes = [(shapes.index(shape(m)) | ASPECTS.index(m["aspect"]) << 6, clocks.index(m["khz"])) for m in vics.values()]

    explicit, computed = [], []
    for number in range(1, 256):
        mode = ask("--dmt", hex(number))
        if not mode:
            continue
        w, h = mode["size"]
        for method, options in (("cvt", ""), ("cvt_reduced", ",rb=1"), ("cvt_reduced_2", ",rb=2"),
                                ("cvt_reduced_2_video", ",rb=2,alt")):
            if same(mode, ask("--cvt", f"w={w},h={h},fps={mode['rate']}{options}")):
                computed.append((number, method, w, h, mode["rate"]))
                break
        else:
            explicit.append((number, mode))

    out = [HEAD]
    out.append(f"inline constexpr reloco::array<mode_shape, {len(shapes)}> cta_shapes{{{{")
    out += [f"    {{{', '.join(map(str, s))}}}," for s in shapes]
    out.append("}};\n\n/** @brief Pixel clocks of them in kHz. */")
    out.append(f"inline constexpr reloco::array<std::uint32_t, {len(clocks)}> cta_clocks{{{{{', '.join(map(str, clocks))}}}}};")
    out.append("\n/** @brief The modes 1 to 127 and then 193 to 219. */")
    out.append(f"inline constexpr reloco::array<cta_code, {len(codes)}> cta_codes{{{{")
    out.append("    " + ", ".join(f"{{{a}, {b}}}" for a, b in codes) + "}};")
    out.append("\n/** @brief The modes of DMT that no formula gives. */")
    out.append(f"inline constexpr reloco::array<dmt_mode, {len(explicit)}> dmt_modes{{{{")
    for number, m in explicit:
        out.append(f"    {{{m['khz']}, {{{', '.join(map(str, (*m['size'], *m['times'], flags(m))))}}}, {number:#04x}}},")
    out.append("}};\n\n/** @brief The modes of DMT that are made by CVT. */")
    out.append(f"inline constexpr reloco::array<dmt_formula, {len(computed)}> dmt_formulas{{{{")
    out += [f"    {{{w}, {h}, {rate}, {number:#04x}, timing_formula::{how}}}," for number, how, w, h, rate in computed]
    out.append("}};\n\n} // namespace structo::display::detail\n")
    return "\n".join(out)


HEAD = """// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file video_mode_tables.hpp
 * @brief The standard video modes of CTA-861 and VESA DMT. Written by scripts/gen_video_modes.py: do not edit.
 */

#include <reloco/array.hpp>
#include <structo/display/detail/timing_formula.hpp>

#include <cstdint>

namespace structo::display::detail {

/** @brief What modes with several clocks have in common. Vertical times of interlaced ones are those of a field. */
struct mode_shape {
  std::uint16_t h_active, v_active, h_front, h_sync, h_back, v_front, v_sync, v_back;
  std::uint8_t flags; ///< Bit 0: hsync is positive, 1: vsync is, 2: interlaced, 3: reduced blanking.
};
/** @brief A mode of CTA-861: bits 5-0 the shape, 7-6 the aspect ratio; and which clock. */
struct cta_code {
  std::uint8_t shape_and_aspect, clock;
};
/** @brief A mode of DMT with its number there. */
struct dmt_mode {
  std::uint32_t pixel_khz;
  mode_shape shape;
  std::uint8_t id;
};
/** @brief A mode of DMT that can be calculated. */
struct dmt_formula {
  std::uint16_t h_active, v_active;
  std::uint8_t hz, id;
  timing_formula formula;
};

/** @brief The shapes of the modes of CTA-861. */"""


def main():
    """Writes or checks the file."""
    formatter = next((f for f in ("clang-format-24", "clang-format") if shutil.which(f)), None)
    if not shutil.which("edid-decode") or not formatter:
        sys.exit("gen_video_modes.py: edid-decode and clang-format are needed")
    text = subprocess.run([formatter, f"--assume-filename={OUT}"], input=text_of_tables(), capture_output=True,
                          text=True, check=True).stdout
    if "--check" in sys.argv[1:]:
        sys.exit(0 if OUT.read_text() == text else f"{OUT} is not what this script writes")
    OUT.write_text(text)


if __name__ == "__main__":
    main()
