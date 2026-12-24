#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause
"""Converts a TTF/OTF font (rasterized) or a BDF bitmap font (copied as-is, no resampling) into a bitmap `Font` header compatible with
structo::hw::framebuffer_console's `Font` trait
(include/structo/hw/framebuffer_console.hpp).

The trait packs every glyph row into a single `std::uint8_t` (bit 7 =
leftmost pixel), so generated glyphs are at most 8 pixels wide; the
height is configurable (8, 16, and similar classic bitmap-font sizes
all work). This is a general-purpose developer tool: point it at any
font file you have the rights to use this way and it will produce a
ready-to-include header -- it is not specific to any one font shipped
with structo.

Requires Pillow (`pip install Pillow`) for TTF/OTF input; Pillow's FreeType-backed
text rendering is used to rasterize each glyph. BDF input (`--bdf`, e.g. Terminus or
Spleen) needs no extra packages and is the better choice when a hand-drawn bitmap
font exists, since nothing is resampled.

Example:
    ./scripts/ttf_to_font_header.py \\
        --font /usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf \\
        --height 16 \\
        --struct-name dejavu_sans_mono_8x16 \\
        --namespace structo::examples::fonts \\
        --font-name "DejaVu Sans Mono" \\
        --font-license "Bitstream Vera License (permissive; see DejaVu Fonts License)" \\
        --font-source "https://dejavu-fonts.github.io/" \\
        --output examples/fonts/dejavu_sans_mono_8x16_font.hpp

    ./scripts/ttf_to_font_header.py \\
        --bdf terminus-font-4.49.1/ter-u16n.bdf \\
        --struct-name terminus_8x16 \\
        --namespace structo::examples::fonts \\
        --font-name "Terminus 16 Normal" --font-license "SIL OFL 1.1" \\
        --output examples/fonts/terminus_8x16_font.hpp
"""

from __future__ import annotations

import argparse
import datetime
import sys
from pathlib import Path

try:
    from PIL import Image, ImageDraw, ImageFont
except ImportError:  # pragma: no cover - environment-dependent
    Image = ImageDraw = ImageFont = None  # only needed for TTF/OTF input


def parse_codepoint(value: str) -> int:
    """Parses --first/--last: a single literal character or an int
    (decimal or 0x-prefixed hex)."""
    if len(value) == 1:
        return ord(value)
    return int(value, 0)


def render_glyph_rows(
    font: "ImageFont.FreeTypeFont",
    ch: str,
    width: int,
    height: int,
    threshold: int,
    x_offset: int,
    y_offset: int,
    advance_width: int,
) -> list[int]:
    """Rasterizes one character at the font's natural (monospace)
    advance width and `height`, then resamples down (or up) to the
    requested `width x height` cell -- so every glyph is condensed by
    the same ratio instead of being clipped on one side -- and packs
    each row into a byte with bit 7 as the leftmost pixel."""
    image = Image.new("L", (advance_width, height), 0)
    draw = ImageDraw.Draw(image)
    draw.text((x_offset, y_offset), ch, font=font, fill=255)
    if advance_width != width:
        image = image.resize((width, height), Image.LANCZOS)
    rows = []
    for y in range(height):
        byte = 0
        for x in range(width):
            if image.getpixel((x, y)) >= threshold:
                byte |= 0x80 >> x
        rows.append(byte)
    return rows


# Named character sets for --charset: lists of inclusive code point ranges.
CHARSETS: dict[str, list[tuple[int, int]]] = {
    "ascii": [(0x20, 0x7E)],
    # What a text UI draws: Latin (with Latin-1 and Extended-A), Greek, Cyrillic, typographic punctuation, the euro,
    # arrows, mathematical operators, technical symbols, box drawing, block elements, geometric shapes, assorted
    # symbols and dingbats (check marks), and the replacement character.
    "console": [
        (0x20, 0x7E), (0xA0, 0x17F), (0x192, 0x192), (0x218, 0x21B), (0x2C6, 0x2DD), (0x370, 0x3FF),
        (0x400, 0x4FF), (0x2010, 0x205E), (0x20A0, 0x20BF), (0x2100, 0x215F), (0x2190, 0x21FF), (0x2200, 0x22FF),
        (0x2300, 0x23FF), (0x2400, 0x243F), (0x2500, 0x25FF), (0x2600, 0x26FF), (0x2700, 0x27BF),
        (0xFFFD, 0xFFFD),
    ],
}


def parse_ranges(value: str) -> list[tuple[int, int]]:
    """Parses --ranges: comma-separated code points or FIRST-LAST ranges (decimal or 0x-prefixed hex)."""
    out = []
    for part in value.split(","):
        part = part.strip()
        if not part:
            continue
        if "-" in part[1:]:
            a, b = part.split("-", 1) if not part.startswith("-") else (part, part)
            out.append((int(a, 0), int(b, 0)))
        else:
            out.append((int(part, 0), int(part, 0)))
    return out


def load_bdf_all(path: str) -> tuple[int, int, dict[int, list[int]]]:
    """Reads a BDF bitmap font; returns (width, height, {code point: glyph rows}) for every encoded glyph.
    Glyphs are placed in the font's bounding-box cell using their BBX offsets."""
    cell_w = cell_h = cell_xoff = cell_yoff = 0
    glyphs: dict[int, list[int]] = {}
    enc = -1
    bbx = (0, 0, 0, 0)
    reading = False
    rows: list[int] = []
    for line in Path(path).read_text(encoding="latin-1").splitlines():
        parts = line.split()
        if not parts:
            continue
        key = parts[0]
        if reading:
            if key == "ENDCHAR":
                reading = False
                if enc >= 0:
                    w, h, xoff, yoff = bbx
                    shift = xoff - cell_xoff
                    top = cell_yoff + cell_h - (yoff + h)
                    out = [0] * cell_h
                    for r, bits in enumerate(rows):
                        y = top + r
                        if 0 <= y < cell_h:
                            out[y] = (bits >> shift if shift >= 0 else bits << -shift) & 0xFF
                    glyphs[enc] = out
            else:
                # Rows are hex, left-aligned; fonts up to 8 wide use exactly one byte per row.
                rows.append(int(key[:2], 16))
        elif key == "FONTBOUNDINGBOX":
            cell_w, cell_h, cell_xoff, cell_yoff = (int(v) for v in parts[1:5])
        elif key == "ENCODING":
            enc = int(parts[1])
        elif key == "BBX":
            bbx = tuple(int(v) for v in parts[1:5])  # type: ignore[assignment]
        elif key == "BITMAP":
            reading = True
            rows = []
    if not 1 <= cell_w <= 8:
        sys.exit(f"error: {path}: cell width {cell_w} is not 1-8 (one row = one uint8_t)")
    return cell_w, cell_h, glyphs


def load_bdf(path: str, first: int, last: int) -> tuple[int, int, list[list[int]]]:
    """Reads a BDF bitmap font; returns (width, height, glyph rows for first..last); characters the
    font lacks stay blank."""
    cell_w, cell_h, glyphs = load_bdf_all(path)
    blank = [0] * cell_h
    return cell_w, cell_h, [glyphs.get(c, blank) for c in range(first, last + 1)]


def glyph_art(rows: list[int], width: int) -> list[str]:
    """Renders a glyph's bytes as a '#'/'.' ASCII-art comment block."""
    art = []
    for byte in rows:
        line = "".join("#" if byte & (0x80 >> x) else "." for x in range(width))
        art.append(line)
    return art


def char_label(code: int) -> str:
    if code > 0xFF:
        return f"U+{code:04X} {chr(code)}"
    ch = chr(code)
    if ch == "\\":
        printable = "'\\\\'"
    elif ch == "'":
        printable = "'\\''"
    elif 0x20 < code < 0x7F:
        printable = f"'{ch}'"
    else:
        printable = "(non-printable)"
    return f"0x{code:02X} {printable}"


def format_header(args: argparse.Namespace, first: int, last: int, glyphs: list[list[int]]) -> str:
    width = args.width
    height = args.height
    count = last - first + 1
    now = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%d")

    lines: list[str] = []
    lines.append("// clang-format off")
    lines.append("//")
    source_file = args.bdf or args.font
    lines.append(f"// GENERATED FILE -- produced by scripts/ttf_to_font_header.py on {now}.")
    lines.append("// Do not hand-edit; re-run the generator against the source font instead.")
    lines.append("//")
    if args.font_name:
        lines.append(f"//   Source font:  {args.font_name}")
    lines.append(f"//   Source file:  {Path(source_file).name}")
    if args.font_source:
        lines.append(f"//   Upstream:     {args.font_source}")
    if args.font_license:
        lines.append(f"//   License:      {args.font_license}")
        if args.bdf:
            lines.append("//   The embedded glyph bitmaps below are copied from that bitmap font;")
            lines.append("//   keep the upstream copyright/license notice with any redistribution.")
        else:
            lines.append("//   The embedded glyph bitmaps below are a mechanically-rasterized,")
            lines.append("//   low-resolution derivative of that font's outlines; confirm this")
            lines.append("//   license permits this kind of redistribution/embedding before use.")
    lines.append(f"//   Glyph size:   {width}x{height} pixels, bit 7 (MSB) = leftmost pixel")
    lines.append(f"//   Char range:   0x{first:02X}-0x{last:02X}")
    lines.append("// clang-format on")
    lines.append("")
    lines.append("#pragma once")
    lines.append("")
    lines.append(f"/** @file {Path(args.output).name}")
    lines.append(f" * @brief Generated {width}x{height} bitmap `Font` (see")
    lines.append(" * `structo::hw::framebuffer_console`'s `Font` trait in")
    lines.append(" * `structo/hw/framebuffer_console.hpp`) for the font named above.")
    lines.append(" * Produced by `scripts/ttf_to_font_header.py`; see that script's")
    lines.append(" * `--help` to regenerate this file or convert a different font.")
    lines.append(" */")
    lines.append("")
    lines.append("#include <cstddef>")
    lines.append("#include <cstdint>")
    lines.append("#include <reloco/array.hpp>")
    lines.append("#include <reloco/optional.hpp>")
    lines.append("#include <reloco/optional_ref.hpp>")
    lines.append("")

    namespaces = [n for n in args.namespace.split("::") if n]
    for ns in namespaces:
        lines.append(f"namespace {ns} {{")
    if namespaces:
        lines.append("")

    lines.append(f"/** @brief {width}x{height} bitmap font generated from "
                  f"{args.font_name or Path(source_file).name}. */")
    lines.append(f"struct {args.struct_name} {{")
    lines.append(f"  static constexpr std::size_t glyph_width = {width};")
    lines.append(f"  static constexpr std::size_t glyph_height = {height};")
    lines.append("  /** @brief One glyph: `glyph_height` rows, bit 7 of each the leftmost pixel. */")
    lines.append("  using glyph = reloco::array<std::uint8_t, glyph_height>;")
    lines.append("")
    lines.append("  [[nodiscard]] static const glyph &glyph_bitmap(char ch) noexcept {")
    blank_row = ", ".join("0" for _ in range(height))
    lines.append(f"    static constexpr glyph blank{{{{{blank_row}}}}};")
    lines.append(f"    static constexpr reloco::array<glyph, {count}> glyphs{{{{")
    for code in range(first, last + 1):
        rows = glyphs[code - first]
        art = glyph_art(rows, width)
        row_values = ", ".join(f"0x{b:02X}" for b in rows)
        lines.append(f"        // {char_label(code)}")
        for art_line in art:
            lines.append(f"        //   |{art_line}|")
        lines.append(f"        {{{{{row_values}}}}},")
    lines.append("    }};")
    lines.append(f"    auto code = static_cast<unsigned char>(ch);")
    lines.append(f"    if (code < 0x{first:02X} || code > 0x{last:02X}) {{")
    lines.append("      return blank;")
    lines.append("    }")
    lines.append(f"    return glyphs[code - 0x{first:02X}];")
    lines.append("  }")
    lines.append("};")

    if namespaces:
        lines.append("")
        for ns in reversed(namespaces):
            lines.append(f"}} // namespace {ns}")

    lines.append("")
    return "\n".join(lines)


def format_unicode_header(args: argparse.Namespace, glyphs: dict[int, list[int]], charset: str) -> str:
    """A font covering scattered code points: a sorted code point table searched by `glyph_bitmap_unicode`, with
    `glyph_bitmap(char)` reading the byte as Latin-1."""
    width = args.width
    height = args.height
    codes = sorted(glyphs)
    count = len(codes)
    # The header text up to the namespaces is the same as for a byte font.
    head = format_header(args, 0x20, 0x20, [[0] * height]).split("\n")
    head = [l for l in head if not l.startswith("//   Char range:")]
    cut = next(i for i, l in enumerate(head) if l.startswith("/** @brief ") and "bitmap font generated" in l)
    lines = head[:cut]
    lines.insert(next(i for i, l in enumerate(lines) if l.startswith("// clang-format on")),
                 f"//   Characters:   {count} ({charset}), the ones the source font has")
    lines.append(f"/** @brief {width}x{height} bitmap font generated from "
                 f"{args.font_name or Path(args.bdf).name}, with {count} characters. */")
    lines.append(f"struct {args.struct_name} {{")
    lines.append(f"  static constexpr std::size_t glyph_width = {width};")
    lines.append(f"  static constexpr std::size_t glyph_height = {height};")
    lines.append(f"  static constexpr std::size_t glyph_count = {count};")
    lines.append("  /** @brief One glyph: `glyph_height` rows, bit 7 of each the leftmost pixel. */")
    lines.append("  using glyph = reloco::array<std::uint8_t, glyph_height>;")
    lines.append("")
    lines.append("  /** @brief The code points it has, in ascending order. */")
    lines.append(f"  static constexpr reloco::array<char32_t, {count}> codepoints{{{{")
    for i in range(0, count, 8):
        lines.append("      " + " ".join(f"0x{c:04X}," for c in codes[i:i + 8]))
    lines.append("  }};")
    lines.append("")
    lines.append("  /** @brief Their glyphs, in the same order: `glyph_height` rows each. */")
    lines.append(f"  static constexpr reloco::array<glyph, {count}> glyphs{{{{")
    for code in codes:
        rows = glyphs[code]
        lines.append(f"      // {char_label(code)}")
        if code < 0x7F:
            for art_line in glyph_art(rows, width):
                lines.append(f"      //   |{art_line}|")
        lines.append("      {{" + ", ".join(f"0x{b:02X}" for b in rows) + "}},")
    lines.append("  }};")
    lines.append("")
    lines.append("  /** @brief The glyph of @p cp, or none if the font lacks it. */")
    lines.append("  [[nodiscard]] static reloco::optional<const glyph &> glyph_bitmap_unicode(char32_t cp) noexcept {")
    lines.append("    std::size_t lo = 0;")
    lines.append("    std::size_t hi = glyph_count;")
    lines.append("    while (lo < hi) {")
    lines.append("      const std::size_t mid = lo + (hi - lo) / 2;")
    lines.append("      if (codepoints[mid] < cp) {")
    lines.append("        lo = mid + 1;")
    lines.append("      } else {")
    lines.append("        hi = mid;")
    lines.append("      }")
    lines.append("    }")
    lines.append("    if (lo < glyph_count && codepoints[lo] == cp) {")
    lines.append("      return glyphs[lo];")
    lines.append("    }")
    lines.append("    return reloco::nullopt;")
    lines.append("  }")
    lines.append("")
    lines.append("  /** @brief The glyph of byte @p ch read as Latin-1; blank if the font lacks it. */")
    lines.append("  [[nodiscard]] static const glyph &glyph_bitmap(char ch) noexcept {")
    blank_row = ", ".join("0" for _ in range(height))
    lines.append(f"    static constexpr glyph blank{{{{{blank_row}}}}};")
    lines.append("    if (const auto g = glyph_bitmap_unicode(static_cast<unsigned char>(ch))) {")
    lines.append("      return *g;")
    lines.append("    }")
    lines.append("    return blank;")
    lines.append("  }")
    lines.append("};")
    namespaces = [n for n in args.namespace.split("::") if n]
    if namespaces:
        lines.append("")
        for ns in reversed(namespaces):
            lines.append(f"}} // namespace {ns}")
    lines.append("")
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Convert a TTF/OTF font into a structo-compatible 8xN bitmap Font header.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=__doc__,
    )
    parser.add_argument("--font", help="Path to the source .ttf/.otf file (rasterized)")
    parser.add_argument("--bdf", help="Path to a source .bdf bitmap font (copied as-is; width/height "
                                      "come from the font, --width/--height are ignored)")
    parser.add_argument("--output", required=True, help="Path to write the generated header to")
    parser.add_argument("--width", type=int, default=8,
                         help="Glyph width in pixels, 1-8 (the Font trait packs one row per "
                              "byte); default 8")
    parser.add_argument("--height", type=int, default=16,
                         help="Glyph height in pixels; default 16")
    parser.add_argument("--first", default="0x20",
                         help="First character to render (literal char or int); default 0x20")
    parser.add_argument("--last", default="0x7E",
                         help="Last character to render (literal char or int); default 0x7E")
    parser.add_argument("--charset", choices=sorted(CHARSETS),
                         help="A named set of characters past one byte (BDF only): 'console' is what a text UI "
                              "draws (Latin, Greek, Cyrillic, box drawing, blocks, arrows, shapes, symbols). "
                              "Characters the font lacks are left out. Overrides --first/--last")
    parser.add_argument("--ranges",
                         help="Like --charset, as comma-separated code points and FIRST-LAST ranges")
    parser.add_argument("--threshold", type=int, default=128,
                         help="Coverage threshold (0-255) above which a pixel is considered set; "
                              "default 128")
    parser.add_argument("--x-offset", type=int, default=0,
                         help="Horizontal pixel offset applied before rasterizing each glyph")
    parser.add_argument("--y-offset", type=int, default=0,
                         help="Vertical pixel offset applied before rasterizing each glyph "
                              "(use to align baseline within the cell)")
    parser.add_argument("--struct-name", default="generated_font",
                         help="Name of the generated C++ struct; default generated_font")
    parser.add_argument("--namespace", default="",
                         help="'::'-separated namespace to wrap the struct in, e.g. "
                              "structo::examples::fonts; default none")
    parser.add_argument("--font-name", default=None, help="Human-readable font name for the "
                         "generated file's doc comment")
    parser.add_argument("--font-license", default=None, help="Short license description for the "
                         "generated file's doc comment, e.g. 'MIT' or 'SIL OFL 1.1'")
    parser.add_argument("--font-source", default=None, help="Upstream URL for the font, for "
                         "attribution in the generated file's doc comment")
    args = parser.parse_args()

    if bool(args.font) == bool(args.bdf):
        parser.error("give exactly one of --font and --bdf")
    if not (1 <= args.width <= 8):
        parser.error("--width must be between 1 and 8 (one row = one uint8_t, MSB = leftmost "
                      "pixel)")
    if args.height < 1:
        parser.error("--height must be >= 1")
    if not (0 <= args.threshold <= 255):
        parser.error("--threshold must be between 0 and 255")

    if args.charset or args.ranges:
        if not args.bdf:
            parser.error("--charset and --ranges need --bdf")
        ranges = CHARSETS[args.charset] if args.charset else parse_ranges(args.ranges)
        args.width, args.height, all_glyphs = load_bdf_all(args.bdf)
        picked = {c: g for c, g in all_glyphs.items() if any(a <= c <= b for a, b in ranges)}
        header = format_unicode_header(args, picked, args.charset or "chosen ranges")
        output_path = Path(args.output)
        output_path.parent.mkdir(parents=True, exist_ok=True)
        output_path.write_text(header, encoding="utf-8")
        print(f"wrote {output_path} ({len(picked)} glyphs, {args.width}x{args.height})")
        return 0

    first = parse_codepoint(args.first)
    last = parse_codepoint(args.last)
    if first > last:
        parser.error("--first must be <= --last")
    if first < 0 or last > 0xFF:
        parser.error("--first/--last must be within 0x00-0xFF (char is one byte)")

    glyphs = []
    if args.bdf:
        args.width, args.height, glyphs = load_bdf(args.bdf, first, last)
    else:
        if ImageFont is None:
            sys.exit("error: Pillow is required for TTF/OTF input (pip install Pillow)")
        pil_font = ImageFont.truetype(args.font, args.height)
        # Use the font's own (monospace) advance width as the natural glyph
        # cell, so every character is condensed/expanded to the requested
        # --width by the same ratio instead of being clipped on one side.
        advance_width = max(1, round(pil_font.getlength("M")))
        for code in range(first, last + 1):
            glyphs.append(render_glyph_rows(pil_font, chr(code), args.width, args.height, args.threshold,
                                            args.x_offset, args.y_offset, advance_width))

    header = format_header(args, first, last, glyphs)

    output_path = Path(args.output)
    output_path.parent.mkdir(parents=True, exist_ok=True)
    output_path.write_text(header, encoding="utf-8")
    print(f"wrote {output_path} ({last - first + 1} glyphs, {args.width}x{args.height})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
