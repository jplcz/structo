// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

/** @file other_side.hpp
 * @brief The side without a port: it uses reloco_ipc_ring.h as it is, on the memory itself. */

#pragma once

#include <cstdint>
#include <reloco/span.hpp>

namespace other_side {
/** @brief Makes a page for @p capacity bytes, whose indexes both begin with @p index. */
void make_page(reloco::span<std::uint8_t> memory, std::uint32_t capacity, std::uint64_t index);
/** @brief Writes all of @p data: false if there is no room. Throws nothing away: a broken ring fails the test. */
bool write(reloco::span<std::uint8_t> memory, std::uint32_t capacity, reloco::span<const std::uint8_t> data);
/** @brief Reads as many bytes as @p data has: false if there are not so many. */
bool read(reloco::span<std::uint8_t> memory, std::uint32_t capacity, reloco::span<std::uint8_t> data);
} // namespace other_side
