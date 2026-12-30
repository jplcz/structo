// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include "fixtures/elf_loader_fixtures.hpp"

#include <gtest/gtest.h>
#include <reloco/lifetime.hpp>
#include <structo/boot/elf_loader.hpp>

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

namespace {

namespace elf = structo::boot::elf;
using structo::boot::elf::test::elf_fixture;
using structo::boot::elf::test::elf_fixture_table_entries;

std::vector<std::byte> bytes_of(const elf_fixture &f) {
  std::vector<std::byte> out;
  for (const std::byte b : f.bytes)
    out.push_back(b);
  return out;
}

reloco::span<const std::byte> view(const std::vector<std::byte> &v RELOCO_LIFETIMEBOUND) {
  return {v.data(), v.size()};
}
reloco::span<std::byte> view(std::vector<std::byte> &v RELOCO_LIFETIMEBOUND) { return {v.data(), v.size()}; }

std::uint64_t read_word(const std::vector<std::byte> &mem, std::size_t offset, bool is64, bool big_endian) {
  const std::size_t n = is64 ? 8 : 4;
  std::uint64_t v = 0;
  for (std::size_t i = 0; i < n; ++i) {
    const auto byte = std::to_integer<std::uint64_t>(mem.at(offset + i));
    v |= big_endian ? byte << (8 * (n - 1 - i)) : byte << (8 * i);
  }
  return v;
}

void put_le(std::vector<std::byte> &v, std::size_t offset, std::uint64_t value, std::size_t bytes) {
  for (std::size_t i = 0; i < bytes; ++i) {
    v.at(offset + i) = static_cast<std::byte>((value >> (8 * i)) & 0xFF);
  }
}

std::uint16_t expected_machine(reloco::string_view name) {
  if (name.starts_with("x86_64")) {
    return elf::em_x86_64;
  }
  if (name.starts_with("aarch64")) {
    return elf::em_aarch64;
  }
  if (name.starts_with("riscv64")) {
    return elf::em_riscv;
  }
  if (name.starts_with("i386")) {
    return elf::em_386;
  }
  return elf::em_arm;
}

class ElfFixtureTest : public ::testing::TestWithParam<elf_fixture> {};

TEST_P(ElfFixtureTest, ParsesRealToolchainOutput) {
  const elf_fixture &f = GetParam();
  const auto file = bytes_of(f);
  elf::load_policy policy;
  policy.machine = expected_machine(f.name);
  auto image = elf::elf_image::try_parse(view(file), policy);
  ASSERT_TRUE(image.has_value()) << f.name.to_std();
  EXPECT_TRUE(image->position_independent());
  EXPECT_EQ(image->machine(), policy.machine);
  EXPECT_EQ(image->entry() & ~std::uint64_t{1}, f.entry);
  EXPECT_FALSE(image->has_interpreter());
  EXPECT_GT(image->memory_size(), 0U);
}

TEST_P(ElfFixtureTest, LoadsContiguouslyAndRelocates) {
  const elf_fixture &f = GetParam();
  const auto file = bytes_of(f);
  auto image = elf::elf_image::try_parse(view(file));
  ASSERT_TRUE(image.has_value());
  std::vector<std::byte> memory(static_cast<std::size_t>(image->memory_size()), std::byte{0xCC});
  auto entry_offset = image->try_load_contiguous(view(memory));
  ASSERT_TRUE(entry_offset.has_value());
  EXPECT_EQ(*entry_offset, image->entry() - image->lowest_address());

  const std::uint64_t run = 0x40000000;
  auto stats = image->try_relocate(view(memory), run);
  ASSERT_TRUE(stats.has_value()) << f.name.to_std();
  EXPECT_EQ(stats->applied, elf_fixture_table_entries + 1); // the table plus `cursor`
  const std::size_t word = image->is_64bit() ? 8 : 4;
  const std::size_t table = static_cast<std::size_t>(f.table - image->lowest_address());
  for (std::size_t i = 0; i < elf_fixture_table_entries; ++i) {
    EXPECT_EQ(read_word(memory, table + i * word, image->is_64bit(), image->big_endian()),
              run + (f.expected[i] - image->lowest_address()))
        << f.name.to_std() << " entry " << i;
  }
}

TEST_P(ElfFixtureTest, CallbackLoadPlacesSegmentsAndZeroFills) {
  const elf_fixture &f = GetParam();
  const auto file = bytes_of(f);
  auto image = elf::elf_image::try_parse(view(file));
  ASSERT_TRUE(image.has_value());
  struct placed {
    std::uint64_t address;
    std::uint32_t flags;
    std::vector<std::byte> bytes;
  };
  std::vector<placed> segments;
  segments.reserve(8);
  const std::uint64_t bias = 0x100000;
  auto entry = image->try_load(
      [&segments](std::uint64_t address, std::uint64_t size,
                  std::uint32_t flags) noexcept -> reloco::result<reloco::span<std::byte>> {
        segments.push_back(
            placed{address, flags, std::vector<std::byte>(static_cast<std::size_t>(size), std::byte{0xCC})});
        return view(segments.at(segments.size() - 1).bytes);
      },
      elf::load_address::virtual_address, bias);
  ASSERT_TRUE(entry.has_value());
  EXPECT_EQ(*entry, image->entry() + bias);
  std::size_t loads = 0;
  for (std::size_t i = 0; i < image->segment_count(); ++i) {
    auto seg = image->program_header(i);
    ASSERT_TRUE(seg.has_value());
    if (seg->type != elf::pt_load || seg->mem_size == 0) {
      continue;
    }
    ASSERT_LT(loads, segments.size());
    const placed &p = segments.at(loads++);
    EXPECT_EQ(p.address, seg->vaddr + bias);
    EXPECT_EQ(p.flags, seg->flags);
    auto src = image->segment_bytes(*seg);
    ASSERT_TRUE(src.has_value());
    for (std::size_t b = 0; b < p.bytes.size(); ++b) {
      EXPECT_EQ(p.bytes.at(b), b < src->size() ? (*src)[b] : std::byte{0}) << f.name.to_std() << " byte " << b;
    }
  }
  EXPECT_EQ(loads, segments.size());
}

std::string fixture_name(const ::testing::TestParamInfo<elf_fixture> &info) {
  return std::string(info.param.name.to_std());
}

INSTANTIATE_TEST_SUITE_P(RealBinaries, ElfFixtureTest, ::testing::ValuesIn(structo::boot::elf::test::elf_fixtures),
                         fixture_name);

// Malformed and policy-violating variants of the x86-64 fixture (ELF64 little-endian).
class ElfValidationTest : public ::testing::Test {
protected:
  void SetUp() override {
    file = bytes_of(structo::boot::elf::test::elf_fixtures[0]);
    auto image = elf::elf_image::try_parse(view(file));
    ASSERT_TRUE(image.has_value());
    for (std::size_t i = 0; i < image->segment_count(); ++i) {
      auto seg = image->program_header(i);
      ASSERT_TRUE(seg.has_value());
      if (seg->type == elf::pt_load && seg->executable()) {
        text = i;
      }
      if (seg->type == elf::pt_load && seg->writable()) {
        data = i;
      }
    }
  }

  static constexpr std::size_t phoff = 64;
  static std::size_t ph(std::size_t index, std::size_t field) { return phoff + index * 56 + field; }

  reloco::error parse_error(const elf::load_policy &policy = {}) const {
    auto image = elf::elf_image::try_parse(view(file), policy);
    return image ? reloco::error{} : image.error();
  }
  bool parses(const elf::load_policy &policy = {}) const {
    return elf::elf_image::try_parse(view(file), policy).has_value();
  }

  std::vector<std::byte> file;
  std::size_t text = 0;
  std::size_t data = 0;
};

TEST_F(ElfValidationTest, RejectsNonElfAndTruncatedFiles) {
  file.at(1) = std::byte{'X'};
  EXPECT_EQ(parse_error(), reloco::error::invalid_argument);
  file = bytes_of(structo::boot::elf::test::elf_fixtures[0]);
  file.resize(40);
  EXPECT_EQ(parse_error(), reloco::error::out_of_bounds);
}

TEST_F(ElfValidationTest, RejectsBadHeaderFields) {
  put_le(file, 16, 1, 2); // ET_REL
  EXPECT_EQ(parse_error(), reloco::error::unsupported_operation);
  file = bytes_of(structo::boot::elf::test::elf_fixtures[0]);
  put_le(file, 54, 64, 2); // e_phentsize
  EXPECT_EQ(parse_error(), reloco::error::invalid_argument);
  file = bytes_of(structo::boot::elf::test::elf_fixtures[0]);
  put_le(file, 32, file.size() - 10, 8); // e_phoff near the end
  EXPECT_EQ(parse_error(), reloco::error::out_of_bounds);
}

TEST_F(ElfValidationTest, MachinePolicy) {
  elf::load_policy policy;
  policy.machine = elf::em_aarch64;
  EXPECT_EQ(parse_error(policy), reloco::error::unsupported_operation);
}

TEST_F(ElfValidationTest, RejectsSegmentsOutsideTheFileOrLargerThanMemory) {
  put_le(file, ph(text, 32), file.size(), 8); // p_filesz past the end
  put_le(file, ph(text, 40), file.size(), 8);
  EXPECT_EQ(parse_error(), reloco::error::out_of_bounds);
  file = bytes_of(structo::boot::elf::test::elf_fixtures[0]);
  put_le(file, ph(text, 40), 1, 8); // p_memsz < p_filesz
  EXPECT_EQ(parse_error(), reloco::error::out_of_bounds);
  file = bytes_of(structo::boot::elf::test::elf_fixtures[0]);
  put_le(file, ph(text, 8), file.size(), 8); // p_offset at the end, with the sizes as they were
  EXPECT_EQ(parse_error(), reloco::error::out_of_bounds);
  put_le(file, ph(text, 8), 0U - std::uint64_t{0x10}, 8); // p_offset + p_filesz wraps around
  EXPECT_EQ(parse_error(), reloco::error::out_of_bounds);
}

TEST_F(ElfValidationTest, RejectsMisalignedAndOverlappingSegments) {
  put_le(file, ph(data, 48), 3, 8); // alignment not a power of two
  EXPECT_EQ(parse_error(), reloco::error::invalid_argument);
  file = bytes_of(structo::boot::elf::test::elf_fixtures[0]);
  std::uint64_t vaddr = 0;
  for (std::size_t i = 0; i < 8; ++i) {
    vaddr |= std::to_integer<std::uint64_t>(file.at(ph(data, 16) + i)) << (8 * i);
  }
  put_le(file, ph(data, 16), vaddr + 8, 8); // vaddr no longer congruent to the offset
  EXPECT_EQ(parse_error(), reloco::error::invalid_argument);
  file = bytes_of(structo::boot::elf::test::elf_fixtures[0]);
  put_le(file, ph(data, 16), 0, 8); // data segment now starts below the text: descending, overlapping
  put_le(file, ph(data, 8), 0, 8);
  EXPECT_EQ(parse_error(), reloco::error::invalid_argument);
}

TEST_F(ElfValidationTest, WritableExecutableSegmentsNeedPolicy) {
  put_le(file, ph(text, 4), elf::pf_r | elf::pf_w | elf::pf_x, 4);
  EXPECT_EQ(parse_error(), reloco::error::invalid_argument);
  elf::load_policy policy;
  policy.allow_writable_executable = true;
  EXPECT_TRUE(parses(policy));
}

TEST_F(ElfValidationTest, EntryMustBeInExecutableSegment) {
  put_le(file, 24, 0, 8); // e_entry in the read-only headers segment
  EXPECT_EQ(parse_error(), reloco::error::invalid_argument);
  elf::load_policy policy;
  policy.allow_entry_outside_text = true;
  EXPECT_TRUE(parses(policy));
}

TEST_F(ElfValidationTest, InterpreterNeedsPolicy) {
  // Turn the PT_DYNAMIC header into PT_INTERP.
  auto image = elf::elf_image::try_parse(view(file));
  ASSERT_TRUE(image.has_value());
  std::size_t dynamic = 0;
  for (std::size_t i = 0; i < image->segment_count(); ++i) {
    if (image->program_header(i).value().type == elf::pt_dynamic) {
      dynamic = i;
    }
  }
  put_le(file, ph(dynamic, 0), elf::pt_interp, 4);
  EXPECT_EQ(parse_error(), reloco::error::unsupported_operation);
  elf::load_policy policy;
  policy.allow_interpreter = true;
  auto with_interp = elf::elf_image::try_parse(view(file), policy);
  ASSERT_TRUE(with_interp.has_value());
  EXPECT_TRUE(with_interp->has_interpreter());
}

TEST_F(ElfValidationTest, MemoryLimit) {
  elf::load_policy policy;
  policy.max_memory_size = 64;
  EXPECT_EQ(parse_error(policy), reloco::error::capacity_exceeded);
}

TEST_F(ElfValidationTest, ContiguousLoadNeedsRoom) {
  auto image = elf::elf_image::try_parse(view(file));
  ASSERT_TRUE(image.has_value());
  std::vector<std::byte> small(static_cast<std::size_t>(image->memory_size() - 1));
  auto loaded = image->try_load_contiguous(view(small));
  ASSERT_FALSE(loaded.has_value());
  EXPECT_EQ(loaded.error(), reloco::error::out_of_bounds);
}

TEST_F(ElfValidationTest, SymbolicRelocationsAreRefused) {
  auto image = elf::elf_image::try_parse(view(file));
  ASSERT_TRUE(image.has_value());
  std::vector<std::byte> memory(static_cast<std::size_t>(image->memory_size()));
  ASSERT_TRUE(image->try_load_contiguous(view(memory)).has_value());
  // Find DT_RELA in the loaded dynamic section and change its first entry to R_X86_64_64 (symbolic).
  std::uint64_t dyn_vaddr = 0;
  std::uint64_t dyn_size = 0;
  for (std::size_t i = 0; i < image->segment_count(); ++i) {
    auto seg = image->program_header(i);
    if (seg->type == elf::pt_dynamic) {
      dyn_vaddr = seg->vaddr;
      dyn_size = seg->mem_size;
    }
  }
  const std::size_t dyn = static_cast<std::size_t>(dyn_vaddr - image->lowest_address());
  std::uint64_t rela = 0;
  for (std::size_t at = 0; at + 16 <= dyn_size; at += 16) {
    if (read_word(memory, dyn + at, true, false) == 7) {
      rela = read_word(memory, dyn + at + 8, true, false);
    }
  }
  ASSERT_NE(rela, 0U);
  put_le(memory, static_cast<std::size_t>(rela - image->lowest_address()) + 8, 1, 8);
  auto stats = image->try_relocate(view(memory), 0x40000000);
  ASSERT_FALSE(stats.has_value());
  EXPECT_EQ(stats.error(), reloco::error::unsupported_operation);
}

// All of these sizes are as far as a number goes, and mean neither "the rest" nor a loop without an end.
TEST_F(ElfValidationTest, HugeSizesInTablesAreRefused) {
  std::size_t dynamic = 0;
  {
    auto image = elf::elf_image::try_parse(view(file));
    ASSERT_TRUE(image.has_value());
    for (std::size_t i = 0; i < image->segment_count(); ++i) {
      const auto seg = image->program_header(i);
      if (seg.has_value() && seg->type == elf::pt_dynamic) {
        dynamic = i;
      }
    }
  }
  for (const std::uint64_t size : {~std::uint64_t{0}, ~std::uint64_t{0} - 14}) {
    put_le(file, ph(dynamic, 32), size, 8); // p_filesz
    put_le(file, ph(dynamic, 40), size, 8); // p_memsz
    auto image = elf::elf_image::try_parse(view(file));
    if (!image) {
      continue; // refused even earlier
    }
    const auto seg = image->program_header(dynamic);
    ASSERT_TRUE(seg.has_value());
    EXPECT_EQ(image->segment_bytes(*seg).error(), reloco::error::out_of_bounds);
    std::vector<std::byte> memory(static_cast<std::size_t>(image->memory_size()));
    ASSERT_TRUE(image->try_load_contiguous(view(memory)).has_value());
    EXPECT_EQ(image->try_relocate(view(memory), 0x40000000).error(), reloco::error::out_of_bounds);
  }
}

// The test binary itself, as an example of ordinary toolchain output (it has an interpreter).
TEST_F(ElfValidationTest, ParsesThisTestExecutable) {
  std::ifstream in("/proc/self/exe", std::ios::binary | std::ios::ate);
  if (!in) {
    GTEST_SKIP() << "no /proc/self/exe";
  }
  std::vector<std::byte> self(static_cast<std::size_t>(in.tellg()));
  in.seekg(0);
  RELOCO_UNSAFE("bytes are read as the characters of a stream") {
    in.read(reinterpret_cast<char *>(self.data()), static_cast<std::streamsize>(self.size()));
  }
  ASSERT_TRUE(in.good());
  elf::load_policy policy;
  policy.allow_interpreter = true;
  auto image = elf::elf_image::try_parse(view(self), policy);
  ASSERT_TRUE(image.has_value());
  EXPECT_GT(image->memory_size(), 0U);
}

} // namespace
