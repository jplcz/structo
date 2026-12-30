// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// nvme_controller against a register-level model of a controller. It runs commands when their doorbell is written and
// counts what a real one would reject in `violations`. It shares no constants with the driver.

#include "test_cell.hpp"

#include <gtest/gtest.h>
#include <structo/hw/block_device_ref.hpp>
#include <structo/hw/nvme.hpp>

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/int_ops.hpp>

#include <cstdint>

using namespace structo;
using namespace structo::hw;

namespace {

constexpr std::uint64_t ram_base = 0x9000'0000;
constexpr std::size_t disk_bytes = 1u << 20;

struct model {
  struct alignas(4096) ram_type {
    reloco::array<std::uint8_t, 0x40000> bytes{};
  };
  struct queue {
    std::uint64_t base = 0;
    std::uint32_t size = 0;
    std::uint32_t index = 0;
    std::uint32_t phase = 1;
  };

  const test_cell<ram_type> ram{};
  reloco::array<std::uint8_t, disk_bytes> disk{};
  std::uint32_t cc = 0, csts = 0, aqa = 0;
  std::uint64_t asq = 0, acq = 0;
  reloco::array<queue, 2> sq{};
  reloco::array<queue, 2> cq{};
  reloco::cell<unsigned> violations{0};
  unsigned commands = 0;
  unsigned flushes = 0;
  std::size_t largest = 0;
  std::uint32_t block_shift = 9;
  std::uint8_t mdts = 0;
  std::uint32_t next_status = 0; ///< Status of the next I/O command.
  bool ignore_io = false;        ///< Never completes I/O commands.
  bool never_ready = false;

  dma_region region() const RELOCO_LIFETIMEBOUND {
    return dma_region(ram->bytes.as_span(), phys_addr<void, dma_bus_space>{ram_base});
  }
  void violation() const { violations.set(violations.get() + 1); }
  std::size_t at(std::uint64_t bus, std::size_t n) const {
    if (bus < ram_base || reloco::saturating_sum(bus - ram_base, n) > ram->bytes.size()) {
      violation();
      return 0;
    }
    return static_cast<std::size_t>(bus - ram_base);
  }

  std::uint32_t read(std::uint64_t reg) const {
    switch (reg) {
    case 0x00:
      return 0x0100'00FF; // 256 entries, ready within 500 ms
    case 0x04:
      return (1u << 5) | 1u; // NVM command set, doorbells 8 bytes apart
    case 0x14:
      return cc;
    case 0x1C:
      return csts;
    default:
      return 0;
    }
  }
  void write(std::uint64_t reg, std::uint32_t v) {
    switch (reg) {
    case 0x14: {
      const bool was = (cc & 1) != 0, on = (v & 1) != 0;
      cc = v;
      if (on && !was) {
        if (((v >> 16) & 0xF) != 6 || ((v >> 20) & 0xF) != 4 || ((v >> 7) & 0xF) != 0 || asq % 4096 != 0 ||
            acq % 4096 != 0)
          violation();
        sq[0] = {asq, (aqa & 0xFFF) + 1, 0, 1};
        cq[0] = {acq, ((aqa >> 16) & 0xFFF) + 1, 0, 1};
        sq[1] = cq[1] = {};
        csts = never_ready ? 0 : 1;
      } else if (!on) {
        csts = 0;
      }
      if (((v >> 14) & 3) == 1)
        csts |= 2u << 2;
      return;
    }
    case 0x24:
      aqa = v;
      return;
    case 0x28:
      asq = (asq & ~std::uint64_t{0xFFFF'FFFF}) | v;
      return;
    case 0x2C:
      asq = (asq & 0xFFFF'FFFF) | (std::uint64_t{v} << 32);
      return;
    case 0x30:
      acq = (acq & ~std::uint64_t{0xFFFF'FFFF}) | v;
      return;
    case 0x34:
      acq = (acq & 0xFFFF'FFFF) | (std::uint64_t{v} << 32);
      return;
    default:
      break;
    }
    if (reg < 0x1000 || reg % 8 != 0 || reg >= 0x1020 || (csts & 1) == 0) {
      violation();
      return;
    }
    const auto n = static_cast<std::size_t>((reg - 0x1000) / 8);
    if (n % 2 == 1)
      return; // completion queue head
    queue q = sq[n / 2];
    while (q.size != 0 && q.index != v) {
      run(n / 2, q.base + std::uint64_t{q.index} * 64);
      q.index = (q.index + 1) % q.size;
    }
    sq[n / 2] = q;
  }

  void complete(std::size_t n, std::uint32_t id, std::uint32_t status) {
    queue q = cq[n];
    const std::size_t e = at(q.base + std::uint64_t{q.index} * 16, 16);
    region().store<std::uint32_t>(e + 12, id | (q.phase << 16) | (status << 17));
    if (++q.index == q.size) {
      q.index = 0;
      q.phase ^= 1;
    }
    cq[n] = q;
  }

  void run(std::size_t n, std::uint64_t entry) {
    const std::size_t e = at(entry, 64);
    reloco::array<std::uint32_t, 16> words{};
    for (std::size_t i = 0; i < words.size(); ++i)
      words[i] = region().load<std::uint32_t>(e + i * 4);
    const auto dw = [&words](std::size_t i) { return words[i]; };
    const auto dq = [&words](std::size_t i) { return words[i] | (std::uint64_t{words[i + 1]} << 32); };
    const std::uint32_t opcode = dw(0) & 0xFF, id = dw(0) >> 16;
    ++commands;
    if (n == 0) {
      const std::uint32_t status = admin(opcode, dw(1), dq(6), dw(10), dw(11));
      complete(0, id, status);
      return;
    }
    if (ignore_io)
      return;
    if (next_status != 0) {
      complete(1, id, next_status);
      next_status = 0;
      return;
    }
    if (opcode == 0) {
      ++flushes;
      complete(1, id, 0);
      return;
    }
    const std::uint64_t lba = dq(10);
    const std::size_t bytes = ((dw(12) & 0xFFFF) + std::size_t{1}) << block_shift;
    largest = bytes > largest ? bytes : largest;
    if (dw(1) != 1 || reloco::saturating_sum(lba << block_shift, bytes) > disk_bytes) {
      complete(1, id, 0x80);
      return;
    }
    const auto from = static_cast<std::size_t>(lba << block_shift);
    for (std::size_t done = 0; done < bytes; done += 4096) {
      std::uint64_t page = done == 0 ? dq(6) : dq(8);
      if (done != 0 && bytes > 8192)
        page = region().load<std::uint64_t>(at(dq(8) + (done / 4096 - 1) * 8, 8));
      if (page % 4096 != 0)
        violation();
      const std::size_t part = bytes - done < 4096 ? bytes - done : 4096;
      const std::size_t m = at(page, part);
      for (std::size_t i = 0; i < part; ++i) {
        if (opcode == 2)
          ram->bytes[m + i] = disk[from + done + i];
        else
          disk[from + done + i] = ram->bytes[m + i];
      }
    }
    complete(1, id, 0);
  }

  std::uint32_t admin(std::uint32_t opcode, std::uint32_t nsid, std::uint64_t prp1, std::uint32_t dw10,
                      std::uint32_t dw11) {
    if (opcode == 5 || opcode == 1) {
      if ((dw10 & 0xFFFF) != 1 || (dw11 & 1) == 0 || (opcode == 1 && (dw11 >> 16) != 1))
        violation();
      (opcode == 5 ? cq : sq)[1] = {prp1, (dw10 >> 16) + 1, 0, 1};
      return 0;
    }
    if (opcode != 6)
      return 1;
    const dma_region all = region();
    const dma_region page = all.part(at(prp1, 4096), 4096);
    page.zero();
    if ((dw10 & 0xFF) == 1) {
      page.store<std::uint16_t>(0, 0x1B36);
      page.store<std::uint8_t>(4, 'S');
      page.store<std::uint8_t>(24, 'M');
      page.store<std::uint8_t>(77, mdts);
      page.store<std::uint32_t>(516, 4);
      page.store<std::uint8_t>(525, 1);
    } else if ((dw10 & 0xFF) == 0 && (nsid == 1 || nsid == 3)) {
      page.store<std::uint64_t>(0, disk_bytes >> block_shift);
      page.store<std::uint8_t>(26, 1);
      page.store<std::uint32_t>(128 + 4, (block_shift << 16) | (nsid == 3 ? 8u : 0u)); // 3 has metadata
    } else if ((dw10 & 0xFF) == 2) {
      std::size_t i = 0;
      for (const std::uint32_t ns : {1u, 3u})
        if (ns > nsid)
          page.store<std::uint32_t>(4 * i++, ns);
    }
    return 0;
  }
};

/** Time moves on with every look at the clock. */
struct test_env {
  reloco::cell<std::uint64_t> time{0};
  std::uint64_t now_ms() const noexcept {
    time.set(time.get() + 1);
    return time.get();
  }
  void barrier() const noexcept {}
  void relax() const noexcept {}
};

} // namespace

template <> struct structo::io_space_traits<model> {
  static reloco::result<std::uint8_t> read8(model &, std::uint64_t) noexcept { return bad(); }
  static reloco::result<std::uint16_t> read16(model &, std::uint64_t) noexcept { return bad(); }
  static reloco::result<std::uint32_t> read32(model &m, std::uint64_t a) noexcept { return m.read(a); }
  static reloco::result<std::uint64_t> read64(model &, std::uint64_t) noexcept { return bad(); }
  static reloco::result<void> write8(model &, std::uint64_t, std::uint8_t) noexcept { return bad(); }
  static reloco::result<void> write16(model &, std::uint64_t, std::uint16_t) noexcept { return bad(); }
  static reloco::result<void> write32(model &m, std::uint64_t a, std::uint32_t v) noexcept {
    m.write(a, v);
    return {};
  }
  static reloco::result<void> write64(model &, std::uint64_t, std::uint64_t) noexcept { return bad(); }

private:
  static reloco::unexpected<reloco::error> bad() noexcept {
    return reloco::unexpected(reloco::error::unsupported_operation);
  }
};

namespace {

using controller = nvme_controller<test_env>;

class Nvme : public ::testing::Test {
protected:
  void TearDown() override { EXPECT_EQ(m->violations.get(), 0u); }

  const test_cell<model> m{};
  const test_env env{};
  io_space_ref<device_io_space> regs{*m};
  const test_cell<controller> nvme{regs, m->region(), env};
};

/** Bytes that differ from place to place. */
template <std::size_t N> void fill(reloco::array<std::byte, N> &a, unsigned seed) {
  for (std::size_t i = 0; i < N; ++i)
    a[i] = static_cast<std::byte>((i * 31 + (i >> 9) + seed) & 0xFF);
}

} // namespace

TEST_F(Nvme, StartsAndIdentifies) {
  static_assert(controller::dma_bytes() <= 0x40000);
  EXPECT_EQ(nvme->open_namespace(1).error(), reloco::error::not_initialized);
  ASSERT_TRUE(nvme->start());
  EXPECT_EQ(nvme->info().vendor_id, 0x1B36);
  EXPECT_EQ(nvme->info().serial[0], 'S');
  EXPECT_EQ(nvme->info().model[0], 'M');
  EXPECT_TRUE(nvme->info().write_cache);
  const auto disk = nvme->open_namespace(1);
  ASSERT_TRUE(disk);
  EXPECT_EQ(disk->block_size(), 512u);
  EXPECT_EQ(disk->block_count(), disk_bytes / 512);
  EXPECT_EQ(nvme->open_namespace(2).error(), reloco::error::not_found);
  EXPECT_EQ(nvme->open_namespace(3).error(), reloco::error::unsupported_operation);
  EXPECT_EQ(nvme->open_namespace(9).error(), reloco::error::not_found);
  EXPECT_EQ(nvme->next_namespace(0).value_or(0), 1u);
  EXPECT_EQ(nvme->next_namespace(1).value_or(0), 3u);
  EXPECT_EQ(nvme->next_namespace(3).error(), reloco::error::not_found);
  ASSERT_TRUE(nvme->stop());
  EXPECT_EQ(m->csts & 1, 0u);
}

TEST_F(Nvme, ReadsAndWritesThroughABlockDevice) {
  ASSERT_TRUE(nvme->start());
  auto disk = nvme->open_namespace(1);
  ASSERT_TRUE(disk);
  block_device_ref ref(*disk);
  EXPECT_FALSE(ref.is_read_only());
  const test_cell<reloco::array<std::byte, 300 * 512>> out{}, in{};
  // One block, a page, two pages, a list of pages, more than one command.
  std::uint64_t lba = 5;
  for (const std::size_t blocks : {1u, 8u, 9u, 16u, 17u, 256u, 300u}) {
    fill(*out, static_cast<unsigned>(blocks));
    ASSERT_TRUE(ref.try_write_blocks(lba, out->as_span().first(blocks * 512)));
    ASSERT_TRUE(ref.try_read_blocks(lba, in->as_span().first(blocks * 512)));
    for (std::size_t i = 0; i < blocks * 512; ++i)
      ASSERT_EQ((*in)[i], (*out)[i]) << blocks << " blocks, byte " << i;
    lba += blocks;
  }
  EXPECT_EQ(m->largest, controller::max_transfer);
  EXPECT_EQ(m->disk[5 * 512 + 1], 32);
  ASSERT_TRUE(ref.try_flush());
  EXPECT_EQ(m->flushes, 1u);
  EXPECT_EQ(ref.try_read_blocks(disk_bytes / 512, out->as_span().first(512)).error(), reloco::error::out_of_range);
}

TEST_F(Nvme, KeepsToTheTransferLimitAndLargerBlocks) {
  m->mdts = 1; // 8 KiB
  m->block_shift = 12;
  ASSERT_TRUE(nvme->start());
  const auto disk = nvme->open_namespace(1);
  ASSERT_TRUE(disk);
  EXPECT_EQ(disk->block_size(), 4096u);
  const reloco::array<std::byte, 5 * 4096> data{};
  ASSERT_TRUE(disk->try_write_blocks(0, data));
  EXPECT_EQ(m->largest, 8192u);
}

TEST_F(Nvme, QueuesWrapAround) {
  ASSERT_TRUE(nvme->start());
  const auto disk = nvme->open_namespace(1);
  ASSERT_TRUE(disk);
  reloco::array<std::byte, 512> block{};
  for (unsigned i = 0; i < 100; ++i) {
    m->disk[i * 512] = static_cast<std::uint8_t>(i);
    ASSERT_TRUE(disk->try_read_blocks(i, block)) << i;
    ASSERT_EQ(block[0], static_cast<std::byte>(i));
  }
}

TEST_F(Nvme, ReportsErrorsAndGoesOn) {
  ASSERT_TRUE(nvme->start());
  const auto disk = nvme->open_namespace(1);
  ASSERT_TRUE(disk);
  reloco::array<std::byte, 512> block{};
  m->next_status = 0x281; // media error: unrecovered read
  EXPECT_EQ(disk->try_read_blocks(0, block).error(), reloco::error::io_error);
  m->next_status = 0x20;
  EXPECT_EQ(disk->try_write_blocks(0, block).error(), reloco::error::permission_denied);
  EXPECT_TRUE(disk->try_read_blocks(0, block));
}

TEST_F(Nvme, ATimeoutNeedsARestart) {
  ASSERT_TRUE(nvme->start());
  reloco::array<std::byte, 512> block{};
  {
    const auto disk = nvme->open_namespace(1);
    ASSERT_TRUE(disk);
    m->ignore_io = true;
    EXPECT_EQ(disk->try_read_blocks(0, block).error(), reloco::error::timed_out);
    m->ignore_io = false;
    EXPECT_EQ(disk->try_read_blocks(0, block).error(), reloco::error::not_initialized);
  }
  ASSERT_TRUE(nvme->start());
  const auto disk = nvme->open_namespace(1);
  ASSERT_TRUE(disk);
  EXPECT_TRUE(disk->try_read_blocks(0, block));
  m->csts |= 2; // fatal
  m->ignore_io = true;
  EXPECT_EQ(disk->try_read_blocks(0, block).error(), reloco::error::io_error);
}

TEST_F(Nvme, StartFailsInBoundedTime) {
  m->never_ready = true;
  EXPECT_EQ(nvme->start().error(), reloco::error::timed_out);
  const dma_region all = m->region();
  const dma_region part = all.part(0, 8192);
  controller small(regs, part, env);
  EXPECT_EQ(small.start().error(), reloco::error::out_of_range);
}
