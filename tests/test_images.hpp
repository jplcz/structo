// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

// Sparse disk images as the *_test_images.hpp headers hold them, and the RAM disk contents they expand to.

#include <reloco/span.hpp>

#include <cstddef>
#include <vector>

namespace test_images {

/** A run of non-zero bytes at an offset of the image. */
struct image_chunk {
  std::size_t offset;
  reloco::span<const unsigned char> data;
};

/** The image of @p size bytes: @p chunks, and zeros between them. */
inline std::vector<std::byte> expand(std::size_t size, reloco::span<const image_chunk> chunks) {
  std::vector<std::byte> mem(size);
  const reloco::span<std::byte> all(mem);
  for (const image_chunk &c : chunks) {
    const reloco::span<std::byte> to = all.subspan(c.offset, c.data.size());
    for (std::size_t i = 0; i < c.data.size(); ++i)
      to[i] = std::byte{c.data[i]};
  }
  return mem;
}

} // namespace test_images
