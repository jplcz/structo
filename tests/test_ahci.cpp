// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// ahci_controller and ahci_port against a register-level model of a controller with a disk on port 0, a CD drive on
// port 2 and nothing on port 3. It runs a command when software issues it and counts what a real controller would
// not take in `violations`. It shares no constants with the driver.

#include "test_cell.hpp"

#include <gtest/gtest.h>
#include <structo/hw/ahci.hpp>
#include <structo/hw/block_device_ref.hpp>

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/string_view.hpp>

#include <cstdint>

using namespace structo;
using namespace structo::hw;

namespace {

constexpr std::uint64_t ram_base = 0x9000'0000;
constexpr std::size_t disk_bytes = 1u << 20;
constexpr std::size_t port_ram = 0x24000;

struct model {
  struct alignas(4096) ram_type {
    reloco::array<std::uint8_t, 2 * port_ram> bytes{};
  };
  struct port {
    std::uint64_t list = 0, received = 0;
    std::uint32_t is = 0, ie = 0, cmd = 0, tfd = 0x7F, ssts = 0, sctl = 0, serr = 0, ci = 0;
  };

  const test_cell<ram_type> ram{};
  reloco::array<std::uint8_t, disk_bytes> disk{};
  reloco::array<port, 4> ports{};
  std::uint32_t ghc = 0, is = 0, bohc = 1, implemented = 0b1101;
  reloco::cell<unsigned> violations{0};
  unsigned commands = 0, flushes = 0, resets = 0;
  std::size_t largest = 0;
  std::uint32_t last_command = 0;
  std::uint64_t bus_base = ram_base;

  // What the drives are like.
  std::uint32_t caps = 0xC000'1F03;
  std::uint32_t block_size = 512;
  bool lba48 = true, write_cache = true;
  unsigned disc_not_ready = 1; ///< This many commands until the disc is recognized.
  bool disc = true;
  std::uint8_t sense_key = 0, sense_code = 0;

  // What goes wrong.
  std::uint32_t next_error = 0; ///< Error register of the next command.
  bool ignore = false;          ///< Never ends commands.
  bool firmware_stuck = false;
  bool no_reset = false;

  dma_region region(unsigned i) const RELOCO_LIFETIMEBOUND {
    return dma_region(ram->bytes.as_span().subspan(i * port_ram, port_ram),
                      phys_addr<void, dma_bus_space>{bus_base + i * port_ram});
  }
  dma_region memory() const RELOCO_LIFETIMEBOUND {
    return dma_region(ram->bytes.as_span(), phys_addr<void, dma_bus_space>{bus_base});
  }
  void violation() const { violations.set(violations.get() + 1); }
  std::size_t at(std::uint64_t bus, std::size_t n, std::uint64_t align) const {
    if (bus % align != 0 || bus < bus_base || reloco::saturating_sum(bus - bus_base, n) > ram->bytes.size()) {
      violation();
      return 0;
    }
    return static_cast<std::size_t>(bus - bus_base);
  }

  std::uint32_t read(std::uint64_t reg) const {
    if (reg >= 0x100) {
      const auto n = static_cast<std::size_t>((reg - 0x100) / 0x80);
      if (n >= ports.size() || ((implemented >> n) & 1) == 0) {
        violation();
        return 0;
      }
      const port &p = ports[n];
      switch ((reg - 0x100) % 0x80) {
      case 0x10:
        return p.is;
      case 0x14:
        return p.ie;
      case 0x18:
        return p.cmd;
      case 0x20:
        return p.tfd;
      case 0x24:
        return n == 0 ? 0x101u : 0xEB14'0101u;
      case 0x28:
        return p.ssts;
      case 0x2C:
        return p.sctl;
      case 0x30:
        return p.serr;
      case 0x38:
        return p.ci;
      default:
        return 0;
      }
    }
    switch (reg) {
    case 0x00:
      return caps;
    case 0x04:
      return ghc;
    case 0x08:
      return is;
    case 0x0C:
      return implemented;
    case 0x24:
      return 1;
    case 0x28:
      return bohc;
    default:
      return 0;
    }
  }

  void write(std::uint64_t reg, std::uint32_t v) {
    if (reg >= 0x100) {
      write_port(static_cast<std::size_t>((reg - 0x100) / 0x80), (reg - 0x100) % 0x80, v);
      return;
    }
    switch (reg) {
    case 0x04:
      if ((v & (1u << 31)) == 0)
        violation();
      ghc = v;
      if ((v & 1) != 0 && !no_reset) {
        ++resets;
        ghc = 0;
        for (std::size_t i = 0; i < ports.size(); ++i)
          ports[i] = port{};
      }
      return;
    case 0x08:
      is &= ~v;
      return;
    case 0x28:
      bohc = v;
      if ((v & 2) != 0 && !firmware_stuck)
        bohc &= ~1u;
      return;
    default:
      violation();
    }
  }

  void write_port(std::size_t n, std::uint64_t reg, std::uint32_t v) {
    if (n >= ports.size() || ((implemented >> n) & 1) == 0 || (ghc >> 31) == 0) {
      violation();
      return;
    }
    port p = ports[n];
    const bool running = (p.cmd & 0xC000) != 0;
    switch (reg) {
    case 0x00:
      if (running || v % 1024 != 0)
        violation();
      p.list = (p.list & ~std::uint64_t{0xFFFF'FFFF}) | v;
      break;
    case 0x04:
      p.list = (p.list & 0xFFFF'FFFF) | (std::uint64_t{v} << 32);
      break;
    case 0x08:
      if (running || v % 256 != 0)
        violation();
      p.received = (p.received & ~std::uint64_t{0xFFFF'FFFF}) | v;
      break;
    case 0x0C:
      p.received = (p.received & 0xFFFF'FFFF) | (std::uint64_t{v} << 32);
      break;
    case 0x10:
      p.is &= ~v;
      break;
    case 0x14:
      p.ie = v;
      break;
    case 0x18:
      // Commands need a place for the answers, and a drive that is ready.
      if ((v & 1) != 0 && (p.cmd & 1) == 0 && ((v & 0x10) == 0 || (p.tfd & 0x88) != 0 || (p.ssts & 0xF) != 3))
        violation();
      if ((v & 0x10) == 0 && (p.cmd & 0x8000) != 0)
        violation();
      p.cmd = (v & 0x0FFF'3FFF) | ((v & 0x10) << 10) | ((v & 1) << 15);
      if ((v & 1) == 0)
        p.ci = 0;
      break;
    case 0x2C:
      if ((p.sctl & 0xF) == 1 && (v & 0xF) == 0 && n != 3) {
        p.ssts = 0x133;
        p.serr = 0x0405'0000;
        p.tfd = 0x50;
      } else if ((v & 0xF) == 1) {
        if ((p.cmd & 0x8000) != 0)
          violation();
        p.ssts = 0;
        p.tfd = 0x80;
      }
      p.sctl = v;
      break;
    case 0x30:
      p.serr &= ~v;
      break;
    case 0x38:
      if (v != 1 || (p.cmd & 0x8000) == 0 || p.ci != 0 || (p.is & 0x7800'0000) != 0)
        violation();
      p.ci = v;
      ports[n] = p;
      if (!ignore)
        run(n);
      return;
    default:
      violation();
    }
    ports[n] = p;
  }

  void done(std::size_t n, std::uint32_t error) {
    port p = ports[n];
    if (error == 0) {
      p.tfd = 0x50;
      p.ci = 0;
      p.is |= 1;
    } else {
      p.tfd = 0x51 | (error << 8);
      p.is |= 0x4000'0001;
    }
    is |= 1u << n;
    ports[n] = p;
  }

  void run(std::size_t n) {
    ++commands;
    const dma_region all = memory();
    const std::size_t header = at(ports[n].list, 32, 1024);
    const std::uint32_t flags = all.load<std::uint32_t>(header);
    const std::size_t table =
        at(all.load<std::uint32_t>(header + 8) | (std::uint64_t{all.load<std::uint32_t>(header + 12)} << 32), 144, 128);
    reloco::array<std::uint8_t, 16> fis{};
    all.read(table, fis);
    std::size_t bytes = 0, data = 0;
    if ((flags >> 16) == 1) {
      const std::uint32_t count = all.load<std::uint32_t>(table + 0x8C);
      bytes = (count & 0x3F'FFFF) + std::size_t{1};
      if (bytes % 2 != 0)
        violation();
      data = at(all.load<std::uint32_t>(table + 0x80) | (std::uint64_t{all.load<std::uint32_t>(table + 0x84)} << 32),
                bytes, 2);
    } else if ((flags >> 16) != 0) {
      violation();
    }
    if ((flags & 0x1F) != 5 || fis[0] != 0x27 || fis[1] != 0x80)
      violation();
    last_command = fis[2];
    if (next_error != 0) {
      done(n, next_error);
      next_error = 0;
      return;
    }
    if (n == 2) {
      if ((flags & 0x20) == 0 && fis[2] == 0xA0)
        violation();
      optical(n, table, data, bytes, fis[2], fis[3]);
      return;
    }
    const std::uint64_t low = fis[4] | (std::uint64_t{fis[5]} << 8) | (std::uint64_t{fis[6]} << 16);
    switch (fis[2]) {
    case 0xEC:
      identify(data, false);
      done(n, 0);
      return;
    case 0xEA:
    case 0xE7:
      if (lba48 != (fis[2] == 0xEA))
        violation();
      ++flushes;
      done(n, 0);
      return;
    case 0x25:
    case 0x35:
    case 0xC8:
    case 0xCA: {
      const bool wide = fis[2] < 0x80, write = fis[2] == 0x35 || fis[2] == 0xCA;
      const std::uint64_t lba =
          wide ? low | (std::uint64_t{fis[8]} << 24) | (std::uint64_t{fis[9]} << 32) | (std::uint64_t{fis[10]} << 40)
               : low | (std::uint64_t{fis[7] & 0xFu} << 24);
      std::size_t blocks = wide ? fis[12] | (std::size_t{fis[13]} << 8) : fis[12];
      if (blocks == 0)
        blocks = wide ? 65536 : 256;
      if ((fis[7] & 0x40) == 0 || wide != lba48 || blocks * block_size != bytes || write != ((flags & 0x40) != 0))
        violation();
      largest = bytes > largest ? bytes : largest;
      if ((lba + blocks) * block_size > disk_bytes) {
        done(n, 0x10);
        return;
      }
      const auto from = static_cast<std::size_t>(lba * block_size);
      for (std::size_t i = 0; i < bytes; ++i)
        if (write)
          disk[from + i] = ram->bytes[data + i];
        else
          ram->bytes[data + i] = disk[from + i];
      done(n, 0);
      return;
    }
    default:
      done(n, 4);
    }
  }

  void text(std::size_t at_, reloco::string_view s, std::size_t n) const {
    const dma_region all = memory();
    for (std::size_t i = 0; i < n; ++i) {
      all.store<std::uint8_t>(at_ + (i ^ 1), static_cast<std::uint8_t>(i < s.size() ? s[i] : ' '));
    }
  }
  void identify(std::size_t data, bool cd) const {
    const dma_region all = memory();
    const dma_region id = all.part(data, 512);
    id.zero();
    text(data + 20, "S123", 20);
    text(data + 54, cd ? "CD drive" : "Disk drive", 40);
    id.store<std::uint16_t>(49 * 2, 0x300);
    if (cd) {
      id.store<std::uint16_t>(62 * 2, 0x8000);
      return;
    }
    const std::uint64_t blocks = disk_bytes / block_size;
    id.store<std::uint32_t>(60 * 2, static_cast<std::uint32_t>(blocks));
    id.store<std::uint16_t>(83 * 2, lba48 ? 0x4400 : 0x4000);
    id.store<std::uint16_t>(85 * 2, write_cache ? 0x20 : 0);
    if (lba48)
      id.store<std::uint64_t>(100 * 2, blocks);
    if (block_size != 512) {
      id.store<std::uint16_t>(106 * 2, 0x5000);
      id.store<std::uint16_t>(117 * 2, static_cast<std::uint16_t>(block_size / 2));
    }
    id.store<std::uint16_t>(217 * 2, 1);
  }

  void refuse(std::size_t n, std::uint8_t key, std::uint8_t code) {
    sense_key = key;
    sense_code = code;
    done(n, std::uint32_t{key} << 4);
  }
  void optical(std::size_t n, std::size_t table, std::size_t data, std::size_t bytes, std::uint32_t command,
               std::uint32_t features) {
    if (command == 0xA1) {
      identify(data, true);
      done(n, 0);
      return;
    }
    if (command != 0xA0) {
      done(n, 4);
      return;
    }
    if (bytes != 0 && features != 5)
      violation();
    const dma_region all = memory();
    reloco::array<std::uint8_t, 12> cdb{};
    all.read(table + 0x40, cdb);
    const auto be32 = [&cdb](std::size_t i) {
      return (std::uint32_t{cdb[i]} << 24) | (std::uint32_t{cdb[i + 1]} << 16) | (std::uint32_t{cdb[i + 2]} << 8) |
             cdb[i + 3];
    };
    if (cdb[0] == 0x03) {
      all.part(data, 18).zero();
      all.store<std::uint8_t>(data, 0x70);
      all.store<std::uint8_t>(data + 2, sense_key);
      all.store<std::uint8_t>(data + 12, sense_code);
      done(n, 0);
      return;
    }
    if (!disc) {
      refuse(n, 2, 0x3A);
      return;
    }
    if (disc_not_ready != 0) {
      --disc_not_ready;
      refuse(n, 2, 0x04);
      return;
    }
    if (cdb[0] == 0x00) {
      done(n, 0);
    } else if (cdb[0] == 0x25) {
      const reloco::array<std::uint8_t, 8> size{0, 0, 1, 0xFF, 0, 0, 8, 0}; // 512 blocks of 2048
      all.write(data, size);
      done(n, 0);
    } else if (cdb[0] == 0xA8) {
      const std::uint64_t lba = be32(2), blocks = be32(6);
      if (blocks * 2048 != bytes)
        violation();
      if (lba + blocks > 512) {
        refuse(n, 5, 0x21);
        return;
      }
      for (std::size_t i = 0; i < bytes; ++i)
        ram->bytes[data + i] = disk[static_cast<std::size_t>(lba * 2048) + i];
      done(n, 0);
    } else {
      refuse(n, 5, 0x20);
    }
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

using controller = ahci_controller<test_env>;
using port = ahci_port<test_env>;
static_assert(port::dma_bytes() <= port_ram);

class Ahci : public ::testing::Test {
protected:
  void TearDown() override { EXPECT_EQ(m->violations.get(), 0u); }

  const test_cell<model> m{};
  const test_env env{};
  io_space_ref<device_io_space> regs{*m};
  const test_cell<controller> ahci{regs, env};
};

template <std::size_t N> void fill(reloco::array<std::byte, N> &a, unsigned seed) {
  for (std::size_t i = 0; i < N; ++i)
    a[i] = static_cast<std::byte>((i * 31 + (i >> 9) + seed) & 0xFF);
}

} // namespace

TEST_F(Ahci, StartsAndIdentifies) {
  ASSERT_TRUE(ahci->start());
  EXPECT_EQ(m->bohc & 1, 0u);
  EXPECT_EQ(m->resets, 1u);
  EXPECT_TRUE(ahci->has_port(0));
  EXPECT_FALSE(ahci->has_port(1));
  EXPECT_TRUE(ahci->has_port(3));
  EXPECT_FALSE(ahci->has_port(32));

  port disk(*ahci, 0, m->region(0));
  reloco::array<std::byte, 512> block{};
  EXPECT_EQ(disk.try_read_blocks(0, block).error(), reloco::error::not_initialized);
  ASSERT_TRUE(disk.start());
  EXPECT_EQ(disk.info().serial[0], 'S');
  EXPECT_EQ(disk.info().serial[3], '3');
  EXPECT_EQ(disk.info().serial[4], ' ');
  EXPECT_EQ(disk.info().model[1], 'i');
  EXPECT_FALSE(disk.info().optical);
  EXPECT_FALSE(disk.info().rotating);
  EXPECT_EQ(disk.block_size(), 512u);
  EXPECT_EQ(disk.block_count(), disk_bytes / 512);
  ASSERT_TRUE(disk.stop());
  EXPECT_EQ(m->flushes, 1u);
  EXPECT_EQ(m->ports[0].cmd & 0xC011, 0u);

  port none(*ahci, 3, m->region(1));
  EXPECT_EQ(none.start().error(), reloco::error::no_such_device);
  port missing(*ahci, 1, m->region(1));
  EXPECT_EQ(missing.start().error(), reloco::error::invalid_argument);
}

TEST_F(Ahci, ReadsAndWritesThroughABlockDevice) {
  ASSERT_TRUE(ahci->start());
  port disk(*ahci, 0, m->region(0));
  ASSERT_TRUE(disk.start());
  block_device_ref ref(disk);
  EXPECT_FALSE(ref.is_read_only());
  const test_cell<reloco::array<std::byte, 300 * 512>> out{}, in{};
  std::uint64_t lba = 5;
  for (const std::size_t blocks : {1u, 8u, 17u, 256u, 300u}) {
    fill(*out, static_cast<unsigned>(blocks));
    ASSERT_TRUE(ref.try_write_blocks(lba, out->as_span().first(blocks * 512)));
    ASSERT_TRUE(ref.try_read_blocks(lba, in->as_span().first(blocks * 512)));
    for (std::size_t i = 0; i < blocks * 512; ++i)
      ASSERT_EQ((*in)[i], (*out)[i]) << blocks << " blocks, byte " << i;
    lba += blocks;
  }
  EXPECT_EQ(m->largest, port::max_transfer);
  ASSERT_TRUE(ref.try_flush());
  EXPECT_EQ(m->flushes, 1u);
}

TEST_F(Ahci, OldAndLargeBlockDrives) {
  ASSERT_TRUE(ahci->start());
  const test_cell<reloco::array<std::byte, 256 * 512>> data{};
  fill(*data, 1);
  m->lba48 = false;
  {
    port disk(*ahci, 0, m->region(0));
    ASSERT_TRUE(disk.start());
    EXPECT_EQ(disk.block_count(), disk_bytes / 512);
    ASSERT_TRUE(disk.try_write_blocks(100, *data)); // 256 blocks: a count of 0
    EXPECT_EQ(m->last_command, 0xCAu);
    EXPECT_EQ(m->disk[100 * 512 + 3], 94);
    ASSERT_TRUE(disk.try_flush());
    EXPECT_EQ(m->last_command, 0xE7u);
    EXPECT_EQ(disk.try_read_blocks(1u << 28, data->as_span().first(512)).error(), reloco::error::out_of_range);
  }
  m->lba48 = true;
  m->block_size = 4096;
  m->write_cache = false;
  port disk(*ahci, 0, m->region(0));
  ASSERT_TRUE(disk.start());
  EXPECT_EQ(disk.block_size(), 4096u);
  EXPECT_EQ(disk.block_count(), disk_bytes / 4096);
  ASSERT_TRUE(disk.try_write_blocks(200, *data));
  EXPECT_EQ(m->disk[200 * 4096 + 3], 94);
  const unsigned before = m->commands;
  ASSERT_TRUE(disk.try_flush()); // nothing cached
  EXPECT_EQ(m->commands, before);
}

TEST_F(Ahci, ReadsDiscs) {
  for (std::size_t i = 0; i < disk_bytes; ++i)
    m->disk[i] = static_cast<std::uint8_t>(i * 7 + (i >> 11));
  ASSERT_TRUE(ahci->start());
  port cd(*ahci, 2, m->region(1));
  ASSERT_TRUE(cd.start()); // asks again while the drive recognizes the disc
  EXPECT_TRUE(cd.info().optical);
  EXPECT_EQ(cd.info().model[0], 'C');
  EXPECT_EQ(cd.block_size(), 2048u);
  EXPECT_EQ(cd.block_count(), 512u);
  block_device_ref ref(cd);
  EXPECT_TRUE(ref.is_read_only());
  const test_cell<reloco::array<std::byte, 70 * 2048>> in{};
  ASSERT_TRUE(ref.try_read_blocks(16, *in));
  for (std::size_t i = 0; i < in->size(); ++i)
    ASSERT_EQ((*in)[i], static_cast<std::byte>(m->disk[16 * 2048 + i])) << i;
  EXPECT_FALSE(ref.try_write_blocks(16, in->as_span().first(2048)));
  EXPECT_EQ(cd.try_read_blocks(512, in->as_span().first(2048)).error(), reloco::error::out_of_range);
  EXPECT_TRUE(cd.try_read_blocks(511, in->as_span().first(2048)));

  m->disc = false;
  EXPECT_EQ(cd.try_read_blocks(0, in->as_span().first(2048)).error(), reloco::error::not_found);
  EXPECT_EQ(cd.start().error(), reloco::error::not_found);
}

TEST_F(Ahci, ReportsErrorsAndGoesOn) {
  ASSERT_TRUE(ahci->start());
  port disk(*ahci, 0, m->region(0));
  ASSERT_TRUE(disk.start());
  reloco::array<std::byte, 512> block{};
  m->next_error = 0x40; // cannot be read
  EXPECT_EQ(disk.try_read_blocks(0, block).error(), reloco::error::io_error);
  EXPECT_TRUE(disk.try_read_blocks(0, block));
  EXPECT_EQ(disk.try_read_blocks(disk_bytes / 512, block).error(), reloco::error::out_of_range);
  EXPECT_TRUE(disk.try_write_blocks(0, block));
}

TEST_F(Ahci, ATimeoutOrAnUnpluggedDriveNeedsARestart) {
  ASSERT_TRUE(ahci->start());
  port disk(*ahci, 0, m->region(0));
  ASSERT_TRUE(disk.start());
  reloco::array<std::byte, 512> block{};
  m->ignore = true;
  EXPECT_EQ(disk.try_read_blocks(0, block).error(), reloco::error::timed_out);
  EXPECT_EQ(m->ports[0].cmd & 0xC011, 0u); // no longer uses the memory
  m->ignore = false;
  EXPECT_EQ(disk.try_read_blocks(0, block).error(), reloco::error::not_initialized);
  ASSERT_TRUE(disk.start());
  EXPECT_TRUE(disk.try_read_blocks(0, block));
  m->ignore = true;
  m->ports[0].ssts = 0;
  EXPECT_EQ(disk.try_read_blocks(0, block).error(), reloco::error::no_such_device);
  m->ignore = false;
  ASSERT_TRUE(disk.start());
  EXPECT_TRUE(disk.try_read_blocks(0, block));
}

TEST_F(Ahci, StartFailsInBoundedTime) {
  m->firmware_stuck = true; // the reset takes the controller from it
  ASSERT_TRUE(ahci->start());
  const dma_region all = m->region(0);
  port small(*ahci, 0, all.part(0, 8192));
  EXPECT_EQ(small.start().error(), reloco::error::out_of_range);
  m->no_reset = true;
  EXPECT_EQ(ahci->start().error(), reloco::error::timed_out);
  EXPECT_FALSE(ahci->has_port(0));
  m->caps = 0xFFFF'FFFF; // not there
  EXPECT_EQ(ahci->start().error(), reloco::error::io_error);
}

TEST_F(Ahci, MemoryOutOfReach) {
  m->caps &= 0x7FFF'FFFF;
  m->bus_base = 0x1'0000'0000;
  ASSERT_TRUE(ahci->start());
  port disk(*ahci, 0, m->region(0));
  EXPECT_EQ(disk.start().error(), reloco::error::unsupported_operation);
  m->caps |= 0x8000'0000;
  ASSERT_TRUE(ahci->start());
  EXPECT_TRUE(disk.start());
}

TEST_F(Ahci, InterruptsOnlyWhileWaiting) {
  ASSERT_TRUE(ahci->start());
  ahci_options opts;
  opts.interrupts = true;
  port disk(*ahci, 0, m->region(0), opts);
  ASSERT_TRUE(disk.start());
  EXPECT_NE(m->ports[0].ie & 1, 0u);
  reloco::array<std::byte, 512> block{};
  m->ignore = true;
  EXPECT_FALSE(disk.try_read_blocks(0, block));
  EXPECT_NE(m->ghc & 2, 0u);
  ahci->silence();
  EXPECT_EQ(m->ghc & 2, 0u);
}
