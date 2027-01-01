// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

/** @file other_side.cpp
 * @brief The side without a port. Only the C functions, which each file has for itself: the classes of the .hpp would
 * be two different ones in one program. */

#include "other_side.hpp"

#include <gtest/gtest.h>
#include <reloco/lifetime.hpp>
#include <structo/reloco_ipc_ring.h>

#ifdef RELOCO_IPC_PORT_CUSTOM
#error "this file is the side without a port"
#endif

namespace other_side {
void make_page(reloco::span<std::uint8_t> memory, std::uint32_t capacity, std::uint64_t index) {
  RELOCO_UNSAFE("the memory is aligned as a page, and has room for its header and its bytes") {
    auto *const page = reinterpret_cast<reloco_ipc_spsc_page *>(memory.data());
    page->magic = RELOCO_IPC_MAGIC;
    page->version = RELOCO_IPC_VERSION;
    page->flags = 0;
    page->untrusted_capacity = capacity;
    page->write_idx = index;
    page->read_idx = index;
  }
}

bool write(reloco::span<std::uint8_t> memory, std::uint32_t capacity, reloco::span<const std::uint8_t> data) {
  RELOCO_UNSAFE("make_page made the page in the memory, and data has as many bytes") {
    reloco_ipc_producer p{};
    EXPECT_EQ(reloco_ipc_producer_init(&p, reinterpret_cast<reloco_ipc_spsc_page *>(memory.data()), capacity), 0);
    const auto n = reloco_ipc_try_write(&p, data.data(), static_cast<std::uint32_t>(data.size()));
    EXPECT_GE(n, 0);
    return n > 0;
  }
}

bool read(reloco::span<std::uint8_t> memory, std::uint32_t capacity, reloco::span<std::uint8_t> data) {
  RELOCO_UNSAFE("make_page made the page in the memory, and data has as many bytes") {
    reloco_ipc_consumer c{};
    EXPECT_EQ(reloco_ipc_consumer_init(&c, reinterpret_cast<reloco_ipc_spsc_page *>(memory.data()), capacity), 0);
    const auto n = reloco_ipc_try_read(&c, data.data(), static_cast<std::uint32_t>(data.size()));
    EXPECT_GE(n, 0);
    return n > 0;
  }
}
} // namespace other_side
