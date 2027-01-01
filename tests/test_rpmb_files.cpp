// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// Files in an RPMB, over a model of its blocks that can lose its power before any write, and over the real protocol
// with an attacker in between.

#include <structo/fs/rpmb_file_cipher.hpp>
#include <structo/fs/rpmb_files.hpp>
#include <structo/fs/rpmb_filesystem.hpp>

#include "rpmb_test_device.hpp"
#include "test_cell.hpp"

#include <reloco/array.hpp>
#include <reloco/optional.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <random>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace fs = structo::fs;
using reloco::error;
using bytes = std::vector<std::byte>;

namespace {

/** Of what should have failed. */
template <typename T> error error_of(const reloco::result<T> &r) {
  EXPECT_FALSE(r);
  return r ? error::interrupted : r.error();
}

/** What `hw::rpmb` does, without frames. */
struct block_model {
  std::vector<reloco::array<std::byte, 256>> blocks;
  std::uint32_t counter = 0;
  std::size_t at_once = 1;
  unsigned left = 0; ///< Writes until the power goes; 0: it stays.
  bool is_off = false;
  bool does_last = false;       ///< The last write before that is done, though it seems not to be.
  bool fails_with_many = false; ///< As some controllers.
  bool is_worn = false;
  unsigned reads = 0;
  unsigned writes = 0;

  explicit block_model(std::size_t size) : blocks(size) {}

  [[nodiscard]] std::size_t most_written() const noexcept { return at_once; }
  reloco::result<std::uint32_t> write_counter() const noexcept {
    return is_off ? reloco::result<std::uint32_t>(reloco::unexpected(error::io_error)) : counter;
  }
  reloco::result<void> read(std::uint16_t first, reloco::span<std::byte> out, reloco::span<std::byte> frames) noexcept {
    EXPECT_GE(frames.size(), 512u);
    EXPECT_EQ(out.size() % 256, 0u);
    if (is_off)
      return reloco::unexpected(error::io_error);
    ++reads;
    for (std::size_t i = 0; i < out.size() / 256; ++i)
      out.subspan(i * 256, 256).copy_from(blocks.at(first + i));
    return {};
  }
  reloco::result<void> write(std::uint16_t first, reloco::span<const std::byte> data,
                             reloco::span<std::byte> frames) noexcept {
    const std::size_t n = data.size() / 256;
    EXPECT_TRUE(data.size() % 256 == 0 && n != 0 && n <= at_once && frames.size() >= n * 512);
    if (is_off)
      return reloco::unexpected(error::io_error);
    if (is_worn)
      return reloco::unexpected(error::no_space);
    if (fails_with_many && n > 1) {
      at_once = 1;
      return reloco::unexpected(error::timed_out);
    }
    is_off = left != 0 && --left == 0;
    if (is_off && !does_last)
      return reloco::unexpected(error::io_error);
    ++counter;
    ++writes;
    for (std::size_t i = 0; i < n; ++i)
      blocks.at(first + i).as_span().copy_from(data.subspan(i * 256, 256));
    return is_off ? reloco::result<void>(reloco::unexpected(error::io_error)) : reloco::result<void>();
  }
};

/** Not a cipher, but the same twice gives nothing. Sees to it that no nonce is used for two different things. */
struct watching_cipher {
  reloco::optional<std::map<std::pair<std::uint64_t, std::size_t>, bytes> &> seen{};
  std::uint64_t key = 0;
  unsigned char secret = 1;

  reloco::result<void> begin(reloco::span<const std::byte> id) noexcept {
    key = secret;
    for (const std::byte b : id)
      key = key * 1099511628211u + std::to_integer<unsigned>(b);
    return {};
  }
  reloco::result<void> crypt(const reloco::array<std::byte, 12> &nonce, reloco::span<std::byte> data) noexcept {
    std::uint64_t n = 0;
    for (std::size_t i = 0; i < 8; ++i)
      n = n << 8 | std::to_integer<std::uint64_t>(nonce[i]);
    for (std::size_t i = 8; i < 12; ++i)
      EXPECT_EQ(nonce[i], std::byte{0});
    std::uint32_t number = 0;
    for (std::size_t i = 8; i-- != 4;)
      number = number << 8 | std::to_integer<std::uint32_t>(nonce[i]);
    EXPECT_TRUE(number < 64 || number == 0xFFFF'FFFFu) << number;
    bytes before(data.size());
    reloco::span<std::byte>(before).copy_from(data);
    std::minstd_rand stream(static_cast<unsigned>((key ^ n * 0x9E37'79B9'7F4A'7C15u) >> 33) | 1u);
    for (std::byte &b : data)
      b ^= static_cast<std::byte>(stream() >> 7 & 0xFF);
    if (seen) {
      // One text, and what it is encrypted: decrypting is the same the other way around.
      bytes after(data.size());
      reloco::span<std::byte>(after).copy_from(data);
      bytes &known = (*seen)[{n, data.size()}];
      if (known.empty())
        known = std::min(before, after);
      EXPECT_EQ(known, std::min(before, after)) << "a nonce was used twice";
    }
    return {};
  }
};

using device_type = test_cell<block_model>;
using volume_type = fs::rpmb_volume<block_model>;
using store = fs::rpmb_files<block_model, watching_cipher, 64>; // so it often runs out of numbers

bytes some(std::size_t size, unsigned seed) {
  bytes out(size);
  for (std::size_t i = 0; i < size; ++i)
    out.at(i) = static_cast<std::byte>((seed * 31 + i * 7 + i / 256 * 3 + 1) & 0xFF);
  return out;
}
const bytes id = some(16, 77);
/** What a call gets that ends with the line. */
reloco::span<const std::byte> in(const bytes &b RELOCO_LIFETIMEBOUND) { return b; }

/** What is behind the first @p skip bytes. */
bytes part_of(const bytes &all, std::size_t skip) {
  bytes out(all.size() - skip);
  reloco::span<std::byte>(out).copy_from(reloco::span<const std::byte>(all).subspan(skip));
  return out;
}
/** What `write` does. */
void overwrite(bytes &to, std::size_t offset, const bytes &data) {
  if (data.empty())
    return;
  to.resize(std::max(to.size(), offset + data.size()));
  reloco::span<std::byte>(to).subspan(offset, data.size()).copy_from(data);
}

using contents = std::map<std::string, bytes>;

template <typename Files> bytes get(Files &f, const std::string &name) {
  const auto size = f.size(reloco::string_view(name.data(), name.size()));
  EXPECT_TRUE(size) << name;
  bytes out(size ? *size : 0);
  const auto got = f.get(reloco::string_view(name.data(), name.size()), out);
  EXPECT_TRUE(got && *got == out.size()) << name;
  return out;
}
/** All files there are. */
template <typename Files> contents all_of(Files &f) {
  contents out;
  std::size_t cursor = 0;
  fs::rpmb_file_info info;
  for (;;) {
    const auto more = f.next(cursor, info);
    EXPECT_TRUE(more);
    if (!more || !*more)
      return out;
    std::string name;
    for (const char c : info.name_view())
      name += c;
    EXPECT_EQ(out.count(name), 0u);
    out[name] = get(f, name);
    EXPECT_EQ(out[name].size(), info.size);
  }
}

template <std::size_t Blocks = 256, std::size_t Records = 16, std::size_t AtOnce = 4, std::size_t Lists = 2>
struct RELOCO_POINTER bench {
  test_cell<fs::rpmb_files_memory<Blocks, Records, AtOnce, Lists>> memory{};
  test_cell<watching_cipher> cipher{};
  store files;

  explicit bench(const device_type &d, std::uint32_t first = 0, unsigned char secret = 1)
      : files(volume_type(*d, {first, static_cast<std::uint32_t>(d->blocks.size()) - first}), *cipher,
              memory->space()) {
    cipher->secret = secret;
  }
  bench(const bench &) = delete;
  bench &operator=(const bench &) = delete;
};

TEST(RpmbFiles, KeepsFiles) {
  const device_type d(std::size_t{200});
  {
    bench<> b(d, 5);
    EXPECT_EQ(error_of(b.files.put("a", id)), error::invalid_state);
    EXPECT_EQ(error_of(b.files.mount()), error::not_found);
    ASSERT_TRUE(b.files.format(id, 8));
    EXPECT_TRUE(all_of(b.files).empty());
    ASSERT_TRUE(b.files.put("small", in(some(212, 1))));
    ASSERT_TRUE(b.files.put("empty", {}));
    ASSERT_TRUE(b.files.put("large", in(some(5000, 2))));
    ASSERT_TRUE(b.files.put(std::string(64, 'n').c_str(), in(some(165, 3))));
    EXPECT_EQ(error_of(b.files.put(std::string(65, 'n').c_str(), {})), error::name_too_long);
    EXPECT_EQ(error_of(b.files.put("", {})), error::invalid_argument);
    bytes few(100);
    EXPECT_EQ(error_of(b.files.get("small", few)), error::capacity_exceeded);
    EXPECT_EQ(error_of(b.files.get("none", few)), error::not_found);
  }
  bench<> b(d, 5);
  ASSERT_TRUE(b.files.mount());
  const contents expected{
      {"small", some(212, 1)}, {"empty", {}}, {"large", some(5000, 2)}, {std::string(64, 'n'), some(165, 3)}};
  EXPECT_EQ(all_of(b.files), expected);
  for (std::size_t i = 0; i < 5; ++i)
    EXPECT_EQ(d->blocks.at(i), (reloco::array<std::byte, 256>{})) << i;
  bytes part(1000);
  const auto got = b.files.read("large", 4300, part);
  ASSERT_TRUE(got);
  EXPECT_EQ(*got, 700u);
  const bytes large = some(5000, 2);
  part.resize(700);
  EXPECT_EQ(part, part_of(large, 4300));
  const auto behind = b.files.read("large", 5000, part);
  EXPECT_TRUE(behind && *behind == 0);

  bench<> wrong(d, 5, 2);
  EXPECT_EQ(error_of(wrong.files.mount()), error::security_violation);
  bench<256, 4> less(d, 5);
  EXPECT_EQ(error_of(less.files.mount()), error::capacity_exceeded);
  bench<64, 16> bits(d, 5);
  EXPECT_EQ(error_of(bits.files.mount()), error::capacity_exceeded);
  bench<> elsewhere(d, 6);
  EXPECT_EQ(error_of(elsewhere.files.mount()), error::not_found);
}

// A small file costs one write, a large one its pieces and one more.
TEST(RpmbFiles, NeedsFewWrites) {
  const device_type d(std::size_t{200});
  d->at_once = 4;
  bench<> b(d);
  ASSERT_TRUE(b.files.format(id, 8));
  auto cost = [&d](auto f) {
    d->writes = 0;
    EXPECT_TRUE(f());
    return d->writes;
  };
  EXPECT_EQ(cost([&] { return b.files.put("a", in(some(200, 1))); }), 1u);
  EXPECT_EQ(cost([&] { return b.files.write("a", 10, in(some(20, 2))); }), 1u);
  EXPECT_EQ(cost([&] { return b.files.put("b", in(some(4096, 1))); }), 5u);
  EXPECT_EQ(cost([&] { return b.files.write("b", 300, in(some(20, 2))); }), 2u);
  EXPECT_EQ(cost([&] { return b.files.rename("b", "c"); }), 1u);
  EXPECT_EQ(cost([&] { return b.files.rename("a", "c"); }), 1u);
  EXPECT_EQ(cost([&] { return b.files.remove("c"); }), 2u); // the one that it has ended goes first
  EXPECT_EQ(cost([&] { return b.files.mount(); }), 1u);
  const auto left = b.files.writes_left();
  EXPECT_TRUE(left && *left == 0xFFFF'FFFFu - d->counter);
}

TEST(RpmbFiles, ChangesPartsOfFiles) {
  const device_type d(std::size_t{200});
  bench<> b(d);
  ASSERT_TRUE(b.files.format(id, 8));
  bytes model;
  std::mt19937 random(1);
  for (unsigned i = 0; i < 3000; ++i) {
    const auto offset = static_cast<std::uint32_t>(random() % 9000);
    if (random() % 4 == 0) {
      const std::size_t size = random() % 2 == 0 ? offset : offset % 300;
      if (i != 0) {
        ASSERT_TRUE(b.files.resize("f", static_cast<std::uint32_t>(size)));
        model.resize(size);
      }
    } else {
      const bytes data = some(random() % 2 == 0 ? random() % 40 : random() % 1500, i);
      const auto done = b.files.write("f", offset, data);
      ASSERT_TRUE(done) << i << " " << static_cast<int>(done.error());
      overwrite(model, offset, data);
    }
    if (i == 0)
      continue;
    ASSERT_EQ(get(b.files, "f"), model) << i;
    if (i % 50 == 0) {
      const auto before = b.files.free_bytes();
      ASSERT_TRUE(b.files.mount());
      const auto after = b.files.free_bytes();
      ASSERT_TRUE(before && after);
      ASSERT_EQ(*before, *after) << i; // no block was lost, nor is one free that is used
    }
  }
}

TEST(RpmbFiles, ChangesSeveralFilesAtOnce) {
  const device_type d(std::size_t{200});
  bench<> b(d);
  ASSERT_TRUE(b.files.format(id, 8));
  ASSERT_TRUE(b.files.put("a", in(some(10, 1))));
  ASSERT_TRUE(b.files.put("b", in(some(1000, 2))));
  ASSERT_TRUE(b.files.put("c", in(some(20, 3))));
  const contents before = all_of(b.files);
  {
    auto t = b.files.begin();
    ASSERT_TRUE(t);
    ASSERT_TRUE(t->put("a", in(some(3000, 4))));
    ASSERT_TRUE(t->put("new", in(some(5, 5))));
    ASSERT_TRUE(t->remove("b"));
    EXPECT_EQ(error_of(t->put("a", {})), error::already_exists);
    EXPECT_EQ(error_of(t->put("new", {})), error::already_exists);
    EXPECT_EQ(error_of(t->put("b", {})), error::already_exists);
    EXPECT_EQ(error_of(t->remove("none")), error::not_found);
    EXPECT_EQ(error_of(t->files().put("x", {})), error::busy);
    EXPECT_EQ(error_of(t->files().mount()), error::busy);
    EXPECT_FALSE(t->files().begin());
    EXPECT_EQ(all_of(t->files()), before);
  }
  EXPECT_EQ(all_of(b.files), before); // it was dropped
  {
    auto t = b.files.begin();
    ASSERT_TRUE(t);
    ASSERT_TRUE(t->put("a", in(some(3000, 4))));
    ASSERT_TRUE(t->put("new", in(some(5, 5))));
    ASSERT_TRUE(t->remove("b"));
    ASSERT_TRUE(t->commit());
    EXPECT_EQ(error_of(t->commit()), error::invalid_state);
  }
  const contents after{{"a", some(3000, 4)}, {"c", some(20, 3)}, {"new", some(5, 5)}};
  EXPECT_EQ(all_of(b.files), after);
  ASSERT_TRUE(b.files.mount());
  EXPECT_EQ(all_of(b.files), after);
  ASSERT_TRUE(b.files.put("b", in(some(7, 7))));
  EXPECT_EQ(all_of(b.files).size(), 4u);
}

// The records that say so about removed files are used again.
TEST(RpmbFiles, RemovesManyFilesInChangesOfSeveral) {
  const device_type d(std::size_t{200});
  bench<> b(d);
  ASSERT_TRUE(b.files.format(id, 6));
  for (unsigned i = 0; i < 20; ++i) {
    ASSERT_TRUE(b.files.put("a", in(some(600, i))));
    ASSERT_TRUE(b.files.put("b", in(some(20, i))));
    {
      auto t = b.files.begin();
      ASSERT_TRUE(t);
      ASSERT_TRUE(t->remove("a")) << i;
      ASSERT_TRUE(t->remove("b")) << i;
      ASSERT_TRUE(t->commit());
    }
    EXPECT_TRUE(all_of(b.files).empty());
  }
}

TEST(RpmbFiles, TellsThatItIsFull) {
  const device_type d(std::size_t{40});
  bench<> b(d);
  ASSERT_TRUE(b.files.format(id, 4));
  EXPECT_EQ(b.files.total_bytes(), 35u * 256);
  EXPECT_EQ(error_of(b.files.put("a", in(some(36 * 256, 1)))), error::no_space);
  ASSERT_TRUE(b.files.put("a", in(some(20 * 256, 1))));
  EXPECT_EQ(error_of(b.files.put("a", in(some(20 * 256, 2)))), error::no_space); // the old ones stay until it is done
  EXPECT_EQ(get(b.files, "a"), some(20 * 256, 1));
  ASSERT_TRUE(b.files.put("b", {}));
  ASSERT_TRUE(b.files.put("c", {}));
  ASSERT_TRUE(b.files.put("d", {}));
  EXPECT_EQ(error_of(b.files.put("e", {})), error::no_space);
  ASSERT_TRUE(b.files.remove("c"));
  ASSERT_TRUE(b.files.put("e", {}));
  EXPECT_EQ(all_of(b.files).size(), 4u);
}

// A file in more parts than the memory for the list has is written anew as a whole.
TEST(RpmbFiles, JoinsParts) {
  const device_type d(std::size_t{250});
  bench<256, 16, 4, 1> b(d);
  ASSERT_TRUE(b.files.format(id, 8));
  bytes model = some(80 * 256, 1);
  ASSERT_TRUE(b.files.put("f", model));
  for (std::size_t i = 0; i < 40; ++i) {
    const bytes data = some(256, static_cast<unsigned>(i));
    ASSERT_TRUE(b.files.write("f", static_cast<std::uint32_t>(i * 512), data)) << i;
    overwrite(model, i * 512, data);
    ASSERT_EQ(get(b.files, "f"), model) << i;
  }
}

TEST(RpmbFiles, GoesOnWithOneBlockIfMoreFail) {
  const device_type d(std::size_t{200});
  d->at_once = 4;
  bench<> b(d);
  ASSERT_TRUE(b.files.format(id, 8));
  d->fails_with_many = true;
  ASSERT_TRUE(b.files.put("f", in(some(5000, 1))));
  EXPECT_EQ(get(b.files, "f"), some(5000, 1));
}

TEST(RpmbFiles, CanBeReadWhenTheDeviceIsWorn) {
  const device_type d(std::size_t{200});
  bench<> b(d);
  ASSERT_TRUE(b.files.format(id, 8));
  ASSERT_TRUE(b.files.put("f", in(some(5000, 1))));
  d->is_worn = true;
  ASSERT_TRUE(b.files.mount());
  EXPECT_TRUE(b.files.is_read_only());
  EXPECT_EQ(get(b.files, "f"), some(5000, 1));
  EXPECT_EQ(error_of(b.files.remove("f")), error::read_only_filesystem);
}

TEST(RpmbFiles, UsesSeveralRegions) {
  const device_type d0(std::size_t{40}), d1(std::size_t{300}), d2(std::size_t{60});
  const test_cell<fs::rpmb_files_memory<400, 16, 4, 2>> memory;
  const test_cell<watching_cipher> cipher;
  volume_type volume(*d0, {0, 40});
  ASSERT_TRUE(volume.add(*d1, {10, 290}));
  const volume_type two = volume;
  ASSERT_TRUE(volume.add(*d2, {0, 60}));
  store files(volume, *cipher, memory->space());
  ASSERT_TRUE(files.format(id, 8));
  EXPECT_EQ(files.total_bytes(), (31u + 289 + 59) * 256);
  ASSERT_TRUE(files.put("most", in(some(370 * 256, 3))));
  ASSERT_TRUE(files.mount());
  EXPECT_EQ(get(files, "most"), some(370 * 256, 3));
  ASSERT_TRUE(files.remove("most"));
  store less(two, *cipher, memory->space());
  EXPECT_EQ(error_of(less.mount()), error::bad_message);
}

// After the last number the volume block is written once, and then it goes on with others.
TEST(RpmbFiles, TakesNewNumbersForTheCipher) {
  const device_type d(std::size_t{200});
  bench<> b(d);
  ASSERT_TRUE(b.files.format(id, 8));
  d->writes = 0;
  for (unsigned i = 0; i < 630; ++i)
    ASSERT_TRUE(b.files.put("f", in(some(10, i))));
  EXPECT_EQ(d->writes, 639u); // each time 63 numbers, from 1 on
}

/** Changes a record of a volume as only somebody with both keys could. */
struct forger {
  watching_cipher cipher{};
  const device_type &d;
  reloco::array<std::byte, 256> block{};
  std::size_t at;

  forger(const device_type &device RELOCO_LIFETIMEBOUND, std::size_t slot) : d(device), at(slot + 1) {
    EXPECT_TRUE(cipher.begin(id));
    block = d->blocks.at(at);
    crypt();
  }
  void crypt() {
    reloco::array<std::byte, 12> nonce{};
    nonce.as_span().first(4).copy_from(block.as_span().first(4));
    nonce.as_span().subspan(4, 3).copy_from(block.as_span().subspan(4, 3));
    EXPECT_TRUE(cipher.crypt(nonce, block.as_span().subspan(8, 248)));
  }
  void set(std::size_t offset, unsigned value) { block[offset] = static_cast<std::byte>(value); }
  void store() {
    crypt();
    d->blocks.at(at) = block;
  }
};

TEST(RpmbFiles, RefusesWhatMakesNoSense) {
  struct change {
    std::size_t slot, offset;
    unsigned value;
  };
  // "a" has 10 bytes in record 0; "b" has one part of 4 blocks; "c" one part of 2, and is cut into 3 parts later.
  const auto make = [](const device_type &d) {
    bench<> b(d);
    EXPECT_TRUE(b.files.format(id, 8));
    EXPECT_TRUE(b.files.put("a", in(some(10, 1))));
    EXPECT_TRUE(b.files.put("b", in(some(1000, 2))));
    EXPECT_TRUE(b.files.put("c", in(some(512, 3))));
  };
  const std::size_t name = 28, part = 29;
  for (const change &c : {change{1, name, 'a'},   // the name of another one
                          change{1, 24, 0},       // no name
                          change{1, 24, 65},      // a name that is too long
                          change{0, 12, 228},     // more content than there is room for
                          change{0, 25, 1},       // content and parts
                          change{1, 26, 3},       // no such form
                          change{1, 25, 0},       // no parts
                          change{1, 25, 2},       // more than the file has
                          change{1, 25, 30},      // more than there is room for
                          change{1, part, 2},     // in the table of records
                          change{1, part, 197},   // behind the end
                          change{1, part + 1, 1}, // the same
                          change{1, part + 2, 1}, // in a region that there is not
                          change{2, part, 12},    // blocks of the other file
                          change{1, part + 6, 2}, // a part that is too short
                          change{2, part + 6, 2}, // and one that is too long
                          change{1, 8, 0},        // no number
                          change{0, 7, 3},        // no such kind
                          change{0, 2, 1}}) {     // from the future
    const device_type d(std::size_t{200});
    make(d);
    forger f(d, c.slot);
    f.set(c.offset, c.value);
    f.store();
    bench<> b(d);
    d->writes = 0;
    EXPECT_EQ(error_of(b.files.mount()), error::bad_message) << c.slot << " " << c.offset << " " << c.value;
    EXPECT_EQ(d->writes, 1u); // nothing but the volume block
  }
  // And without a change, all of it is there.
  const device_type d(std::size_t{200});
  make(d);
  forger f(d, 1);
  EXPECT_EQ(f.block[part], std::byte{9});
  f.store();
  bench<> b(d);
  ASSERT_TRUE(b.files.mount());
  EXPECT_EQ(all_of(b.files).size(), 3u);
}

// What is in a block behind the end of a file does not come into it.
TEST(RpmbFiles, GrowsWithZerosOnly) {
  const device_type d(std::size_t{200});
  {
    bench<> b(d);
    ASSERT_TRUE(b.files.format(id, 8));
    ASSERT_TRUE(b.files.put("f", in(some(1000, 1))));
  }
  forger f(d, 0);
  f.set(12, 800 & 0xFF); // shorter, with the old bytes still behind its end
  f.set(13, 800 >> 8);
  f.store();
  bench<> b(d);
  ASSERT_TRUE(b.files.mount());
  bytes expected = some(1000, 1);
  expected.resize(800);
  EXPECT_EQ(get(b.files, "f"), expected);
  expected.resize(2000);
  ASSERT_TRUE(b.files.resize("f", 2000));
  EXPECT_EQ(get(b.files, "f"), expected);
}

// A list of parts in a block of its own, with one part too many, or of another file.
TEST(RpmbFiles, RefusesAWrongListOfParts) {
  for (const unsigned change : {0u, 1u, 2u}) {
    const device_type d(std::size_t{200});
    {
      bench<> b(d);
      ASSERT_TRUE(b.files.format(id, 8));
      ASSERT_TRUE(b.files.put("f", in(some(60 * 256, 1))));
      for (std::uint32_t i = 0; i < 12; ++i)
        ASSERT_TRUE(b.files.write("f", i * 512, in(some(256, i))));
    }
    forger f(d, 0);
    EXPECT_EQ(f.block[26], std::byte{2});
    const std::size_t count = 28 + 1 + 6;
    EXPECT_EQ(f.block[count], std::byte{1}); // two blocks
    if (change == 1)
      f.set(count, 2); // one that nothing needs
    if (change == 2)
      f.set(8, 9); // the list says that it is of another file
    f.store();
    bench<> b(d);
    const auto mounted = b.files.mount();
    EXPECT_EQ(mounted.has_value(), change == 0) << change;
    EXPECT_TRUE(mounted || mounted.error() == error::bad_message) << change;
  }
}

TEST(RpmbFiles, AreAFilesystem) {
  const device_type d(std::size_t{200});
  bench<> b(d);
  ASSERT_TRUE(b.files.format(id, 8));
  fs::rpmb_filesystem<store, 3> backend(b.files);
  const fs::filesystem_ref ref(backend);
  using fs::open_flags;
  ASSERT_TRUE(ref.try_write_file("/a", in(some(1000, 1))));
  bytes got(1000);
  const auto n = ref.try_read_file("a", got);
  ASSERT_TRUE(n && *n == 1000);
  EXPECT_EQ(got, some(1000, 1));
  EXPECT_EQ(error_of(ref.try_read_file("/b", got)), error::not_found);
  EXPECT_EQ(error_of(ref.try_read_file("/dir/b", got)), error::not_found);
  EXPECT_EQ(error_of(ref.try_open("/")), error::is_a_directory);
  EXPECT_EQ(error_of(ref.try_open_dir("/a")), error::not_a_directory);
  const auto root = ref.try_stat("/");
  EXPECT_TRUE(root && root->is_directory());
  {
    auto log = ref.try_open("log", open_flags::write | open_flags::create | open_flags::append);
    ASSERT_TRUE(log);
    for (unsigned i = 0; i < 5; ++i)
      ASSERT_TRUE(log->try_write(0, in(some(100, 1))));
    ASSERT_TRUE(ref.try_rename("log", "/old"));
    const auto size = log->try_stat();
    EXPECT_TRUE(size && size->size == 500 && size->is_regular());
    EXPECT_EQ(error_of(ref.try_remove("/old")), error::busy);
    EXPECT_EQ(error_of(ref.try_rename("/a", "/old")), error::busy);
    ASSERT_TRUE(log->try_truncate(50));
    EXPECT_EQ(error_of(ref.try_open("a", open_flags::write | open_flags::create | open_flags::exclusive)),
              error::already_exists);
    const auto second = ref.try_open("a"), third = ref.try_open("a");
    EXPECT_TRUE(second && third);
    EXPECT_EQ(error_of(ref.try_open("a")), error::too_many_open_files);
  }
  std::map<std::string, std::uint64_t> seen;
  {
    auto dir = ref.try_open_dir("/");
    ASSERT_TRUE(dir);
    auto entries = dir->entries();
    for (const auto &e : entries) {
      ASSERT_TRUE(e);
      std::string name;
      for (const char c : e->name_view())
        name += c;
      seen[name] = e->size;
    }
  }
  EXPECT_EQ(seen, (std::map<std::string, std::uint64_t>{{"a", 1000}, {"old", 50}}));
  const auto space = ref.try_statfs();
  EXPECT_TRUE(space && space->block_size == 256 && space->total_blocks == 191 && space->free_blocks == 187);
  ASSERT_TRUE(ref.try_remove("/old"));
  EXPECT_FALSE(ref.try_stat("/old"));
}

/** One random change, to the files and to the model. False if there is no room. */
struct changer {
  std::mt19937 random;
  unsigned seed = 0;

  explicit changer(unsigned s) : random(s) {}

  std::string name() { return std::string(1 + random() % 2 * 40, static_cast<char>('a' + random() % 5)); }
  bytes data() {
    const unsigned sort = random() % 4;
    return some(sort == 0 ? random() % 3000 : sort == 1 ? random() % 600 : random() % 220, ++seed);
  }
  static reloco::string_view view(const std::string &s RELOCO_LIFETIMEBOUND) { return {s.data(), s.size()}; }

  template <typename Files> reloco::result<void> change(Files &f, contents &m) {
    const std::string n = name();
    const bool there = m.count(n) != 0;
    switch (random() % 7) {
    case 0:
    case 1: {
      const bytes d = data();
      m[n] = d;
      return f.put(view(n), d);
    }
    case 2: {
      const bytes d = data();
      const std::size_t offset = random() % 1000;
      overwrite(m[n], offset, d);
      return f.write(view(n), static_cast<std::uint32_t>(offset), d);
    }
    case 3:
      if (!there)
        return {};
      m.erase(n);
      return f.remove(view(n));
    case 4: {
      const std::string to = name();
      if (!there)
        return {};
      const bytes d = m.at(n);
      m.erase(n);
      m[to] = d;
      return f.rename(view(n), view(to));
    }
    case 5: {
      if (!there)
        return {};
      const std::size_t size = random() % 1500;
      m.at(n).resize(size);
      return f.resize(view(n), static_cast<std::uint32_t>(size));
    }
    default: {
      auto t = f.begin();
      if (!t)
        return reloco::unexpected(t.error());
      std::set<std::string> used;
      for (unsigned i = random() % 4; i != 0; --i) {
        const std::string k = name();
        if (!used.insert(k).second)
          continue;
        if (random() % 3 == 0) {
          if (m.erase(k) != 0)
            RELOCO_RETURN_IF_ERROR(t->remove(view(k)));
        } else {
          const bytes d = data();
          m[k] = d;
          RELOCO_RETURN_IF_ERROR(t->put(view(k), d));
        }
      }
      return t->commit();
    }
    }
  }
};

// The power goes before, or just after, any write. Afterwards each change is there completely, or not at all.
TEST(RpmbFiles, SurvivesALossOfPowerAtAnyTime) {
  unsigned cuts = 0;
  for (unsigned run = 0; run < 60; ++run) {
    std::map<std::pair<std::uint64_t, std::size_t>, bytes> seen;
    const device_type d(std::size_t{140});
    d->at_once = run % 2 == 0 ? 1 : 4;
    changer c(run);
    contents model;
    {
      bench<> b(d);
      ASSERT_TRUE(b.files.format(id, 10));
    }
    for (unsigned boot = 0; boot < 40; ++boot) {
      bench<> b(d);
      b.cipher->seen = reloco::optional<std::map<std::pair<std::uint64_t, std::size_t>, bytes> &>(seen);
      d->is_off = false;
      d->does_last = c.random() % 2 == 0;
      d->left = static_cast<unsigned>(1 + c.random() % 25);
      contents before = model;
      bool is_off = !b.files.mount();
      while (!is_off) {
        before = model;
        const auto r = c.change(b.files, model);
        if (!r && r.error() == error::no_space) {
          model = before;
          continue;
        }
        ASSERT_TRUE(r || d->is_off) << "run " << run << " boot " << boot << " error " << static_cast<int>(r.error());
        is_off = !r;
        if (c.random() % 8 == 0 && !d->is_off) {
          ASSERT_EQ(all_of(b.files), model) << "run " << run << " boot " << boot;
        }
      }
      ++cuts;
      // Either the same object goes on, or another one.
      d->is_off = false;
      d->left = 0;
      contents found;
      if (c.random() % 2 == 0 && b.files.mount()) {
        found = all_of(b.files);
      } else {
        bench<> again(d);
        again.cipher->seen = reloco::optional<std::map<std::pair<std::uint64_t, std::size_t>, bytes> &>(seen);
        ASSERT_TRUE(again.files.mount()) << "run " << run << " boot " << boot;
        found = all_of(again.files);
      }
      ASSERT_TRUE(found == model || found == before) << "run " << run << " boot " << boot;
      model = found;
    }
  }
  EXPECT_EQ(cuts, 2400u);
}

// Over the real protocol, with somebody on the bus who keeps writes back and lets them through later, drops and changes
// answers, and repeats old ones. What is reported as done is there, what failed is there or not, and nothing else ever
// is.
TEST(RpmbFiles, IsNotDeceivedByAnAttacker) {
  using rpmb_type = structo::hw::rpmb<rpmb_test::rpmb_device, rpmb_test::test_env>;
  unsigned failed = 0, delivered = 0, late = 0;
  for (unsigned run = 0; run < 12; ++run) {
    const test_cell<rpmb_test::rpmb_device> device;
    device->key = rpmb_test::test_key(1);
    device->has_key = true;
    device->blocks.resize(100);
    device->at_once = run % 2 == 0 ? 1 : 4;
    const rpmb_test::test_env env(1);
    const bytes secret = some(32, 5);
    fs::rpmb_files_memory<128, 12, 4, 2> memory;
    changer c(run);
    contents model, last; // `last`: with the change that the last run could not finish
    for (unsigned boot = 0; boot < 6; ++boot) {
      rpmb_type rpmb(*device, env);
      fs::rpmb_aead_cipher<reloco::chacha20_poly1305> cipher(secret);
      fs::rpmb_files files(fs::rpmb_volume<rpmb_type>(rpmb, {0, 100}), cipher, memory.space());
      // What the last run left comes through while this one mounts.
      device->deliver = !device->held.empty() && c.random() % 2 == 0;
      ASSERT_TRUE(boot == 0 ? files.format(id, 8) : files.mount()) << run << " " << boot;
      const contents mounted = all_of(files);
      ASSERT_TRUE(mounted == model || mounted == last) << run << " " << boot;
      late += mounted != model ? 1 : 0;
      model = mounted;
      for (unsigned i = 0; i < 30; ++i) {
        const contents before = model;
        switch (c.random() % 8) {
        case 0:
          device->hold = static_cast<unsigned>(1 + c.random() % 5);
          break;
        case 1:
          device->deliver = !device->held.empty();
          delivered += device->deliver ? 1 : 0;
          break;
        case 2:
          device->flip = static_cast<std::size_t>(196 + c.random() % 316);
          break;
        case 3:
          device->keep = true;
          break;
        case 4:
          device->replay = !device->kept.empty();
          break;
        case 5:
          if (!device->held.empty())
            device->do_write(std::vector<rpmb_test::frame>(device->held));
          break;
        default:
          break;
        }
        const auto done = c.change(files, model);
        device->hold = 0;
        device->flip = 0;
        device->replay = false;
        const contents found = all_of(files);
        if (done) {
          ASSERT_EQ(found, model) << run << " " << boot << " " << i;
        } else {
          ++failed;
          ASSERT_TRUE(found == model || found == before) << run << " " << boot << " " << i;
        }
        model = found;
      }
      // The last thing before it starts again is a write that is kept.
      device->hold = 99;
      const contents before = model;
      if (c.change(files, model)) {
        EXPECT_EQ(before, model); // nothing to do
      }
      last = model;
      model = before;
      device->hold = 0;
    }
  }
  EXPECT_GT(failed, 100u);
  EXPECT_GT(delivered, 100u);
  EXPECT_GT(late, 0u);
}

} // namespace
