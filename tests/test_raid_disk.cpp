// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// hw/raid_disk.hpp and hw/raid_md.hpp: with disks that fail, and with a power that fails at every write.

#include <gtest/gtest.h>

#include <structo/hw/raid_disk.hpp>
#include <structo/hw/raid_md.hpp>

#include <reloco/array.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>

#include <atomic>
#include <cstdint>
#include <limits>
#include <map>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace structo::hw;
using reloco::error;
using reloco::result;
using reloco::span;
using bytes = std::vector<std::byte>;

/** Power for some disks: it goes off before one of the next writes. */
class power {
public:
  void set(std::uint64_t writes_left) const {
    left_ = writes_left;
    on_ = true;
  }
  [[nodiscard]] bool is_on() const { return on_; }
  [[nodiscard]] bool write_one() const {
    if (left_ == 0) {
      on_ = false;
    } else {
      --left_;
    }
    return on_;
  }

private:
  mutable std::atomic<std::uint64_t> left_{std::numeric_limits<std::uint64_t>::max()};
  mutable std::atomic<bool> on_{true};
};

/** Only has the blocks that were written; the others are zeros. */
struct RELOCO_OWNER test_disk {
  std::map<std::uint64_t, bytes> blocks;
  std::size_t block_size = 512;
  std::uint64_t count = 4096;
  std::uint64_t bad_block = std::numeric_limits<std::uint64_t>::max(); // cannot be read until it is written
  bool cannot_read = false;
  bool cannot_write = false;
  bool read_only = false;
  std::uint64_t reads = 0;
  std::uint64_t writes = 0;
  reloco::optional<const power &> supply{};
};

} // namespace

template <> struct structo::hw::block_device_traits<test_disk> {
  static std::size_t block_size(test_disk &d) noexcept { return d.block_size; }
  static std::uint64_t block_count(test_disk &d) noexcept { return d.count; }
  static result<void> try_read_blocks(test_disk &d, std::uint64_t lba, span<std::byte> out) noexcept {
    ++d.reads;
    for (; !out.empty(); out = out.subspan(d.block_size), ++lba) {
      if (d.cannot_read || lba == d.bad_block || (d.supply && !d.supply->is_on())) {
        return reloco::unexpected(error::io_error);
      }
      out.first(d.block_size).fill(std::byte{0});
      if (d.blocks.count(lba) != 0) {
        out.first(d.block_size).copy_from(d.blocks.at(lba));
      }
    }
    return {};
  }
  static result<void> try_write_blocks(test_disk &d, std::uint64_t lba, span<const std::byte> data) noexcept {
    if (d.cannot_write) {
      return reloco::unexpected(error::io_error);
    }
    ++d.writes;
    for (; !data.empty(); data = data.subspan(d.block_size), ++lba) {
      if (d.supply && !d.supply->write_one()) { // each block on its own, so also in the middle of a write
        return reloco::unexpected(error::io_error);
      }
      bytes one(d.block_size);
      span<std::byte>(one).copy_from(data.first(d.block_size));
      d.blocks[lba] = one;
      if (lba == d.bad_block) {
        d.bad_block = std::numeric_limits<std::uint64_t>::max();
      }
    }
    return {};
  }
  static bool is_read_only(test_disk &d) noexcept { return d.read_only; }
};

namespace {

bytes some(std::size_t size, std::uint32_t seed) {
  std::mt19937 rng(seed);
  bytes out;
  for (std::size_t i = 0; i < size; ++i) {
    out.push_back(static_cast<std::byte>(rng() & 0xFFU));
  }
  return out;
}
bytes hex(const std::string &s) {
  bytes out;
  for (std::size_t i = 0; i < s.size(); i += 2) {
    out.push_back(static_cast<std::byte>(std::stoul(s.substr(i, 2), nullptr, 16)));
  }
  return out;
}

std::vector<block_device_ref> refs_of(std::vector<test_disk> &disks RELOCO_LIFETIMEBOUND) {
  std::vector<block_device_ref> out;
  for (test_disk &d : disks) {
    out.push_back(block_device_ref(d));
  }
  return out;
}

std::vector<raid_member> members_of(const std::vector<block_device_ref> &refs) {
  std::vector<raid_member> out;
  for (const block_device_ref &d : refs) {
    raid_member m;
    m.disk = d;
    m.first_block = 8;
    out.push_back(m);
  }
  return out;
}
raid_shape shape_of(raid_level level) {
  raid_shape shape;
  shape.level = level;
  shape.chunk_blocks = 4;
  shape.member_blocks = 42; // without half a chunk: 40, but not for a mirror
  return shape;
}

template <typename Raid> bytes all_of(const Raid &raid) {
  const block_device_ref ref = raid.as_block_device();
  bytes out(static_cast<std::size_t>(ref.size_bytes()));
  EXPECT_TRUE(ref.try_read_blocks(0, out));
  return out;
}

// The metadata of the members of a RAID 5 that Linux made, after its second disk had failed.
const std::string linux_a =
    "fc4e2ba901000000000000000000000083191015b2f24270ad856f62181a950e286e6f6e65293a360000000000000000"
    "00000000000000000000000000000000cddb346b00000000050000000200000000780000000000000800000003000000"
    "000000000000000000000000000000000000000000000000000000000000000000080000000000000078000000000000"
    "08000000000000000000000000000000000000000000000010562422a2054415bf016806e6fd9f270000080010000000"
    "cfdb346b000000001600000000000000ffffffffffffffff3aa010808000000000020000000000000000000000000000"
    "000000000000000000000000000000000000feffffff0200ffffffffffffffffffffffffffffffffffffffffffffffff";
const std::string linux_b = // the one that failed
    "fc4e2ba901000000000000000000000083191015b2f24270ad856f62181a950e286e6f6e65293a360000000000000000"
    "00000000000000000000000000000000cddb346b00000000050000000200000000780000000000000800000003000000"
    "000000000000000000000000000000000000000000000000000000000000000000080000000000000078000000000000"
    "080000000000000000000000000000000100000000000000f72c07669619b130ae56d29436d4fc510000080010000000"
    "cfdb346b000000001300000000000000000000000000000052b62a988000000000020000000000000000000000000000"
    "0000000000000000000000000000000000000100ffff0200ffffffffffffffffffffffffffffffffffffffffffffffff";
const std::string linux_c =
    "fc4e2ba901000000000000000000000083191015b2f24270ad856f62181a950e286e6f6e65293a360000000000000000"
    "00000000000000000000000000000000cddb346b00000000050000000200000000780000000000000800000003000000"
    "000000000000000000000000000000000000000000000000000000000000000000080000000000000078000000000000"
    "080000000000000000000000000000000300000000000000f961edbf25e3280193191c15e3fc33760000080010000000"
    "cfdb346b000000001600000000000000ffffffffffffffff7ba006678000000000020000000000000000000000000000"
    "000000000000000000000000000000000000feffffff0200ffffffffffffffffffffffffffffffffffffffffffffffff";

void put_metadata(test_disk &disk, const std::string &begin) {
  bytes page = hex(begin);
  page.resize(512, std::byte{0xFF});
  disk.count = 32768;
  disk.blocks[8] = page;
}

md_plan plan_of(raid_level level) {
  md_plan plan;
  plan.level = level;
  plan.chunk_size = 4096;
  plan.name = "test";
  plan.uuid.fill(std::byte{0x5A});
  return plan;
}

} // namespace

TEST(RaidDisk, PutsDataWhereLinuxDoes) {
  struct example {
    raid_level level;
    std::vector<std::pair<std::size_t, std::uint64_t>> places; // of the array's blocks 0, 4, 8, 12...
  };
  for (const example &e : {example{raid_level::stripe, {{0, 0}, {1, 0}, {2, 0}, {0, 4}, {1, 4}}},
                           example{raid_level::parity, {{0, 0}, {1, 0}, {2, 4}, {0, 4}, {1, 8}, {2, 8}, {0, 12}}}}) {
    std::vector<test_disk> disks(3);
    const std::vector<block_device_ref> refs = refs_of(disks);
    std::vector<raid_member> members = members_of(refs);
    bytes memory(2048);
    auto raid = raid_disk<>::try_create(shape_of(e.level), members, memory);
    ASSERT_TRUE(raid);
    const block_device_ref ref = raid->as_block_device();
    EXPECT_EQ(ref.block_count(), e.level == raid_level::stripe ? 120U : 80U);
    for (std::size_t i = 0; i < e.places.size(); ++i) {
      const bytes data = some(512, static_cast<std::uint32_t>(i));
      ASSERT_TRUE(ref.try_write_blocks(4 * i + 1, data));
      bytes there(512);
      const auto [member, at] = e.places.at(i);
      ASSERT_TRUE(refs.at(member).try_read_blocks(8 + at + 1, there));
      EXPECT_EQ(there, data) << i;
    }
  }
}

TEST(RaidDisk, LivesWithoutAnyOneMember) {
  for (const raid_level level : {raid_level::mirror, raid_level::parity}) {
    for (std::size_t lost = 0; lost < 4; ++lost) {
      std::vector<test_disk> disks(4);
      const std::vector<block_device_ref> refs = refs_of(disks);
      std::vector<raid_member> members = members_of(refs);
      bytes memory(3000); // 2 blocks at a time, less than a chunk
      auto raid = raid_disk<>::try_create(shape_of(level), members, memory);
      ASSERT_TRUE(raid);
      std::mt19937 rng(static_cast<std::uint32_t>(lost));
      const block_device_ref ref = raid->as_block_device();
      const auto count = static_cast<std::size_t>(ref.block_count());
      ASSERT_EQ(count, level == raid_level::mirror ? 42U : 120U);
      bytes model(count * 512);
      const auto write = [count](const block_device_ref &to, std::mt19937 &random, bytes &now, int times) {
        for (int i = 0; i < times; ++i) {
          const std::size_t at = random() % count;
          const std::size_t n = std::min<std::size_t>(count - at, 1 + random() % 30);
          const bytes data = some(n * 512, static_cast<std::uint32_t>(random()));
          ASSERT_TRUE(to.try_write_blocks(at, data));
          span<std::byte>(now).skip_chunks(at, 512).first(data.size()).copy_from(data);
        }
      };
      write(ref, rng, model, 50);
      EXPECT_EQ(all_of(*raid), model);
      ASSERT_TRUE(raid->remove(lost));
      EXPECT_TRUE(raid->is_degraded());
      EXPECT_EQ(all_of(*raid), model);
      write(ref, rng, model, 50);
      EXPECT_EQ(all_of(*raid), model);
      if (level == raid_level::parity) {
        EXPECT_EQ(raid->remove((lost + 1) % 4).error(), error::state_not_recoverable);
        raid_scrub scrub;
        EXPECT_EQ(raid->scrub_some(scrub).error(), error::invalid_state);
      }

      test_disk fresh;
      fresh.blocks[9] = some(512, 1); // of another life
      ASSERT_TRUE(raid->replace(lost, block_device_ref(fresh), 8));
      EXPECT_EQ(raid->replace(lost, block_device_ref(fresh), 8).error(), error::invalid_state);
      while (true) {
        const auto more = raid->rebuild_some();
        ASSERT_TRUE(more);
        write(ref, rng, model, 12); // also across the border of what is rebuilt
        EXPECT_EQ(all_of(*raid), model);
        if (!*more) {
          break;
        }
      }
      EXPECT_FALSE(raid->is_degraded());
      EXPECT_EQ(raid->rebuild_some().value(), false);
      raid_scrub scrub;
      while (raid->scrub_some(scrub).value()) {
      }
      EXPECT_EQ(scrub.different, 0U);
      ASSERT_TRUE(raid->remove((lost + 1) % 4)); // now the new one is needed
      if (level == raid_level::mirror) {
        ASSERT_TRUE(raid->remove((lost + 2) % 4));
        ASSERT_TRUE(raid->remove((lost + 3) % 4));
        EXPECT_FALSE(raid->remove(lost));
      }
      EXPECT_EQ(all_of(*raid), model);
    }
  }
}

TEST(RaidDisk, RepairsWhatADiskCannotRead) {
  for (const raid_level level : {raid_level::mirror, raid_level::parity}) {
    std::vector<test_disk> disks(3);
    {
      const std::vector<block_device_ref> refs = refs_of(disks);
      std::vector<raid_member> members = members_of(refs);
      bytes memory(4096);
      auto raid = raid_disk<>::try_create(shape_of(level), members, memory);
      ASSERT_TRUE(raid);
      const block_device_ref ref = raid->as_block_device();
      const bytes first = some(static_cast<std::size_t>(ref.size_bytes()), 3);
      ASSERT_TRUE(ref.try_write_blocks(0, first));
    }
    disks.at(0).bad_block = 10;
    const std::vector<block_device_ref> refs = refs_of(disks);
    std::vector<raid_member> members = members_of(refs);
    bytes memory(4096);
    auto raid = raid_disk<>::try_create(shape_of(level), members, memory);
    ASSERT_TRUE(raid);
    const block_device_ref ref = raid->as_block_device();
    EXPECT_EQ(all_of(*raid), some(static_cast<std::size_t>(ref.size_bytes()), 3));
    EXPECT_FALSE(raid->is_degraded());
    bytes one(512);
    EXPECT_TRUE(refs.at(0).try_read_blocks(10, one)); // it was written again
  }
}

TEST(RaidDisk, LeavesOutADiskThatCannotWrite) {
  for (const raid_level level : {raid_level::stripe, raid_level::mirror, raid_level::parity}) {
    std::vector<test_disk> disks(3);
    disks.at(1).cannot_write = true;
    const std::vector<block_device_ref> refs = refs_of(disks);
    std::vector<raid_member> members = members_of(refs);
    bytes memory(4096);
    auto raid = raid_disk<>::try_create(shape_of(level), members, memory);
    ASSERT_TRUE(raid);
    const block_device_ref ref = raid->as_block_device();
    const bytes data = some(static_cast<std::size_t>(ref.size_bytes()), 4);
    const auto written = ref.try_write_blocks(0, data);
    if (level == raid_level::stripe) {
      EXPECT_EQ(written.error(), error::io_error);
      continue;
    }
    ASSERT_TRUE(written);
    EXPECT_EQ(raid->member_state(1), raid_state::missing);
    EXPECT_EQ(all_of(*raid), data);
  }
}

TEST(RaidDisk, WritesARowWithoutReading) {
  std::vector<test_disk> disks(3);
  {
    const std::vector<block_device_ref> refs = refs_of(disks);
    std::vector<raid_member> members = members_of(refs);
    bytes memory(1024);
    auto raid = raid_disk<>::try_create(shape_of(raid_level::parity), members, memory);
    ASSERT_TRUE(raid);
    const bytes data = some(24 * 512, 1);
    ASSERT_TRUE(raid->as_block_device().try_write_blocks(8, data));
  }
  for (const test_disk &d : disks) {
    EXPECT_EQ(d.reads, 0U);
  }
}

TEST(RaidDisk, ScrubFindsAndRepairs) {
  for (const raid_level level : {raid_level::mirror, raid_level::parity}) {
    std::vector<test_disk> disks(3);
    const std::vector<block_device_ref> refs = refs_of(disks);
    std::vector<raid_member> members = members_of(refs);
    bytes memory(2048);
    auto raid = raid_disk<>::try_create(shape_of(level), members, memory);
    ASSERT_TRUE(raid);
    const block_device_ref ref = raid->as_block_device();
    const bytes data = some(static_cast<std::size_t>(ref.size_bytes()), 5);
    ASSERT_TRUE(ref.try_write_blocks(0, data));
    // Parity of the first row, and a copy.
    const bytes wrong = some(2 * 512, 6);
    ASSERT_TRUE(refs.at(2).try_write_blocks(8 + 1, wrong));
    raid_scrub look;
    look.repair = false;
    while (raid->scrub_some(look).value()) {
    }
    EXPECT_EQ(look.different, 2U);
    raid_scrub scrub;
    while (raid->scrub_some(scrub).value()) {
    }
    EXPECT_EQ(scrub.different, 2U);
    look = raid_scrub{};
    look.repair = false;
    while (raid->scrub_some(look).value()) {
    }
    EXPECT_EQ(look.different, 0U);
    EXPECT_EQ(all_of(*raid), data);
    ASSERT_TRUE(raid->remove(0));
    EXPECT_EQ(all_of(*raid), data);
  }
}

TEST(RaidDisk, RefusesWhatIsWrong) {
  std::vector<test_disk> disks(3);
  disks.at(2).block_size = 4096;
  const std::vector<block_device_ref> refs = refs_of(disks);
  std::vector<raid_member> members = members_of(refs);
  bytes memory(2048);
  const span<raid_member> all(members);
  const auto open = [&memory](const raid_shape &shape, span<raid_member> with) {
    const auto r = raid_disk<>::try_create(shape, with, memory);
    return r ? error::busy : r.error();
  };
  EXPECT_EQ(open(shape_of(raid_level::parity), all), error::invalid_argument); // different blocks
  EXPECT_EQ(open(shape_of(raid_level::parity), all.first(2)), error::invalid_argument);
  EXPECT_EQ(open(shape_of(raid_level::mirror), all.first(0)), error::invalid_argument);
  EXPECT_EQ(open(shape_of(raid_level::mirror), all.first(2)), error::busy);
  raid_shape large = shape_of(raid_level::mirror);
  large.member_blocks = 4089;
  EXPECT_EQ(open(large, all.first(2)), error::invalid_argument);
  large.member_blocks = std::numeric_limits<std::uint64_t>::max();
  EXPECT_EQ(open(large, all.first(2)), error::invalid_argument);
  raid_shape none = shape_of(raid_level::stripe);
  none.chunk_blocks = 0;
  EXPECT_EQ(open(none, all.first(2)), error::invalid_argument);
  members.at(0).state = raid_state::missing;
  EXPECT_EQ(open(shape_of(raid_level::stripe), span<raid_member>(members).first(2)), error::state_not_recoverable);
  bytes little(1023);
  EXPECT_EQ(raid_disk<>::try_create(shape_of(raid_level::mirror), span<raid_member>(members).first(2), little).error(),
            error::capacity_exceeded);
}

TEST(RaidMd, ReadsWhatLinuxWrote) {
  std::vector<test_disk> disks(4);
  put_metadata(disks.at(1), linux_c);
  put_metadata(disks.at(2), linux_b);
  put_metadata(disks.at(3), linux_a);
  const std::vector<block_device_ref> refs = refs_of(disks);
  bytes memory(4096 + 8192);
  EXPECT_EQ(try_read_md(refs.at(0), memory).error(), error::not_found);
  const auto old = try_read_md(refs.at(2), memory);
  ASSERT_TRUE(old);
  EXPECT_EQ(old->events, 19U);
  EXPECT_EQ(old->level, 5U);
  EXPECT_EQ(old->members, 3U);
  EXPECT_EQ(old->chunk, 8U);
  EXPECT_EQ(old->data_begins, 2048U);
  std::vector<raid_member> members(5);
  auto raid = try_open_md(refs, members, memory);
  ASSERT_TRUE(raid);
  EXPECT_EQ(raid->block_count(), 61440U);
  ASSERT_EQ(raid->member_count(), 3U);
  EXPECT_EQ(raid->member_state(0), raid_state::good);
  EXPECT_EQ(raid->member_state(1), raid_state::missing); // it says that it is good, but the others know more
  EXPECT_EQ(raid->member_state(2), raid_state::good);
  EXPECT_EQ(members.at(2).number, 3U);
  EXPECT_FALSE(raid->needs_scrub());
}

TEST(RaidMd, RemembersWhoIsOutOfDate) {
  for (const raid_level level : {raid_level::mirror, raid_level::parity}) {
    std::vector<test_disk> disks(3);
    bytes model;
    {
      const std::vector<block_device_ref> refs = refs_of(disks);
      std::vector<raid_member> members(3);
      bytes memory(4096 + 8192);
      ASSERT_TRUE(try_make_md(plan_of(level), refs, memory));
      auto raid = try_open_md(refs, members, memory);
      ASSERT_TRUE(raid);
      EXPECT_TRUE(raid->needs_scrub());
      raid_scrub scrub;
      while (raid->scrub_some(scrub).value()) {
      }
      const block_device_ref ref = raid->as_block_device();
      model = some(static_cast<std::size_t>(ref.size_bytes()), 8);
      const bytes first = some(model.size(), 7);
      ASSERT_TRUE(ref.try_write_blocks(0, first));
      ASSERT_TRUE(raid->remove(1));
      ASSERT_TRUE(ref.try_write_blocks(0, model));
      ASSERT_TRUE(raid->close());
    }
    test_disk fresh;
    {
      const std::vector<block_device_ref> refs = refs_of(disks);
      std::vector<raid_member> members(3);
      bytes memory(4096 + 8192);
      auto raid = try_open_md(refs, members, memory);
      ASSERT_TRUE(raid);
      EXPECT_FALSE(raid->needs_scrub());
      EXPECT_EQ(raid->member_state(1), raid_state::missing);
      EXPECT_EQ(all_of(*raid), model);
      ASSERT_TRUE(raid->replace(1, block_device_ref(fresh)));
      ASSERT_TRUE(raid->rebuild_some());
      ASSERT_TRUE(raid->rebuild_some());
      ASSERT_TRUE(raid->close());
    }
    disks.at(1) = fresh;
    const std::vector<block_device_ref> refs = refs_of(disks);
    std::vector<raid_member> members(3);
    bytes memory(4096 + 8192);
    auto raid = try_open_md(refs, members, memory);
    ASSERT_TRUE(raid);
    EXPECT_EQ(raid->member_state(1), raid_state::rebuilding);
    EXPECT_EQ(raid->member_rebuilt(1), 16U); // it goes on where it was
    while (raid->rebuild_some().value()) {
    }
    ASSERT_TRUE(raid->remove(0));
    EXPECT_EQ(all_of(*raid), model);
  }
}

TEST(RaidMd, LeavesOutOldCopies) {
  for (const raid_level level : {raid_level::mirror, raid_level::parity}) {
    std::vector<test_disk> disks(3);
    test_disk copy;
    bytes model;
    {
      const std::vector<block_device_ref> refs = refs_of(disks);
      std::vector<raid_member> members(3);
      bytes memory(4096 + 8192);
      md_plan plan = plan_of(level);
      plan.clean = true;
      ASSERT_TRUE(try_make_md(plan, refs, memory));
    }
    copy = disks.at(0);
    {
      const std::vector<block_device_ref> refs = refs_of(disks);
      std::vector<raid_member> members(3);
      bytes memory(4096 + 8192);
      auto raid = try_open_md(refs, members, memory);
      ASSERT_TRUE(raid);
      const block_device_ref ref = raid->as_block_device();
      model = some(static_cast<std::size_t>(ref.size_bytes()), 9);
      ASSERT_TRUE(ref.try_write_blocks(0, model));
      ASSERT_TRUE(raid->close());
    }
    std::swap(copy, disks.at(0)); // somebody puts a copy of an old state back
    {
      const std::vector<block_device_ref> refs = refs_of(disks);
      std::vector<raid_member> members(3);
      bytes memory(4096 + 8192);
      auto raid = try_open_md(refs, members, memory);
      ASSERT_TRUE(raid);
      EXPECT_EQ(raid->member_state(0), raid_state::missing);
      EXPECT_EQ(all_of(*raid), model);
    }
    std::swap(copy, disks.at(0));
    {
      const std::vector<block_device_ref> refs = refs_of(disks);
      std::vector<raid_member> members(3);
      bytes memory(4096 + 8192);
      auto raid = try_open_md(refs, members, memory);
      ASSERT_TRUE(raid);
      ASSERT_TRUE(raid->remove(2)); // and then the power fails: only one change of the metadata
    }
    const std::vector<block_device_ref> refs = refs_of(disks);
    std::vector<raid_member> members(3);
    bytes memory(4096 + 8192);
    auto raid = try_open_md(refs, members, memory);
    ASSERT_TRUE(raid);
    EXPECT_EQ(raid->member_state(0), raid_state::good);
    EXPECT_EQ(raid->member_state(2), raid_state::missing);
    EXPECT_EQ(all_of(*raid), model);
  }
}

TEST(RaidMd, SurvivesALossOfPowerAtAnyWrite) {
  for (const raid_level level : {raid_level::mirror, raid_level::parity}) {
    bool finished = false;
    for (std::uint64_t cut = 0; !finished; ++cut) {
      const power supply;
      std::vector<test_disk> disks(3);
      bytes before, after;
      bool done = false;
      {
        const std::vector<block_device_ref> refs = refs_of(disks);
        std::vector<raid_member> members(3);
        bytes memory(4096 + 4096);
        md_plan plan = plan_of(level);
        plan.clean = true;
        ASSERT_TRUE(try_make_md(plan, refs, memory));
        auto raid = try_open_md(refs, members, memory);
        ASSERT_TRUE(raid);
        const block_device_ref ref = raid->as_block_device();
        before = some(40 * 512, 1);
        ASSERT_TRUE(ref.try_write_blocks(0, before));
        ASSERT_TRUE(raid->close());
      }
      for (test_disk &d : disks) {
        d.supply = reloco::optional<const power &>(supply);
      }
      supply.set(cut);
      {
        const std::vector<block_device_ref> refs = refs_of(disks);
        std::vector<raid_member> members(3);
        bytes memory(4096 + 4096);
        auto raid = try_open_md(refs, members, memory);
        ASSERT_TRUE(raid);
        const block_device_ref ref = raid->as_block_device();
        after = some(21 * 512, 2);
        done = ref.try_write_blocks(5, after) && raid->close();
        finished = done && supply.is_on();
      }
      supply.set(std::numeric_limits<std::uint64_t>::max());
      const std::vector<block_device_ref> refs = refs_of(disks);
      std::vector<raid_member> members(3);
      bytes memory(4096 + 4096);
      auto raid = try_open_md(refs, members, memory);
      ASSERT_TRUE(raid) << cut;
      ASSERT_FALSE(raid->is_degraded()) << cut;
      raid_scrub scrub;
      scrub.repair = raid->needs_scrub();
      while (raid->scrub_some(scrub).value()) {
      }
      if (!scrub.repair) {
        ASSERT_EQ(scrub.different, 0U) << cut; // who says that all is right has to be right
      }
      const block_device_ref ref = raid->as_block_device();
      bytes now(40 * 512);
      ASSERT_TRUE(ref.try_read_blocks(0, now));
      for (std::size_t b = 0; b < 40; ++b) { // old or new, and what was not written is as before
        bool is_old = true;
        bool is_new = b >= 5 && b < 26;
        for (std::size_t i = 0; i < 512; ++i) {
          is_old = is_old && now.at(b * 512 + i) == before.at(b * 512 + i);
          is_new = is_new && now.at(b * 512 + i) == after.at((b - 5) * 512 + i);
        }
        ASSERT_TRUE(is_new || (is_old && !(done && b >= 5 && b < 26))) << cut << " " << b;
      }
      ASSERT_TRUE(raid->remove(cut % 3)); // the others agree with each other
      bytes without(40 * 512);
      ASSERT_TRUE(ref.try_read_blocks(0, without));
      ASSERT_EQ(without, now) << cut;
    }
  }
}

TEST(RaidMd, DoesNotGuess) {
  std::vector<test_disk> disks(3);
  {
    const std::vector<block_device_ref> refs = refs_of(disks);
    std::vector<raid_member> members(3);
    bytes memory(4096 + 4096);
    ASSERT_TRUE(try_make_md(plan_of(raid_level::parity), refs, memory));
    std::vector<raid_member> few(2);
    EXPECT_EQ(try_open_md(refs, few, memory).error(), error::capacity_exceeded);
    const span<const block_device_ref> two = span<const block_device_ref>(refs).first(2);
    EXPECT_EQ(try_open_md(two, members, memory).error(), error::state_not_recoverable); // not scrubbed yet
    md_options force;
    force.force = true;
    EXPECT_TRUE(try_open_md(two, members, memory, force));
    md_options other;
    other.uuid = md_uuid{};
    EXPECT_EQ(try_open_md(refs, members, memory, other).error(), error::not_found);
  }
  bytes page = disks.at(0).blocks.at(8);
  for (const std::size_t at : {std::size_t{20}, std::size_t{80}, std::size_t{200}, std::size_t{260}}) {
    bytes wrong = page;
    wrong.at(at) ^= std::byte{1};
    disks.at(0).blocks[8] = wrong;
    bytes memory(4096);
    EXPECT_EQ(try_read_md(block_device_ref(disks.at(0)), memory).error(), error::not_found) << at; // the checksum
  }
  disks.at(0).blocks[8] = page;
  test_disk twin = disks.at(1);
  disks.push_back(twin);
  const std::vector<block_device_ref> refs = refs_of(disks);
  std::vector<raid_member> members(3);
  bytes memory(4096 + 4096);
  EXPECT_EQ(try_open_md(refs, members, memory).error(), error::invalid_argument);
}
