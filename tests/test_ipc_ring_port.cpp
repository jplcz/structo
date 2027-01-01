// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

/** @file test_ipc_ring_port.cpp
 * @brief The ring with RELOCO_IPC_PORT_CUSTOM: this side has caches that the other one does not see.
 *
 * The model: there are two copies of the page. `memory` is what the other side reads and writes. `cache` is where this
 * side does, as if all of its lines were cached for ever: a line goes from one to the other only when the port says so.
 * That is the worst that real caches can do, so whatever the ring forgets to say gives an old value.
 */

#include "ipc_ring_port/other_side.hpp"
#include "test_global.hpp"

#include <algorithm>
#include <cstdint>
#include <gtest/gtest.h>
#include <random>
#include <reloco/array.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <structo/reloco_ipc_ring.hpp>

#ifndef RELOCO_IPC_PORT_CUSTOM
#error "this test needs the port"
#endif

namespace {
constexpr std::uint32_t capacity = 256;
constexpr std::size_t header = sizeof(reloco_ipc_spsc_page);
constexpr std::size_t line = 64;
using page_bytes = reloco::array<std::uint8_t, header + capacity>;

/** @brief The memory, the caches of this side, and what the port was asked for. */
struct caches {
  alignas(line) page_bytes memory{};
  alignas(line) page_bytes cache{};
  bool drops{true};  // whether before_read does what it should
  bool cleans{true}; // and after_write
  std::size_t dropped{0};
  std::size_t cleaned{0};

  /** @brief A new page in the memory, while the caches still have something else. */
  void begin(std::uint64_t index) {
    memory.fill(0xEE);
    cache.fill(0xA5);
    drops = cleans = true;
    dropped = cleaned = 0;
    other_side::make_page(reloco::span<std::uint8_t>(memory), capacity, index);
  }
  /** @brief Copies all lines that have a part of the @p size bytes at @p at, which is an address in the cache. */
  std::size_t copy(const void *at, std::size_t size, const page_bytes &from, page_bytes &to) const {
    std::size_t first = 0;
    RELOCO_UNSAFE("only the addresses are subtracted") {
      first = reinterpret_cast<std::uintptr_t>(at) - reinterpret_cast<std::uintptr_t>(cache.data());
    }
    EXPECT_GT(size, 0U);
    EXPECT_LE(first, cache.size());
    EXPECT_LE(size, cache.size() - std::min(first, cache.size())) << "beyond the page";
    const std::size_t begin = first / line * line;
    const std::size_t end = std::min(reloco::saturating_sum(first, size, line - 1) / line * line, cache.size());
    for (std::size_t i = begin; i < end; ++i) {
      to[i] = from[i];
    }
    return (end - begin) / line;
  }
};

/** @brief The one that the port uses, as its functions have no other argument. */
const test_global<caches> one{};
caches &all() {
  RELOCO_UNSAFE("the tests run one after the other, in one thread, and no call keeps the reference") {
    return one.get();
  }
}
reloco::span<std::uint8_t> memory() { return reloco::span<std::uint8_t>(all().memory); }
reloco::span<std::uint8_t> cache() { return reloco::span<std::uint8_t>(all().cache); }

using message = reloco::array<std::uint8_t, 32>;
message numbered(unsigned n) {
  message m{};
  for (std::size_t i = 0; i < m.size(); ++i) {
    m[i] = static_cast<std::uint8_t>(n * 37U + i);
  }
  return m;
}
bool send(const message &m) { return other_side::write(memory(), capacity, reloco::span<const std::uint8_t>(m)); }
reloco::optional<message> receive() {
  message m{};
  return other_side::read(memory(), capacity, reloco::span<std::uint8_t>(m)) ? reloco::optional<message>(m)
                                                                             : reloco::nullopt;
}
} // namespace

std::uint64_t reloco_ipc_port_load_peer(const std::uint64_t *index) {
  reloco_ipc_port_before_read(index, sizeof(*index));
  RELOCO_UNSAFE("the ring gives the address of an index in the page") { return *index; }
}
std::uint64_t reloco_ipc_port_load_own(const std::uint64_t *index) {
  RELOCO_UNSAFE("the ring gives the address of an index in the page") { return *index; }
}
void reloco_ipc_port_store_own(std::uint64_t *index, std::uint64_t value) {
  RELOCO_UNSAFE("the ring gives the address of an index in the page") { *index = value; }
  (void)all().copy(index, sizeof(*index), all().cache, all().memory); // the index itself is never forgotten
}
void reloco_ipc_port_before_read(const void *at, std::size_t size) {
  if (all().drops) {
    all().dropped += all().copy(at, size, all().memory, all().cache);
  }
}
void reloco_ipc_port_after_write(const void *at, std::size_t size) {
  if (all().cleans) {
    all().cleaned += all().copy(at, size, all().cache, all().memory);
  }
}

extern "C" int ipc_ring_in_c(void);
TEST(IpcRingPort, TheHeaderIsC) { EXPECT_EQ(ipc_ring_in_c(), 1); }

TEST(IpcRingPort, ReadsWhatTheOtherSideWrote) {
  all().begin(0);
  auto c = reloco::ipc_consumer::create(cache(), capacity);
  ASSERT_TRUE(c);
  // Two of them are on each line, and the second comes after the first was read: the line is in the cache by then.
  for (unsigned n = 0; n < 50; ++n) {
    ASSERT_TRUE(send(numbered(n)));
    message m{};
    ASSERT_EQ(c->try_read(reloco::span<std::uint8_t>(m)).value_or(0U), m.size());
    ASSERT_EQ(m, numbered(n)) << n;
  }
}

TEST(IpcRingPort, ReadsInPlace) {
  all().begin(0);
  auto c = reloco::ipc_consumer::create(cache(), capacity);
  ASSERT_TRUE(c);
  unsigned sent = 0;
  unsigned seen = 0;
  for (unsigned round = 0; round < 60; ++round) {
    for (unsigned k = 0; k <= round % 7U; ++k) {
      sent += send(numbered(sent)) ? 1U : 0U;
    }
    auto tx = c->begin_read(32);
    ASSERT_TRUE(tx && *tx);
    std::uint32_t used = 0;
    for (const auto part : {tx->chunk1(), tx->chunk2()}) {
      for (std::size_t at = 0; at < part.size(); at += 32, ++seen, used += 32) {
        const message expected = numbered(seen);
        ASSERT_TRUE(std::equal(expected.begin(), expected.end(), part.subspan(at, 32).begin())) << seen;
      }
    }
    std::move(*tx).consume(used);
  }
  EXPECT_EQ(seen, sent);
}

TEST(IpcRingPort, WritesWhatTheOtherSideReads) {
  all().begin(0);
  auto p = reloco::ipc_producer::create(cache(), capacity);
  ASSERT_TRUE(p);
  for (unsigned n = 0; n < 50; ++n) {
    const message m = numbered(n);
    ASSERT_EQ(p->try_write(reloco::span<const std::uint8_t>(m)).value_or(0U), m.size());
    ASSERT_EQ(receive(), m) << n;
  }
  EXPECT_EQ(all().cleaned, 50U); // one line each, and nothing else
}

TEST(IpcRingPort, OneByteOnTheNextLine) {
  for (const std::size_t size : {std::size_t{1}, line - 1, line, line + 1, 2 * line + 1}) {
    all().begin(0);
    auto p = reloco::ipc_producer::create(cache(), capacity);
    ASSERT_TRUE(p);
    reloco::array<std::uint8_t, capacity> data{};
    data.fill(0x77);
    ASSERT_EQ(p->try_write(reloco::span<const std::uint8_t>(data).first(size)).value_or(0U), size);
    EXPECT_EQ(all().cleaned, (size + line - 1) / line);
    reloco::array<std::uint8_t, capacity> got{};
    ASSERT_TRUE(other_side::read(memory(), capacity, reloco::span<std::uint8_t>(got).first(size)));
    EXPECT_TRUE(std::all_of(got.begin(), got.begin() + static_cast<std::ptrdiff_t>(size), [](std::uint8_t b) {
      return b == 0x77;
    })) << size;
  }
}

TEST(IpcRingPort, CommitsTwoChunks) {
  all().begin(capacity - 32U); // one message before the end
  auto p = reloco::ipc_producer::create(cache(), capacity);
  ASSERT_TRUE(p);
  auto tx = p->begin_write(96);
  ASSERT_TRUE(tx && *tx);
  ASSERT_EQ(tx->chunk1().size(), 32U);
  ASSERT_EQ(tx->chunk2().size(), capacity - 32U);
  for (unsigned n = 0; n < 3; ++n) {
    const message m = numbered(n);
    const auto to = n == 0 ? tx->chunk1() : tx->chunk2().subspan((n - 1U) * std::size_t{32}, 32);
    std::copy(m.begin(), m.end(), to.begin());
  }
  EXPECT_EQ(receive(), reloco::nullopt); // not yet
  std::move(*tx).commit(96);
  EXPECT_EQ(all().cleaned, 2U); // the last line, and the first
  for (unsigned n = 0; n < 3; ++n) {
    EXPECT_EQ(receive(), numbered(n)) << n;
  }
  EXPECT_EQ(receive(), reloco::nullopt);
}

// The model would notice: the ring is right, and the port does nothing.
TEST(IpcRingPort, OldValuesWithoutThePort) {
  all().begin(0);
  auto c = reloco::ipc_consumer::create(cache(), capacity);
  ASSERT_TRUE(c && send(numbered(1)) && send(numbered(2)));
  auto tx = c->begin_read(64);
  ASSERT_TRUE(tx && *tx);
  std::move(*tx).consume(32);
  all().drops = false;
  ASSERT_TRUE(send(numbered(3)));
  auto later = c->begin_read(64);
  ASSERT_TRUE(later);
  EXPECT_FALSE(*later); // it does not even see the new index
  all().begin(0);
  all().drops = false;
  EXPECT_FALSE(reloco::ipc_consumer::create(cache(), capacity)); // nor that there is a page

  all().begin(0);
  auto p = reloco::ipc_producer::create(cache(), capacity);
  ASSERT_TRUE(p);
  all().cleans = false;
  const message m = numbered(4);
  ASSERT_EQ(p->try_write(reloco::span<const std::uint8_t>(m)).value_or(0U), m.size());
  message old{};
  old.fill(0xEE);
  EXPECT_EQ(receive(), old);
}

// All sizes in both directions, with indexes that pass 2^32 and 2^64.
TEST(IpcRingPort, AnySizesAndIndexes) {
  std::mt19937 random(7); // NOLINT(cert-msc32-c,cert-msc51-cpp): the same each time
  for (const std::uint64_t start : {std::uint64_t{0}, (std::uint64_t{1} << 32U) - 3000U, ~std::uint64_t{0} - 3000U}) {
    for (const bool reads : {true, false}) {
      all().begin(start);
      auto c = reloco::ipc_consumer::create(cache(), capacity);
      ASSERT_TRUE(c);
      auto p = reloco::ipc_producer::create(cache(), capacity);
      ASSERT_TRUE(p);
      std::uint8_t next_in = 0;
      std::uint8_t next_out = 0;
      std::uint64_t passed = 0;
      for (unsigned k = 0; k < 400; ++k) {
        reloco::array<std::uint8_t, capacity> data{};
        const auto some = reloco::span<std::uint8_t>(data).first(1U + random() % capacity);
        std::uint8_t v = next_in;
        for (std::uint8_t &b : some) {
          b = v++;
        }
        const bool went = reads ? other_side::write(memory(), capacity, some) : p->try_write(some).value_or(0U) != 0;
        next_in = went ? v : next_in;
        const auto out = reloco::span<std::uint8_t>(data).first(1U + random() % capacity);
        if (reads ? c->try_read(out).value_or(0U) != 0 : other_side::read(memory(), capacity, out)) {
          passed += out.size();
          for (const std::uint8_t b : out) {
            ASSERT_EQ(b, next_out++) << start << ' ' << reads << ' ' << k;
          }
        }
      }
      EXPECT_GT(passed, 6000U); // so it came past the limit
      EXPECT_EQ(reads ? c->index() : p->index(), reads ? start + passed : p->index());
    }
  }
}

TEST(IpcRingPort, MountedAgainAfterACrash) {
  for (const std::uint64_t start : {std::uint64_t{64}, (std::uint64_t{1} << 32U) - 64U, ~std::uint64_t{0} - 63U}) {
    all().begin(start);
    for (unsigned n = 0; n < 5; ++n) {
      ASSERT_TRUE(send(numbered(n)));
    }
    {
      auto c = reloco::ipc_consumer::create(cache(), capacity);
      ASSERT_TRUE(c);
      auto tx = c->begin_read(32);
      ASSERT_TRUE(tx && *tx);
      std::move(*tx).consume(32);
    }
    all().cache.fill(0x5A); // what was in the caches is lost
    // Three are done, as it knows from elsewhere, though the page says one.
    auto c = reloco::ipc_consumer::create_at(cache(), capacity, start + 96U);
    ASSERT_TRUE(c);
    EXPECT_EQ(c->index(), start + 96U);
    message m{};
    ASSERT_EQ(c->try_read(reloco::span<std::uint8_t>(m)).value_or(0U), m.size());
    EXPECT_EQ(m, numbered(3));
    // What was given back is gone, also while nobody has written there.
    EXPECT_FALSE(reloco::ipc_consumer::create_at(cache(), capacity, start + 96U));
    EXPECT_FALSE(reloco::ipc_consumer::create_at(cache(), capacity, start + 127U));
    // The producer has the room of those that were left out.
    for (unsigned n = 5; n < 12; ++n) {
      EXPECT_TRUE(send(numbered(n))) << n;
    }
    EXPECT_FALSE(send(numbered(12)));
    // From where it is to the last one: neither back nor beyond, and that changes nothing.
    const std::uint64_t now = start + 128U;
    const std::uint64_t last = start + 12U * 32U;
    for (const std::uint64_t bad : {now - 1U, now - 32U, last + 1U, last + capacity, now + (std::uint64_t{1} << 63U)}) {
      const auto wrong = reloco::ipc_consumer::create_at(cache(), capacity, bad);
      ASSERT_FALSE(wrong);
      EXPECT_EQ(wrong.error(), reloco::error::invalid_argument);
    }
    for (const std::uint64_t good : {now, last}) {
      const auto right = reloco::ipc_consumer::create_at(cache(), capacity, good);
      ASSERT_TRUE(right);
      EXPECT_EQ(right->index(), good);
    }
    EXPECT_FALSE(reloco::ipc_consumer::create_at(cache(), capacity / 2U, last));
  }
}

TEST(IpcRingPort, IndexesThatCannotBeTrue) {
  all().begin(1000);
  RELOCO_UNSAFE("the page is at the start of the memory") {
    reinterpret_cast<reloco_ipc_spsc_page *>(all().memory.data())->write_idx = 1000U + capacity + 1U;
  }
  const auto c = reloco::ipc_consumer::create_at(cache(), capacity, 1000);
  ASSERT_FALSE(c);
  EXPECT_EQ(c.error(), reloco::error::security_violation);
}
