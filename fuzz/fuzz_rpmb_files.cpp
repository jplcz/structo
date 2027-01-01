// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// The files of an RPMB (fs/rpmb_files.hpp) in a volume whose blocks are changed, and then a series of changes.
//
// Nobody without the keys can change a block, so this is about mistakes, not attacks: what a volume has that makes no
// sense is refused, and one that is accepted must behave. There is no cipher, so that the fuzzer sees the numbers.
//
// Input: how many blocks go at once (1 byte), how many changes of blocks (1), then those (block, offset, what to
// exclusive-or: 3), then changes of files. After each of them the volume is mounted again from the blocks alone, and
// must have what a simple model has, and as many free blocks as before.

#include "fuzz_common.hpp"

#include <structo/fs/rpmb_files.hpp>

#include <algorithm>
#include <map>
#include <string>
#include <vector>

namespace {

using structo_fuzz::check;
using bytes = std::vector<std::byte>;
using contents = std::map<std::string, bytes>;

constexpr std::size_t size_of_device = 64;

/** The blocks; they never fail. */
struct device {
  std::vector<reloco::array<std::byte, 256>> blocks = std::vector<reloco::array<std::byte, 256>>(size_of_device);
  std::uint32_t counter = 0;
  std::size_t at_once = 1;

  [[nodiscard]] std::size_t most_written() const noexcept { return at_once; }
  reloco::result<std::uint32_t> write_counter() const noexcept { return counter; }
  reloco::result<void> read(std::uint16_t first, reloco::span<std::byte> out, reloco::span<std::byte> /*f*/) noexcept {
    for (std::size_t i = 0; i < out.size() / 256; ++i)
      out.subspan(i * 256, 256).copy_from(blocks.at(first + i));
    return {};
  }
  reloco::result<void> write(std::uint16_t first, reloco::span<const std::byte> data,
                             reloco::span<std::byte> /*f*/) noexcept {
    ++counter;
    for (std::size_t i = 0; i < data.size() / 256; ++i)
      blocks.at(first + i).as_span().copy_from(data.subspan(i * 256, 256));
    return {};
  }
};
struct no_cipher {
  reloco::result<void> begin(reloco::span<const std::byte> /*id*/) noexcept { return {}; }
  reloco::result<void> crypt(const reloco::array<std::byte, 12> & /*n*/, reloco::span<std::byte> /*d*/) noexcept {
    return {};
  }
};
using store = structo::fs::rpmb_files<device, no_cipher, 40>;
using memory = structo::fs::rpmb_files_memory<64, 8, 4, 2>;

reloco::string_view view(const std::string &s RELOCO_LIFETIMEBOUND) { return {s.data(), s.size()}; }

contents all_of(store &files) {
  contents out;
  std::size_t cursor = 0;
  structo::fs::rpmb_file_info info;
  for (;;) {
    const auto more = files.next(cursor, info);
    check(more.has_value(), "the files can be listed");
    if (!*more)
      return out;
    std::string name;
    for (const char c : info.name_view())
      name += c;
    check(out.count(name) == 0, "no name comes twice");
    bytes data(info.size);
    const auto got = files.get(view(name), data);
    check(got && *got == data.size(), "what is listed can be read");
    out[name] = data;
  }
}

bytes some(structo_fuzz::input &in) {
  const std::size_t size = in.byte() * (in.byte() % 2 == 0 ? std::size_t{1} : std::size_t{13});
  bytes out(size);
  const unsigned seed = in.byte();
  for (std::size_t i = 0; i < size; ++i)
    out.at(i) = static_cast<std::byte>((seed + i) & 0xFF);
  return out;
}
std::string name(structo_fuzz::input &in) {
  const unsigned b = in.byte();
  return std::string(b % 8 == 7 ? 60 : 1, static_cast<char>('a' + b / 8 % 4));
}

/** One change of the files, and of the model if it is done. */
bool change(structo_fuzz::input &in, store &files, contents &model) {
  const unsigned what = in.byte() % 6;
  const std::string n = name(in);
  const bool there = model.count(n) != 0;
  contents next = model;
  bool done = false;
  switch (what) {
  case 0: {
    const bytes d = some(in);
    next[n] = d;
    done = files.put(view(n), d).has_value();
    break;
  }
  case 1: {
    const std::size_t offset = in.number(2) % 5000;
    const bytes d = some(in);
    bytes &to = next[n];
    if (!d.empty()) {
      to.resize(std::max(to.size(), offset + d.size()));
      reloco::span<std::byte>(to).subspan(offset, d.size()).copy_from(d);
    }
    done = files.write(view(n), static_cast<std::uint32_t>(offset), d).has_value();
    break;
  }
  case 2:
    next.erase(n);
    done = files.remove(view(n)).has_value();
    check(done == there, "a file that is there can be removed");
    break;
  case 3: {
    const std::size_t size = in.number(2) % 5000;
    if (there)
      next.at(n).resize(size);
    done = files.resize(view(n), static_cast<std::uint32_t>(size)).has_value();
    break;
  }
  case 4: {
    const std::string to = name(in);
    if (there && to != n) {
      next[to] = model.at(n);
      next.erase(n);
    }
    done = files.rename(view(n), view(to)).has_value();
    break;
  }
  default: {
    auto t = files.begin();
    check(t.has_value(), "a change of several files can begin");
    bool good = true;
    for (unsigned i = in.byte() % 4; good && i != 0; --i) {
      const std::string k = name(in);
      if (in.byte() % 3 == 0) {
        good = t->remove(view(k)).has_value();
        next.erase(k);
      } else {
        const bytes d = some(in);
        good = t->put(view(k), d).has_value();
        next[k] = d;
      }
    }
    done = good && in.byte() % 4 != 0 && t->commit();
    break;
  }
  }
  if (done)
    model = next;
  return done;
}

/** A volume with files of each form, and one that is gone. */
device make_volume() {
  device d;
  memory m;
  no_cipher cipher;
  store files(structo::fs::rpmb_volume<device>(d, {0, size_of_device}), cipher, m.space());
  const bytes id(16), small(50), large(2000);
  check(files.format(id, 8).has_value(), "it can be formatted");
  check(files.put("a", small).has_value() && files.put("b", large).has_value() && files.put("c", large).has_value(),
        "there is room for some files");
  for (std::uint32_t i = 0; i < 7; ++i)
    check(files.write("c", i * 512, reloco::span<const std::byte>(large).first(256)).has_value(), "and for changes");
  check(files.put(std::string(60, 'd').c_str(), large).has_value() &&
            files.write(std::string(60, 'd').c_str(), 0, reloco::span<const std::byte>(large).first(1)).has_value(),
        "and for a long name");
  check(files.rename("a", "b").has_value(), "one can take the place of another");
  return d;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size) {
  static const device start = make_volume();
  RELOCO_UNSAFE("the fuzzer passes size readable bytes at data") {
    structo_fuzz::input in(reloco::span<const std::uint8_t>(data, size).as_bytes());
    device d = start;
    d.at_once = 1 + in.byte() % 4;
    for (unsigned n = in.byte() % 16; n != 0; --n) {
      const std::size_t block = in.byte() % size_of_device, offset = in.byte();
      d.blocks.at(block)[offset] ^= static_cast<std::byte>(in.byte());
    }
    memory m, m2;
    no_cipher cipher;
    store files(structo::fs::rpmb_volume<device>(d, {0, size_of_device}), cipher, m.space());
    if (!files.mount())
      return 0;
    contents model = all_of(files);
    for (unsigned i = 0; i < 12 && !in.empty(); ++i) {
      (void)change(in, files, model);
      check(all_of(files) == model, "the files are what the model has");
      const auto left = files.free_bytes();
      device copy = d;
      store again(structo::fs::rpmb_volume<device>(copy, {0, size_of_device}), cipher, m2.space());
      check(again.mount().has_value(), "the volume can be mounted again");
      check(all_of(again) == model, "and has the same files");
      const auto same = again.free_bytes();
      check(left && same && *left == *same, "and no block is lost");
    }
  }
  return 0;
}
