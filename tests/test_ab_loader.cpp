// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#include "test_cell.hpp"

#include <gtest/gtest.h>
#include <structo/boot/ab_loader.hpp>
#include <structo/boot/block_flash.hpp>
#include <structo/boot/rollback_counter.hpp>
#include <structo/hw/otp_storage.hpp>
#include <structo/hw/ram_disk.hpp>

#include <reloco/array.hpp>
#include <reloco/crc.hpp>
#include <reloco/firmware_update.hpp>
#include <reloco/flash_store.hpp>
#include <reloco/optional.hpp>

#include <cstdint>

using namespace structo;
using reloco::error;
using reloco::firmware_header;

namespace {

template <typename T> error error_of(const reloco::result<T> &r) { return r ? error{} : r.error(); }

/** No signature at all, but one can be wrong. */
struct quick_seal {
  using signature_type = reloco::array<std::byte, 64>;
  reloco::result<signature_type> sign(reloco::span<const std::byte> message) const noexcept {
    signature_type out{};
    const std::uint32_t sum = reloco::crc32::compute(message);
    for (std::size_t i = 0; i < out.size(); ++i)
      out[i] = static_cast<std::byte>((sum >> (i % 24)) & 0xFF);
    return out;
  }
  reloco::result<void> verify(reloco::span<const std::byte> message, const signature_type &signature) const noexcept {
    const auto expected = sign(message);
    return expected && *expected == signature ? reloco::result<void>() : reloco::unexpected(error::security_violation);
  }
};

struct memory_flash {
  reloco::array<std::byte, 16 * 1024> bytes{};

  memory_flash() { bytes.fill(std::byte{0xFF}); }
  reloco::flash_geometry geometry() const noexcept { return {1024, 16, 8, std::byte{0xFF}}; }
  reloco::result<void> read(std::size_t at, reloco::span<std::byte> out) noexcept {
    out.copy_from(bytes.as_span().subspan(at, out.size()));
    return {};
  }
  reloco::result<void> program(std::size_t at, reloco::span<const std::byte> data) noexcept {
    for (std::size_t i = 0; i < data.size(); ++i) {
      EXPECT_EQ(bytes[at + i], std::byte{0xFF});
      bytes[at + i] = data[i];
    }
    return {};
  }
  reloco::result<void> erase(std::size_t sector) noexcept {
    bytes.as_span().subspan(sector * 1024, 1024).fill(std::byte{0xFF});
    return {};
  }
};

/** Lends a flash to what wants to own one. */
template <typename Flash> struct lent {
  const test_cell<Flash> &flash;
  reloco::flash_geometry geometry() const noexcept { return flash->geometry(); }
  reloco::result<void> read(std::size_t at, reloco::span<std::byte> out) noexcept { return flash->read(at, out); }
  reloco::result<void> program(std::size_t at, reloco::span<const std::byte> data) noexcept {
    return flash->program(at, data);
  }
  reloco::result<void> erase(std::size_t sector) noexcept { return flash->erase(sector); }
};

struct test_counter {
  std::uint32_t value = 0;
  bool readable = true;
  bool full = false;
  reloco::result<std::uint32_t> read() const noexcept {
    return readable ? reloco::result<std::uint32_t>(value) : reloco::unexpected(error::io_error);
  }
  reloco::result<void> advance_to(std::uint32_t v) noexcept {
    if (full)
      return reloco::unexpected(error::no_space);
    EXPECT_GT(v, value);
    value = v;
    return {};
  }
};

using program_bytes = reloco::array<std::byte, 3000>;

program_bytes program_of(std::uint32_t version) {
  program_bytes out{};
  for (std::size_t i = 0; i < out.size(); ++i)
    out[i] = static_cast<std::byte>((version * 31 + (version >> 24) * 7 + i * 13) & 0xFF);
  return out;
}

reloco::firmware_layout layout_of(std::size_t sectors) {
  reloco::firmware_layout out;
  out.first_sector = {0, sectors / 2};
  out.sectors = sectors / 2;
  out.image_offset = 128;
  out.product = 7;
  return out;
}

/** Installs @p version next to the program in slot @p running. */
template <typename Flash>
reloco::result<void> install(const test_cell<Flash> &flash, std::size_t running, std::uint32_t version) {
  quick_seal seal;
  const program_bytes program = program_of(version);
  RELOCO_ASSIGN_OR_RETURN(const auto digest, reloco::sha256(program.as_span()));
  RELOCO_ASSIGN_OR_RETURN(const firmware_header header,
                          reloco::make_firmware_header({7, version, program.size(), digest}, seal));
  reloco::firmware_slots<lent<Flash>, quick_seal> slots(lent<Flash>{flash}, layout_of(flash->geometry().sector_count),
                                                        seal);
  RELOCO_ASSIGN_OR_RETURN(const std::size_t there, slots.begin(running, header));
  RELOCO_RETURN_IF_ERROR(slots.write(program.as_span().subspan(there)));
  reloco::array<std::byte, 100> work{};
  return slots.finish(work);
}
template <typename Flash> reloco::result<void> confirm(const test_cell<Flash> &flash, std::size_t slot) {
  quick_seal seal;
  reloco::firmware_slots<lent<Flash>, quick_seal> slots(lent<Flash>{flash}, layout_of(flash->geometry().sector_count),
                                                        seal);
  return slots.confirm(slot);
}

class AbLoader : public ::testing::Test {
protected:
  using loader = boot::ab_loader<memory_flash, quick_seal, test_counter>;

  loader made() const { return loader(*flash, layout_of(16), *seal, *counter); }
  /** The version that starts now, or 0. */
  std::uint32_t start() const {
    loader l = made();
    const auto image = l.choose(*work);
    if (!image) {
      EXPECT_EQ(image.error(), error::not_found);
      return 0;
    }
    const auto program = l.load(*image, *ram);
    EXPECT_TRUE(program);
    EXPECT_EQ(*ram, program_of(image->info.version));
    return image->info.version;
  }

  const test_cell<memory_flash> flash{};
  const test_cell<quick_seal> seal{};
  const test_cell<test_counter> counter{};
  const test_cell<reloco::array<std::byte, 512>> work{};
  const test_cell<program_bytes> ram{};
};

TEST_F(AbLoader, StartsTheNewestAndGoesBack) {
  EXPECT_EQ(start(), 0u);
  ASSERT_TRUE(install(flash, 1, 0x0100'0001));
  EXPECT_EQ(start(), 0x0100'0001u);
  ASSERT_TRUE(confirm(flash, 0));
  ASSERT_TRUE(install(flash, 0, 0x0100'0002));
  for (int i = 0; i < 3; ++i)
    EXPECT_EQ(start(), 0x0100'0002u);
  EXPECT_EQ(start(), 0x0100'0001u); // it was never confirmed
}

TEST_F(AbLoader, CountsOnlyConfirmedEpochs) {
  ASSERT_TRUE(install(flash, 1, 0x0100'0001));
  EXPECT_EQ(start(), 0x0100'0001u);
  EXPECT_EQ(counter->value, 0u);
  ASSERT_TRUE(confirm(flash, 0));
  EXPECT_EQ(start(), 0x0100'0001u);
  EXPECT_EQ(counter->value, 1u);

  ASSERT_TRUE(install(flash, 0, 0x0200'0000));
  EXPECT_EQ(start(), 0x0200'0000u);
  EXPECT_EQ(counter->value, 1u); // the old one may still be needed
  ASSERT_TRUE(confirm(flash, 1));
  EXPECT_EQ(start(), 0x0200'0000u);
  EXPECT_EQ(counter->value, 2u);

  // Now the old one does not start, although it is signed and confirmed.
  ASSERT_TRUE(flash->erase(8));
  EXPECT_EQ(start(), 0u);
  counter->value = 1;
  EXPECT_EQ(start(), 0x0100'0001u);
}

TEST_F(AbLoader, GoesBackWithinAnEpoch) {
  ASSERT_TRUE(install(flash, 1, 0x0300'0001));
  ASSERT_TRUE(confirm(flash, 0));
  ASSERT_TRUE(install(flash, 0, 0x0300'0002));
  ASSERT_TRUE(confirm(flash, 1));
  EXPECT_EQ(start(), 0x0300'0002u);
  EXPECT_EQ(counter->value, 3u);
  ASSERT_TRUE(flash->erase(8));
  EXPECT_EQ(start(), 0x0300'0001u);
}

TEST_F(AbLoader, TellsIfTheCounterFails) {
  ASSERT_TRUE(install(flash, 1, 0x0100'0001));
  ASSERT_TRUE(confirm(flash, 0));
  loader l = made();
  counter->full = true;
  EXPECT_TRUE(l.choose(*work));
  EXPECT_EQ(l.counter_error().value_or(error{}), error::no_space);
  counter->full = false;
  EXPECT_TRUE(l.choose(*work));
  EXPECT_FALSE(l.counter_error());
  counter->readable = false;
  EXPECT_EQ(error_of(l.choose(*work)), error::io_error);
}

TEST_F(AbLoader, ChecksWhatItLoaded) {
  ASSERT_TRUE(install(flash, 1, 5));
  loader l = made();
  const auto image = l.choose(*work);
  ASSERT_TRUE(image);
  EXPECT_EQ(error_of(l.load(*image, ram->as_span().first(2999))), error::file_too_large);
  EXPECT_TRUE(l.load(*image, *ram));
  flash->bytes[image->at + 2000] ^= std::byte{1}; // somebody has their hands on the bus
  EXPECT_EQ(error_of(l.load(*image, *ram)), error::security_violation);
}

// ---- fuses ----

struct fuses {
  reloco::array<std::byte, 32> bytes{};
  std::size_t weak = ~std::size_t{0}; ///< A bit that does not take.
  unsigned pulses = 0;
};

} // namespace

template <> struct structo::hw::otp_storage_traits<fuses> {
  static std::size_t size_bytes(fuses &f) noexcept { return f.bytes.size(); }
  static reloco::result<void> try_read(fuses &f, std::size_t offset, reloco::span<std::byte> dst) noexcept {
    dst.copy_from(f.bytes.as_span().subspan(offset, dst.size()));
    return {};
  }
  static reloco::result<void> try_program(fuses &f, std::size_t offset, reloco::span<const std::byte> bits) noexcept {
    for (std::size_t i = 0; i < bits.size(); ++i) {
      std::byte b = bits[i];
      if (f.weak / 8 == offset + i)
        b &= ~static_cast<std::byte>(1u << (f.weak % 8));
      f.bytes[offset + i] |= b;
    }
    ++f.pulses;
    return {};
  }
};

namespace {

TEST(OtpRollbackCounter, Counts) {
  const test_cell<fuses> otp;
  const boot::otp_rollback_counter counter(hw::otp_storage_ref(*otp), 4, 3);
  EXPECT_EQ(counter.limit(), 24u);
  for (std::uint32_t i = 0; i <= 24; ++i) {
    ASSERT_TRUE(counter.advance_to(i));
    ASSERT_EQ(counter.read().value_or(99), i);
  }
  EXPECT_EQ(error_of(counter.advance_to(25)), error::no_space);
  EXPECT_EQ(otp->bytes[3], std::byte{0});
  EXPECT_EQ(otp->bytes[4], std::byte{0xFF});
  EXPECT_EQ(otp->bytes[9], std::byte{0xFF});
  EXPECT_EQ(otp->bytes[10], std::byte{0});
}

TEST(OtpRollbackCounter, JumpsAndStays) {
  const test_cell<fuses> otp;
  const boot::otp_rollback_counter counter(hw::otp_storage_ref(*otp), 0, 4);
  ASSERT_TRUE(counter.advance_to(19));
  EXPECT_EQ(counter.read().value_or(0), 19u);
  const unsigned pulses = otp->pulses;
  ASSERT_TRUE(counter.advance_to(7));
  EXPECT_EQ(otp->pulses, pulses);
  EXPECT_EQ(counter.read().value_or(0), 19u);
}

TEST(OtpRollbackCounter, SurvivesABadFuse) {
  const test_cell<fuses> otp;
  otp->weak = 4; // number 5, in the first copy
  const boot::otp_rollback_counter two(hw::otp_storage_ref(*otp), 0, 2);
  ASSERT_TRUE(two.advance_to(5));
  EXPECT_EQ(two.read().value_or(0), 5u);

  otp->weak = 8 * 16 + 1;
  const boot::otp_rollback_counter one(hw::otp_storage_ref(*otp), 16, 2, 1);
  EXPECT_EQ(error_of(one.advance_to(2)), error::io_error);
  ASSERT_TRUE(one.advance_to(3)); // the next one takes
  EXPECT_EQ(one.read().value_or(0), 3u);

  const boot::otp_rollback_counter outside(hw::otp_storage_ref(*otp), 31, 2);
  EXPECT_EQ(error_of(outside.read()), error::out_of_range);
  EXPECT_EQ(error_of(boot::otp_rollback_counter(hw::otp_storage_ref(*otp), 0, 0).read()), error::invalid_argument);
}

// ---- disks ----

template <std::size_t Block, std::size_t Work> struct disk_flash {
  reloco::array<std::byte, 64 * 1024> bytes{};
  reloco::array<std::byte, Work> work{};
  hw::ram_disk disk{bytes, Block};
  boot::block_flash flash{hw::block_device_ref(disk), 4096, work};

  disk_flash() = default;
  disk_flash(const disk_flash &) = delete;
  disk_flash &operator=(const disk_flash &) = delete;

  reloco::flash_geometry geometry() const noexcept { return flash.geometry(); }
  reloco::result<void> read(std::size_t at, reloco::span<std::byte> out) noexcept { return flash.read(at, out); }
  reloco::result<void> program(std::size_t at, reloco::span<const std::byte> data) noexcept {
    return flash.program(at, data);
  }
  reloco::result<void> erase(std::size_t sector) noexcept { return flash.erase(sector); }
};

template <typename T> class BlockFlash : public ::testing::Test {};
using disks = ::testing::Types<disk_flash<512, 512>, disk_flash<512, 1500>, disk_flash<4096, 4096>>;
TYPED_TEST_SUITE(BlockFlash, disks, );

TYPED_TEST(BlockFlash, HoldsPrograms) {
  const test_cell<TypeParam> flash;
  ASSERT_EQ(flash->geometry().sector_count, 16u);
  const test_cell<quick_seal> seal;
  const test_cell<test_counter> counter;
  reloco::array<std::byte, 700> work{};
  const test_cell<program_bytes> ram;
  for (std::uint32_t version = 1; version < 5; ++version) {
    const std::size_t slot = 1 - version % 2;
    ASSERT_TRUE(install(flash, 1 - slot, version));
    boot::ab_loader<TypeParam, quick_seal, test_counter> loader(*flash, layout_of(16), *seal, *counter, 0);
    auto image = loader.choose(work);
    ASSERT_TRUE(image);
    EXPECT_EQ(image->slot, slot);
    ASSERT_TRUE(loader.load(*image, *ram));
    EXPECT_EQ(*ram, program_of(version));
    ASSERT_TRUE(confirm(flash, slot));
    ASSERT_TRUE(loader.choose(work));
    EXPECT_EQ(counter->value, version);
  }
}

TYPED_TEST(BlockFlash, HoldsSettings) {
  const test_cell<TypeParam> flash;
  auto store = reloco::flash_store<lent<TypeParam>>::open(lent<TypeParam>{flash});
  ASSERT_TRUE(store);
  for (unsigned i = 0; i < 300; ++i) {
    reloco::array<std::byte, 100> value{};
    value.fill(static_cast<std::byte>(i & 0xFF));
    ASSERT_TRUE(store->put("a", value.as_span()));
  }
  reloco::array<std::byte, 100> got{};
  ASSERT_TRUE(store->get("a", got));
  EXPECT_EQ(got[99], std::byte{299 & 0xFF});
}

TEST(BlockFlashLimits, RefusesWhatDoesNotFit) {
  reloco::array<std::byte, 8192> bytes{};
  reloco::array<std::byte, 512> work{};
  hw::ram_disk disk(bytes, 512);
  const hw::block_device_ref ref(disk);
  EXPECT_EQ(boot::block_flash(ref, 1000, work).geometry().sector_count, 0u);
  EXPECT_EQ(boot::block_flash(ref, 4096, work.as_span().first(100)).geometry().sector_count, 0u);
  boot::block_flash flash(ref, 4096, work);
  EXPECT_EQ(flash.geometry().sector_count, 2u);
  EXPECT_EQ(error_of(flash.erase(2)), error::out_of_bounds);
  reloco::array<std::byte, 64> some{};
  EXPECT_EQ(error_of(flash.read(8192 - 63, some)), error::out_of_bounds);
  EXPECT_EQ(error_of(flash.program(8192, some.as_span())), error::out_of_bounds);
}

} // namespace
