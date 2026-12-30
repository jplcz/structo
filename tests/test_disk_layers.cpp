// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// hw/verity_disk.hpp and hw/crypt_disk.hpp. Built twice: with a crypto library, if there is one, also with real AES.

#include <gtest/gtest.h>

#include <structo/hw/crypt_disk.hpp>
#include <structo/hw/ram_disk.hpp>
#include <structo/hw/verity_disk.hpp>

#include <reloco/array.hpp>
#include <reloco/digest.hpp>
#if defined(RELOCO_CRYPTO_OPENSSL)
#include <reloco/xts.hpp>
#endif

#include <cstdint>
#include <string>
#include <vector>

namespace {

using namespace structo::hw;
using reloco::error;
using reloco::result;
using reloco::span;
using bytes = std::vector<std::byte>;

bytes picture(std::size_t size) {
  bytes out;
  for (std::size_t i = 0; i < size; ++i) {
    out.push_back(static_cast<std::byte>(((i * 31) ^ (i >> 9U)) & 0xFFU));
  }
  return out;
}
std::string hex(span<const std::byte> v) {
  const std::string digits = "0123456789abcdef";
  std::string out;
  for (const std::byte b : v) {
    out += digits.at(std::to_integer<unsigned>(b) >> 4U);
    out += digits.at(std::to_integer<unsigned>(b) & 15U);
  }
  return out;
}
std::string digest(const bytes &v) {
  const auto d = reloco::sha256(v);
  return d ? hex(d->as_span()) : "none";
}

// What `veritysetup format --salt=0011223344556677 --uuid=12345678-1234-1234-1234-123456789abc --data-block-size=512
// --hash-block-size=512` says of picture(300 * 512).
constexpr const char *verity_root = "d014ddda892102c3d1bf959d4fe95ab3b16c01e6bdfaa018f4f64d88b6f230af";
constexpr const char *verity_file = "839f4f7202c788d1ece3757c2dffdae6f4627894e143345223b4f3dd337b4e35"; // its SHA-256

struct verity_image {
  bytes image = picture(300 * 512);
  bytes hashes = bytes(23 * 512);
  bytes salt = {std::byte{0x00}, std::byte{0x11}, std::byte{0x22}, std::byte{0x33},
                std::byte{0x44}, std::byte{0x55}, std::byte{0x66}, std::byte{0x77}};
  reloco::sha256_digest root{};

  void make() {
    const bytes uuid = {std::byte{0x12}, std::byte{0x34}, std::byte{0x56}, std::byte{0x78},
                        std::byte{0x12}, std::byte{0x34}, std::byte{0x12}, std::byte{0x34},
                        std::byte{0x12}, std::byte{0x34}, std::byte{0x12}, std::byte{0x34},
                        std::byte{0x56}, std::byte{0x78}, std::byte{0x9a}, std::byte{0xbc}};
    reloco::merkle_shape shape;
    shape.image_size = image.size();
    shape.block_size = 512;
    shape.salt = salt;
    ASSERT_EQ(shape.tree_size() + 512, hashes.size());
    ram_disk disk(hashes);
    const block_device_ref ref(disk);
    const verity_area tree(ref, 512);
    bytes memory(shape.writer_memory());
    reloco::merkle_writer<const verity_area> writer(shape, memory, tree);
    writer.update(image);
    const auto made = writer.finish();
    ASSERT_TRUE(made);
    root = *made;
    bytes first(512);
    ASSERT_TRUE(write_verity_superblock(first, shape, uuid));
    ASSERT_TRUE(ref.try_write_blocks(0, first));
  }
};

// Not a cipher: only shows which number each sector had.
struct numbering {
  std::vector<std::uint64_t> numbers;
  bool broken = false;

  result<void> encrypt(span<std::byte> sector, std::uint64_t number) { return change(sector, number); }
  result<void> decrypt(span<std::byte> sector, std::uint64_t number) { return change(sector, number); }
  result<void> change(span<std::byte> sector, std::uint64_t number) {
    if (broken) {
      return reloco::unexpected(error::unsupported_operation);
    }
    numbers.push_back(number);
    for (std::byte &b : sector) {
      b ^= static_cast<std::byte>(number * 5 + 1);
    }
    return {};
  }
};

} // namespace

TEST(VerityDisk, IsWhatVeritysetupMakes) {
  verity_image v;
  v.make();
  EXPECT_EQ(hex(v.root.as_span()), verity_root);
  EXPECT_EQ(digest(v.hashes), verity_file);
}

TEST(VerityDisk, ReadsAndNoticesChanges) {
  verity_image v;
  v.make();
  const auto super = verity_superblock::try_parse(v.hashes);
  ASSERT_TRUE(super);
  EXPECT_EQ(super->algorithm(), "sha256");
  EXPECT_EQ(hex(super->uuid()), "123456781234123412341234"
                                "56789abc");
  EXPECT_EQ(super->tree_begins(0), 512U);
  EXPECT_EQ(super->tree_begins(1000), 1536U);
  const reloco::merkle_shape shape = super->shape();
  EXPECT_EQ(shape.image_size, v.image.size());

  bytes image = v.image;
  bytes hashes = v.hashes;
  ram_disk image_disk(image);
  ram_disk hash_disk(hashes);
  const block_device_ref image_ref(image_disk);
  const block_device_ref hash_ref(hash_disk);
  const verity_area data(image_ref);
  const verity_area tree(hash_ref, super->tree_begins(0));
  bytes out(300 * 512);
  {
    bytes memory(shape.reader_memory(3));
    verity_disk disk(shape, v.root, memory, data, tree);
    const block_device_ref ref(disk);
    EXPECT_EQ(ref.block_size(), 512U);
    EXPECT_EQ(ref.block_count(), 300U);
    EXPECT_TRUE(ref.is_read_only());
    EXPECT_TRUE(ref.is_available());
    ASSERT_TRUE(ref.try_read_blocks(0, out));
    EXPECT_EQ(out, v.image);
    EXPECT_EQ(ref.try_write_blocks(0, out).error(), error::unsupported_operation);
  }
  bytes one(512);
  bytes there(512);
  ASSERT_TRUE(image_ref.try_read_blocks(77, there));
  there.at(5) ^= std::byte{1};
  ASSERT_TRUE(image_ref.try_write_blocks(77, there));
  {
    bytes memory(shape.reader_memory(3));
    verity_disk disk(shape, v.root, memory, data, tree);
    const block_device_ref ref(disk);
    EXPECT_TRUE(ref.try_read_blocks(76, one));
    EXPECT_EQ(ref.try_read_blocks(77, one).error(), error::security_violation);
    EXPECT_EQ(one, bytes(512));
    EXPECT_TRUE(ref.try_read_blocks(78, one));
  }
  ASSERT_TRUE(hash_ref.try_read_blocks(22, there)); // the hashes of the last blocks
  there.at(0) ^= std::byte{1};
  ASSERT_TRUE(hash_ref.try_write_blocks(22, there));
  bytes memory(shape.reader_memory(3));
  verity_disk disk(shape, v.root, memory, data, tree);
  EXPECT_EQ(block_device_ref(disk).try_read_blocks(299, one).error(), error::security_violation);
}

TEST(VerityDisk, RefusesWhatIsWrong) {
  bytes b(512);
  EXPECT_EQ(verity_superblock::try_parse(b).error(), error::not_found);
  EXPECT_EQ(verity_superblock::try_parse(span<const std::byte>(b).first(511)).error(), error::invalid_argument);
  reloco::merkle_shape shape;
  shape.image_size = 4096;
  ASSERT_TRUE(write_verity_superblock(b, shape));
  ASSERT_TRUE(verity_superblock::try_parse(b));
  struct change {
    std::size_t at;
    unsigned value;
    error what;
  };
  for (const change c : {change{12, 0, error::unsupported_operation}, change{65, 8, error::unsupported_operation},
                         change{8, 2, error::unsupported_operation}, change{81, 2, error::invalid_argument},
                         change{72, 0, error::invalid_argument}, change{79, 0x80, error::invalid_argument}}) {
    bytes wrong = b;
    wrong.at(c.at) = static_cast<std::byte>(c.value);
    EXPECT_EQ(verity_superblock::try_parse(wrong).error(), c.what) << c.at;
  }
  bytes zero = b; // blocks of no size
  zero.at(65) = std::byte{0};
  zero.at(69) = std::byte{0};
  EXPECT_EQ(verity_superblock::try_parse(zero).error(), error::invalid_argument);

  shape.image_size = 4000;
  EXPECT_EQ(write_verity_superblock(b, shape).error(), error::invalid_argument);
  bytes storage(8192);
  ram_disk below(storage);
  const verity_area area{block_device_ref(below)};
  bytes memory(shape.reader_memory(1));
  verity_disk odd(shape, reloco::sha256_digest{}, memory, area, area);
  EXPECT_EQ(block_device_ref(odd).block_count(), 0U);
  shape.image_size = 4096;
  bytes little(100);
  verity_disk small(shape, reloco::sha256_digest{}, little, area, area);
  bytes out(4096);
  EXPECT_EQ(block_device_ref(small).try_read_blocks(0, out).error(), error::capacity_exceeded);
  EXPECT_EQ(area.read(5, out).error(), error::invalid_argument);
}

TEST(CryptDisk, NumbersSectorsAsDmCrypt) {
  bytes storage(16384);
  ram_disk store(storage);
  const block_device_ref below(store);
  bytes memory(4096);
  struct example {
    crypt_options options;
    std::vector<std::uint64_t> numbers; // of what is written to bytes 4096 to 12287
  };
  crypt_options small, first, large, larger;
  small.sector_size = 2048;
  first.first_sector = std::uint64_t{1} << 33U;
  first.sector_size = 4096;
  large.sector_size = 4096;
  large.large_sectors = true;
  larger = large;
  larger.first_sector = 80;
  for (const example &e :
       {example{{}, {8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23}}, example{small, {8, 12, 16, 20}},
        example{first, {8589934600, 8589934608}}, example{large, {1, 2}}, example{larger, {11, 12}}}) {
    numbering cipher;
    crypt_disk<numbering> disk(cipher, below, memory, e.options);
    const block_device_ref ref(disk);
    ASSERT_EQ(ref.block_size(), e.options.sector_size);
    ASSERT_EQ(ref.block_count(), storage.size() / e.options.sector_size);
    const bytes data = picture(8192);
    ASSERT_TRUE(ref.try_write_blocks(4096 / ref.block_size(), data));
    EXPECT_EQ(cipher.numbers, e.numbers);
    bytes raw(8192);
    ASSERT_TRUE(below.try_read_blocks(8, raw));
    EXPECT_NE(raw, data);
    bytes back(8192);
    ASSERT_TRUE(ref.try_read_blocks(4096 / ref.block_size(), back));
    EXPECT_EQ(back, data);
    EXPECT_TRUE(ref.try_flush());
    EXPECT_FALSE(ref.is_read_only());
  }
}

TEST(CryptDisk, LeavesNothingReadableBehind) {
  bytes storage(4096);
  ram_disk store(storage);
  const block_device_ref below(store);
  bytes memory(1024);
  numbering cipher;
  cipher.broken = true;
  crypt_disk<numbering> disk(cipher, below, memory);
  const block_device_ref ref(disk);
  bytes data(4096, std::byte{9});
  EXPECT_EQ(ref.try_write_blocks(0, data).error(), error::unsupported_operation);
  bytes raw(4096);
  ASSERT_TRUE(below.try_read_blocks(0, raw));
  EXPECT_EQ(raw, bytes(4096));
  EXPECT_EQ(ref.try_read_blocks(0, data).error(), error::unsupported_operation);
  EXPECT_EQ(data, bytes(4096));
}

TEST(CryptDisk, RefusesWhatIsWrong) {
  bytes storage(8192);
  ram_disk below(storage);
  bytes other(5200);
  ram_disk odd(other, 520);
  bytes memory(4096);
  numbering cipher;
  crypt_options sector, first, large;
  sector.sector_size = 700;
  first.sector_size = 4096;
  first.first_sector = 7;
  large.sector_size = 8192;
  for (const crypt_options &o : {sector, first, large}) {
    crypt_disk<numbering> disk(cipher, block_device_ref(below), memory, o);
    EXPECT_EQ(disk.block_size(), 0U);
    bytes out(512);
    EXPECT_FALSE(block_device_ref(disk).try_read_blocks(0, out));
  }
  EXPECT_EQ(crypt_disk<numbering>(cipher, block_device_ref(odd), memory).block_size(), 0U);
  EXPECT_EQ(crypt_disk<numbering>(cipher, block_device_ref(), memory).block_size(), 0U);
  EXPECT_EQ(crypt_disk<numbering>(cipher, block_device_ref(below), {}).block_size(), 0U);
}

#if defined(RELOCO_CRYPTO_OPENSSL)
TEST(CryptDisk, WritesWhatDmCryptReads) {
  bytes key;
  for (unsigned i = 0; i < 64; ++i) {
    key.push_back(static_cast<std::byte>((i * 7 + 3) & 0xFFU));
  }
  reloco::aes_256_xts cipher(key);
  const bytes data = picture(16384);
  crypt_options plain, sectors, large, far;
  sectors.sector_size = 4096;
  sectors.first_sector = 8;
  large = sectors;
  large.large_sectors = true;
  far.sector_size = 1024;
  far.first_sector = std::uint64_t{1} << 33U;
  struct example {
    crypt_options options;
    std::string expected; // calculated by Python's cryptography module
  };
  for (const example &e : {example{plain, "d74081fc5efde4708d26062e490fcf8a89aea6e93efddeeee56044d9d75639c6"},
                           example{sectors, "8d838fc748d2995ecf04299a6aeb7a08284574670bd3790c5adae4c5176972a9"},
                           example{large, "2814209c0a29713700f5c8bb1f27988d3ab863b1acca8b53beee2766e56980e5"},
                           example{far, "b6e3f4d4f0728c8015d50fa53d05e0e65929a87f4878977ec4a25070d4d10c2e"}}) {
    bytes storage(16384);
    {
      ram_disk below(storage);
      bytes memory(5000);
      crypt_disk<reloco::aes_256_xts> disk(cipher, block_device_ref(below), memory, e.options);
      ASSERT_TRUE(block_device_ref(disk).try_write_blocks(0, data));
      bytes back(16384);
      ASSERT_TRUE(block_device_ref(disk).try_read_blocks(0, back));
      EXPECT_EQ(back, data);
    }
    EXPECT_EQ(digest(storage), e.expected);
  }
}
#endif
