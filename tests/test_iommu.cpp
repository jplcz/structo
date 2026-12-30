// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// The IOMMU drivers against register-level models of the hardware. The models walk the tables the drivers wrote and
// cache what they read, contexts and translations alike, until a command tells them to forget it: a missing or wrong
// invalidation shows. They share no constants with the drivers, and count what hardware would reject in `violations`.

#include "test_cell.hpp"

#include <gtest/gtest.h>
#include <structo/arch/page_table_memory.hpp>
#include <structo/iommu/iommu.hpp>
#include <structo/iommu/page_table.hpp>
#include <structo/iommu/riscv_iommu.hpp>
#include <structo/iommu/smmuv3.hpp>
#include <structo/iommu/vtd.hpp>

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/optional.hpp>

#include <cstdint>
#include <map>
#include <tuple>

using namespace structo;
using iommu::access;
using iommu::fault_reason;
using iommu::table_kind;

namespace {

constexpr std::uint64_t ram_base = 0x1'8000'0000; // Above 4 GiB, so that upper halves matter.
constexpr std::size_t ram_words = 0x4'0000;       // 2 MiB
constexpr std::size_t dma_size = 0x10'0000;

constexpr std::uint64_t field(std::uint64_t v, unsigned high, unsigned low) {
  return (v >> low) & (~std::uint64_t{0} >> (63 - (high - low)));
}

/** The value of @p r, which must have one. */
template <typename T> T got(const reloco::result<T> &r) {
  EXPECT_TRUE(r);
  return r ? *r : T{};
}

struct page {
  std::uint64_t phys = 0;
  bool read = false;
  bool write = false;
};

/** Memory, a register file and the cache of translations: what the models have in common. */
struct machine {
  struct alignas(4096) ram_type {
    reloco::array<std::uint64_t, ram_words> words{};
  };
  const test_cell<ram_type> ram{};
  std::map<std::uint64_t, std::uint32_t> regs;
  /** Tag and page number. */
  std::map<std::tuple<std::uint32_t, std::uint64_t>, page> cached;
  int violations = 0;
  bool stuck = false; ///< Commands are not processed any more.

  std::uint64_t load(std::uint64_t at) {
    if (at < ram_base || at % 8 != 0 || (at - ram_base) / 8 >= ram_words) {
      ++violations;
      return 0;
    }
    return ram->words[static_cast<std::size_t>((at - ram_base) / 8)];
  }
  void store(std::uint64_t at, std::uint64_t v) {
    if (at < ram_base || at % 8 != 0 || (at - ram_base) / 8 >= ram_words) {
      ++violations;
      return;
    }
    ram->words[static_cast<std::size_t>((at - ram_base) / 8)] = v;
  }
  void store32(std::uint64_t at, std::uint32_t v) {
    const std::uint64_t old = load(at & ~std::uint64_t{7});
    store(at & ~std::uint64_t{7},
          at % 8 == 0 ? (old & ~std::uint64_t{0xFFFF'FFFF}) | v : (old & 0xFFFF'FFFF) | (std::uint64_t{v} << 32));
  }
  std::uint64_t reg64(std::uint64_t at) { return (std::uint64_t{regs[at + 4]} << 32) | regs[at]; }

  void forget(std::uint32_t tag, reloco::optional<std::uint64_t> address) {
    decltype(cached) left;
    for (const auto &[key, p] : cached)
      if (std::get<0>(key) != tag || (address && std::get<1>(key) != *address >> 12))
        left[key] = p;
    cached = std::move(left);
  }
};

/** Walks tables with 512 entries per level. @p decode gives an entry's next address and what it is. */
enum class step { absent, table, leaf, bad };
template <typename Decode>
reloco::optional<page> walk(machine &m, std::uint64_t root, unsigned levels, unsigned root_bits, std::uint64_t address,
                            const Decode &decode) {
  std::uint64_t table = root;
  for (unsigned level = levels; level-- > 0;) {
    const unsigned low = 12 + 9 * level;
    const unsigned width = level == levels - 1 ? 9 + root_bits : 9;
    if (level == levels - 1 && (address >> (low + width)) != 0)
      return reloco::nullopt;
    const std::uint64_t e = m.load(table + field(address, low + width - 1, low) * 8);
    page p;
    const step s = decode(e, level, p);
    if (s == step::bad)
      ++m.violations;
    if (s == step::bad || s == step::absent)
      return reloco::nullopt;
    if (s == step::leaf) {
      const std::uint64_t inside = (std::uint64_t{1} << low) - 1;
      if ((p.phys & inside) != 0)
        ++m.violations; // a misaligned large page
      p.phys |= address & inside & ~std::uint64_t{0xFFF};
      return p;
    }
    table = p.phys;
  }
  ++m.violations;
  return reloco::nullopt;
}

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

// ------------------------------------------------------------------------------------------------- SMMUv3

struct smmu_model : machine {
  using driver = iommu::smmuv3<test_env>;

  struct stream {
    unsigned config = 0; // 0: abort, 4: bypass, 5: stage 1, 6: stage 2
    std::uint64_t root = 0;
    std::uint32_t tag = 0;
    unsigned bits = 0;
    unsigned levels = 0;
  };
  std::map<std::uint32_t, stream> streams;
  std::uint32_t event_prod = 0;

  smmu_model() {
    // Both stages, AArch64 tables, coherent, 16-bit ASIDs and VMIDs, two-level stream tables, stalling supported.
    regs[0x00] = 3 | (2u << 2) | (1u << 4) | (1u << 12) | (1u << 18) | (2u << 21) | (1u << 27);
    regs[0x04] = 16 | (19u << 16) | (19u << 21);
    regs[0x14] = 4 | (1u << 4); // 44 bits, 4 KiB
    regs[0x44] = 0x1000;
  }

  std::uint32_t read(std::uint64_t at) { return regs[at]; }
  void write(std::uint64_t at, std::uint32_t v) {
    switch (at) {
    case 0x20: { // CR0
      const std::uint32_t old = regs[0x20];
      if ((old & 1) == 0 && (v & 1) != 0 && (v & 8) == 0)
        ++violations;
      regs[0x20] = regs[0x24] = v;
      break;
    }
    case 0x44: // GBPA
      if ((v & 0x8000'0000) == 0)
        ++violations;
      regs[at] = v & 0x7FFF'FFFF;
      break;
    case 0x50:
      regs[0x50] = regs[0x54] = v;
      break;
    case 0x80:
    case 0x84:
    case 0x88:
    case 0x28:
    case 0x90:
    case 0x94:
      if ((regs[0x20] & 9) != 0) // while in use
        ++violations;
      regs[at] = v;
      break;
    case 0x98:
      regs[at] = v;
      commands();
      break;
    default:
      regs[at] = v;
    }
  }

  void commands() {
    if ((regs[0x20] & 8) == 0)
      return;
    const std::uint64_t base = reg64(0x90);
    const std::uint32_t entries = 1u << (base & 31);
    while (!stuck && ((regs[0x98] ^ regs[0x9C]) & (2 * entries - 1)) != 0) {
      const std::uint64_t at = (base & 0xF'FFFF'FFFF'FFE0) + std::uint64_t{regs[0x9C] & (entries - 1)} * 16;
      const std::uint64_t c0 = load(at), c1 = load(at + 8);
      const auto sid = static_cast<std::uint32_t>(c0 >> 32);
      switch (c0 & 0xFF) {
      case 0x03:
        streams.erase(sid);
        break;
      case 0x04:
        if ((c1 & 31) != 31)
          ++violations;
        streams.clear();
        break;
      case 0x11: // by ASID; the VMID must be 0
        forget(static_cast<std::uint32_t>(c0 >> 48), reloco::nullopt);
        break;
      case 0x12:
        forget(static_cast<std::uint32_t>(c0 >> 48), c1 & ~std::uint64_t{0xFFF});
        break;
      case 0x28:
        forget(0x1'0000 | (sid & 0xFFFF), reloco::nullopt);
        break;
      case 0x2A:
        forget(0x1'0000 | (sid & 0xFFFF), c1 & ~std::uint64_t{0xFFF});
        break;
      case 0x30:
        cached.clear();
        break;
      case 0x46:
        break;
      default: // Not a command: stop with CMDQ_ERR and CERROR_ILL.
        regs[0x60] ^= 1;
        regs[0x9C] |= 1u << 24;
        stuck = true;
        return;
      }
      regs[0x9C] = (regs[0x9C] + 1) & (2 * entries - 1);
    }
  }

  void event(std::uint32_t code, std::uint32_t sid, std::uint64_t address, bool write_access) {
    if ((regs[0x20] & 4) == 0)
      return;
    const std::uint64_t base = reg64(0xA0);
    const std::uint32_t entries = 1u << (base & 31);
    const std::uint32_t prod = regs[0x1'00A8];
    if (((prod ^ regs[0x1'00AC]) & (2 * entries - 1)) == entries) {
      if (((prod ^ regs[0x1'00AC]) >> 31) == 0)
        regs[0x1'00A8] = prod ^ 0x8000'0000;
      return;
    }
    const std::uint64_t at = (base & 0xF'FFFF'FFFF'FFE0) + std::uint64_t{prod & (entries - 1)} * 32;
    store(at, code | (std::uint64_t{sid} << 32));
    store(at + 8, write_access ? 0 : std::uint64_t{1} << 35);
    store(at + 16, address);
    regs[0x1'00A8] = (prod & 0x8000'0000) | ((prod + 1) & (2 * entries - 1));
  }

  reloco::optional<stream> find(std::uint32_t sid) {
    if (streams.count(sid) != 0)
      return streams[sid];
    const std::uint64_t base = reg64(0x80) & 0xF'FFFF'FFFF'FFC0;
    const std::uint32_t cfg = regs[0x88];
    std::uint64_t entry = base + std::uint64_t{sid} * 64;
    if (((cfg >> 16) & 3) == 1) {
      const unsigned split = (cfg >> 6) & 31;
      const std::uint64_t l1 = load(base + std::uint64_t{sid >> split} * 8);
      const unsigned span = l1 & 31;
      if (span == 0 || (sid & ((1u << split) - 1)) >= (1u << (span - 1))) {
        event(0x02, sid, 0, false);
        return reloco::nullopt;
      }
      entry = (l1 & 0xF'FFFF'FFFF'FFC0) + std::uint64_t{sid & ((1u << split) - 1)} * 64;
    }
    const std::uint64_t e0 = load(entry), e1 = load(entry + 8), e2 = load(entry + 16), e3 = load(entry + 24);
    if ((e0 & 1) == 0) {
      event(0x04, sid, 0, false);
      return reloco::nullopt;
    }
    stream s;
    s.config = static_cast<unsigned>(field(e0, 3, 1));
    if (s.config == 5) {
      const std::uint64_t cd = e0 & 0xF'FFFF'FFFF'FFC0;
      const std::uint64_t c0 = load(cd);
      // Valid, AArch64, 4 KiB, no second table; faults must not stall if the SMMU could.
      if (field(c0, 31, 31) != 1 || field(c0, 41, 41) != 1 || field(c0, 7, 6) != 0 || field(c0, 30, 30) != 1 ||
          field(c0, 45, 45) != 1 || field(c0, 44, 44) != 0 || field(e1, 27, 27) != 1 || field(c0, 34, 32) != 4 ||
          load(cd + 24) != 0x04FF)
        ++violations;
      s.root = load(cd + 8);
      s.tag = static_cast<std::uint32_t>(field(c0, 63, 48));
      s.bits = 64 - static_cast<unsigned>(field(c0, 5, 0));
      s.levels = s.bits > 39 ? 4 : 3;
    } else if (s.config == 6) {
      s.root = e3;
      s.tag = 0x1'0000 | static_cast<std::uint32_t>(field(e2, 15, 0));
      s.bits = 64 - static_cast<unsigned>(field(e2, 37, 32));
      s.levels = field(e2, 39, 38) == 2 ? 4 : 3;
      if (field(e2, 47, 46) != 0 || field(e2, 51, 51) != 1 || field(e2, 58, 58) != 1 || field(e2, 50, 48) != 4 ||
          s.levels != (s.bits > 39 ? 4u : 3u) || s.bits > 44)
        ++violations;
    }
    streams[sid] = s;
    return s;
  }

  /** An access by a device: where it goes, if it is allowed. */
  reloco::optional<std::uint64_t> dma(std::uint32_t sid, std::uint64_t address, bool write_access) {
    if ((regs[0x20] & 1) == 0)
      return (regs[0x44] >> 20) & 1 ? reloco::nullopt : reloco::optional<std::uint64_t>(address);
    const reloco::optional<stream> s = find(sid);
    if (!s)
      return reloco::nullopt;
    if (s->config == 4)
      return address;
    const auto key = std::make_tuple(s->tag, address >> 12);
    if (cached.find(key) == cached.end()) {
      const bool second = s->config == 6;
      const auto p =
          (address >> s->bits) != 0
              ? reloco::optional<page>{}
              : walk(*this, s->root, s->levels, 0, address, [second](std::uint64_t e, unsigned level, page &to) {
                  if ((e & 1) == 0)
                    return step::absent;
                  to.phys = e & 0xFFFF'FFFF'F000;
                  if (level != 0 && (e & 2) != 0)
                    return step::table;
                  if ((level == 0) != ((e & 2) != 0) || level == 3 || field(e, 10, 10) != 1)
                    return step::bad;
                  to.read = second ? field(e, 6, 6) != 0 : field(e, 6, 6) != 0; // unprivileged
                  to.write = second ? field(e, 7, 7) != 0 : to.read && field(e, 7, 7) == 0;
                  return step::leaf;
                });
      if (!p) {
        event(0x10, sid, address, write_access);
        return reloco::nullopt;
      }
      cached[key] = *p;
    }
    const page &p = cached[key];
    if (write_access ? !p.write : !p.read) {
      event(0x13, sid, address, write_access);
      return reloco::nullopt;
    }
    return p.phys | (address & 0xFFF);
  }
};

// --------------------------------------------------------------------------------------------- RISC-V IOMMU

struct riscv_model : machine {
  using driver = iommu::riscv_iommu<test_env>;

  struct context {
    std::uint64_t second = 0;
    std::uint64_t attributes = 0;
    std::uint64_t first = 0;
  };
  std::map<std::uint32_t, context> contexts;
  bool extended = true; ///< 64-byte device contexts.

  riscv_model() {
    regs[0x00] = 0x10 | (1u << 9) | (1u << 10) | (1u << 17) | (1u << 18) | (1u << 22) | (1u << 28);
    regs[0x04] = 56;
  }
  void set_extended(bool on) {
    extended = on;
    regs[0x00] = (regs[0x00] & ~(1u << 22)) | (on ? 1u << 22 : 0);
  }

  std::uint32_t read(std::uint64_t at) { return regs[at]; }
  void write(std::uint64_t at, std::uint32_t v) {
    switch (at) {
    case 0x10: {
      const unsigned old = regs[at] & 15, mode = v & 15;
      if (old >= 2 && mode >= 2) // from one directory to another
        ++violations;
      regs[at] = v & ~0x3F0u;
      break;
    }
    case 0x20:
    case 0x34: // the device's
      ++violations;
      break;
    case 0x24:
      if ((regs[0x48] & 0x1'0000) == 0)
        break;
      regs[at] = v;
      commands();
      break;
    case 0x48:
    case 0x4C: {
      const bool on = (v & 1) != 0, was = (regs[at] & 0x1'0000) != 0;
      if (on && !was)
        regs[at == 0x48 ? 0x20 : 0x30] = regs[at == 0x48 ? 0x24 : 0x34] = 0;
      regs[at] = (regs[at] & 0xF00 & ~v) | (v & 3) | (on ? 0x1'0000 : 0);
      break;
    }
    case 0x54:
      regs[at] &= ~v;
      break;
    default:
      regs[at] = v;
    }
  }

  static std::uint64_t page_of(std::uint64_t ppn_field) { return field(ppn_field, 53, 10) << 12; }

  void commands() {
    const std::uint64_t base = reg64(0x18);
    const std::uint32_t entries = 2u << (base & 31);
    while (!stuck && regs[0x24] != regs[0x20]) {
      const std::uint64_t at = page_of(base) + std::uint64_t{regs[0x20]} * 16;
      const std::uint64_t c0 = load(at), c1 = load(at + 8);
      const auto address = field(c0, 10, 10) != 0 ? reloco::optional<std::uint64_t>(c1 << 2) : reloco::nullopt;
      switch (c0 & 0x3FF) {
      case 1: // IOTINVAL.VMA
        if (field(c0, 32, 32) != 0)
          forget(static_cast<std::uint32_t>(field(c0, 31, 12)), address);
        else
          cached.clear();
        break;
      case 1 | (1 << 7): // IOTINVAL.GVMA
        if (field(c0, 33, 33) != 0)
          forget(0x10'0000 | static_cast<std::uint32_t>(field(c0, 59, 44)), address);
        else
          cached.clear();
        break;
      case 2: // IOFENCE.C
        if (address)
          store32(*address, static_cast<std::uint32_t>(c0 >> 32));
        break;
      case 3: // IODIR.INVAL_DDT
        if (field(c0, 33, 33) != 0)
          contexts.erase(static_cast<std::uint32_t>(field(c0, 63, 40)));
        else
          contexts.clear();
        break;
      default:
        regs[0x48] |= 1u << 10;
        return;
      }
      regs[0x20] = (regs[0x20] + 1) % entries;
    }
  }

  void event(std::uint32_t code, std::uint32_t device, std::uint64_t address, bool write_access) {
    if ((regs[0x4C] & 0x1'0000) == 0)
      return;
    const std::uint64_t base = reg64(0x28);
    const std::uint32_t entries = 2u << (base & 31);
    if ((regs[0x34] + 1) % entries == regs[0x30]) {
      regs[0x4C] |= 1u << 9;
      return;
    }
    const std::uint64_t at = page_of(base) + std::uint64_t{regs[0x34]} * 32;
    store(at, code | (std::uint64_t{write_access ? 3u : 2u} << 34) | (std::uint64_t{device} << 40));
    store(at + 16, address);
    regs[0x34] = (regs[0x34] + 1) % entries;
    regs[0x54] |= 2;
  }

  reloco::optional<context> find(std::uint32_t device) {
    if (contexts.count(device) != 0)
      return contexts[device];
    const unsigned mode = regs[0x10] & 15;
    std::uint64_t table = page_of(reg64(0x10));
    const unsigned leaf = extended ? 6 : 7;
    if (mode < 4 && (device >> (leaf + 9 * (mode - 2))) != 0)
      return reloco::nullopt;
    for (unsigned level = mode - 2; level != 0; --level) {
      const std::uint64_t e = load(table + ((device >> (leaf + 9 * (level - 1))) & 511) * 8);
      if ((e & 1) == 0)
        return reloco::nullopt;
      table = page_of(e);
    }
    const std::uint64_t at = table + (device & ((1u << leaf) - 1)) * (extended ? 64 : 32);
    const std::uint64_t control = load(at);
    if ((control & 1) == 0)
      return reloco::nullopt;
    if (control != 1)
      ++violations;
    contexts[device] = context{load(at + 8), load(at + 16), load(at + 24)};
    return contexts[device];
  }

  reloco::optional<std::uint64_t> dma(std::uint32_t device, std::uint64_t address, bool write_access) {
    if ((regs[0x10] & 15) == 0) {
      event(256, device, address, write_access);
      return reloco::nullopt;
    }
    if ((regs[0x10] & 15) == 1)
      return address;
    const reloco::optional<context> c = find(device);
    if (!c) {
      event(258, device, address, write_access);
      return reloco::nullopt;
    }
    if (c->first == 0 && c->second == 0)
      return address;
    const bool second = c->second != 0;
    const std::uint64_t atp = second ? c->second : c->first;
    const std::uint32_t tag = second ? 0x10'0000 | static_cast<std::uint32_t>(field(atp, 59, 44))
                                     : static_cast<std::uint32_t>(field(c->attributes, 31, 12));
    const auto key = std::make_tuple(tag, address >> 12);
    if (cached.find(key) == cached.end()) {
      const std::uint64_t root = field(atp, 43, 0) << 12;
      if (second && root % 0x4000 != 0)
        ++violations;
      const auto levels = static_cast<unsigned>(field(atp, 63, 60)) - 5;
      const auto p = walk(*this, root, levels, second ? 2 : 0, address, [](std::uint64_t e, unsigned, page &to) {
        if ((e & 1) == 0)
          return step::absent;
        to.phys = page_of(e);
        if ((e >> 54) != 0)
          return step::bad;
        if ((e & 0xE) == 0)
          return (e & 0xD0) != 0 ? step::bad : step::table; // U, A and D are reserved in a pointer
        to.read = (e & 2) != 0;
        to.write = (e & 4) != 0;
        if ((e & 0x50) != 0x50 || (to.write && ((e & 0x80) == 0 || !to.read)))
          return step::bad; // for user mode, accessed, dirty
        return step::leaf;
      });
      if (!p) {
        event(write_access ? 15 : 13, device, address, write_access);
        return reloco::nullopt;
      }
      cached[key] = *p;
    }
    const page &p = cached[key];
    if (write_access ? !p.write : !p.read) {
      event(write_access ? 15 : 13, device, address, write_access);
      return reloco::nullopt;
    }
    return p.phys | (address & 0xFFF);
  }
};

// ----------------------------------------------------------------------------------------------------- VT-d

struct vtd_model : machine {
  using driver = iommu::vtd<test_env>;

  struct context {
    std::uint64_t low = 0;
    std::uint64_t high = 0;
  };
  std::map<std::uint32_t, context> contexts; // Absent ones are remembered as zeros, as with "caching mode".
  std::map<std::uint32_t, std::uint64_t> interrupts;
  unsigned next_record = 0;
  static constexpr unsigned record_count = 4;

  vtd_model() {
    // 64K domains, caching mode, 3- and 4-level tables, 48 bits, fault records at 0x400, 2 MiB and 1 GiB pages,
    // page-selective invalidation, 4 records, draining.
    const std::uint64_t cap = 6 | (1u << 4) | (1u << 7) | (6u << 8) | (47u << 16) | (0x40u << 24) |
                              (std::uint64_t{3} << 34) | (std::uint64_t{1} << 39) | (std::uint64_t{3} << 40) |
                              (std::uint64_t{3} << 54);
    regs[0x08] = static_cast<std::uint32_t>(cap);
    regs[0x0C] = static_cast<std::uint32_t>(cap >> 32);
    regs[0x10] = 1 | (1u << 1) | (1u << 3) | (1u << 4) | (1u << 6);
  }

  std::uint32_t read(std::uint64_t at) {
    if (at == 0x34) {
      std::uint32_t v = regs[at] & 0x71;
      for (unsigned i = record_count; i-- > 0;)
        if ((regs[0x40C + std::size_t{i} * 16] >> 31) != 0)
          v = (v & 0x71) | 2 | (i << 8);
      return v;
    }
    return regs[at];
  }
  void write(std::uint64_t at, std::uint32_t v) {
    switch (at) {
    case 0x18: { // GCMD
      const std::uint32_t old = regs[0x1C];
      const std::uint32_t once = v & 0x6900'0000;
      if (((v & 0x8680'0000) ^ (old & 0x8680'0000)) != 0 && once != 0)
        ++violations; // One change at a time.
      if ((v >> 31) != 0 && (old & 0x4000'0000) == 0)
        ++violations; // No root table yet.
      regs[0x1C] = (old & 0x4100'0000) | (v & 0x8680'0000) | (v & 0x4100'0000);
      if ((v & 0x0400'0000) != 0 && (old & 0x0400'0000) == 0)
        regs[0x80] = 0;
      break;
    }
    case 0x88:
      regs[at] = v;
      commands();
      break;
    case 0x34:
      regs[at] &= ~v;
      break;
    default:
      if (at >= 0x400 && at < 0x400 + record_count * 16) {
        if (at % 16 == 12)
          regs[at] &= ~(v & 0x8000'0000);
        break;
      }
      regs[at] = v;
    }
  }

  void commands() {
    if ((regs[0x1C] & 0x0400'0000) == 0)
      return;
    const std::uint64_t base = reg64(0x90) & ~std::uint64_t{0xFFF};
    while (!stuck && regs[0x80] != regs[0x88]) {
      const std::uint64_t at = base + regs[0x80];
      const std::uint64_t low = load(at), high = load(at + 8);
      const auto id = static_cast<std::uint32_t>(field(low, 31, 16));
      const auto what = static_cast<unsigned>(field(low, 5, 4));
      const auto device = static_cast<std::uint32_t>(field(low, 47, 32));
      switch (low & 15) {
      case 1:
        if (what == 1)
          contexts.clear();
        else if (what == 3 && contexts.count(device) != 0 && field(contexts[device].high, 23, 8) == id)
          contexts.erase(device);
        break;
      case 2:
        if (field(low, 7, 6) != 3)
          ++violations; // The accesses under way are not waited for.
        if (what == 1)
          cached.clear();
        else
          forget(id, what == 3 ? reloco::optional<std::uint64_t>(high & ~std::uint64_t{0xFFF}) : reloco::nullopt);
        break;
      case 4:
        if (field(low, 4, 4) != 0)
          interrupts.erase(static_cast<std::uint32_t>(field(low, 47, 32)));
        else
          interrupts.clear();
        break;
      case 5:
        if (field(low, 5, 5) != 0)
          store32(high, static_cast<std::uint32_t>(low >> 32));
        break;
      default:
        regs[0x34] |= 1u << 4;
        return;
      }
      regs[0x80] = (regs[0x80] + 16) % 4096;
    }
  }

  void event(std::uint32_t code, std::uint32_t device, std::uint64_t address, bool write_access) {
    const std::uint64_t at = 0x400 + std::uint64_t{next_record} * 16;
    if ((regs[at + 12] >> 31) != 0) {
      regs[0x34] |= 1;
      return;
    }
    regs[at] = static_cast<std::uint32_t>(address & ~std::uint64_t{0xFFF});
    regs[at + 4] = static_cast<std::uint32_t>(address >> 32);
    regs[at + 8] = device;
    regs[at + 12] = 0x8000'0000 | (write_access ? 0 : 0x4000'0000) | code;
    next_record = (next_record + 1) % record_count;
  }

  /** An MSI: the vector and the CPU it arrives at. */
  reloco::optional<std::pair<std::uint32_t, std::uint32_t>> interrupt(std::uint32_t device, std::uint64_t address,
                                                                      std::uint32_t data) {
    if ((regs[0x1C] & 0x0200'0000) == 0)
      return std::pair<std::uint32_t, std::uint32_t>(data & 0xFF, field(address, 19, 12));
    if (field(address, 4, 4) == 0)
      return reloco::nullopt; // the old format
    const auto index = static_cast<std::uint32_t>(field(address, 19, 5) | (field(address, 2, 2) << 15)) +
                       (field(address, 3, 3) != 0 ? data & 0xFFFF : 0);
    const std::uint64_t table = reg64(0xB8);
    if (index >= (2u << (table & 15)))
      return reloco::nullopt;
    const std::uint64_t at = (table & ~std::uint64_t{0xFFF}) + index * 16;
    if (interrupts.find(index) == interrupts.end())
      interrupts[index] = load(at);
    const std::uint64_t low = interrupts[index], high = load(at + 8);
    if ((low & 1) == 0 || (field(high, 19, 18) == 1 && field(high, 15, 0) != device))
      return reloco::nullopt;
    const std::uint32_t cpu = (table & (1u << 11)) != 0 ? static_cast<std::uint32_t>(low >> 32)
                                                        : static_cast<std::uint32_t>(field(low, 47, 40));
    return std::pair<std::uint32_t, std::uint32_t>(field(low, 23, 16), cpu);
  }

  reloco::optional<std::uint64_t> dma(std::uint32_t device, std::uint64_t address, bool write_access) {
    if ((regs[0x1C] >> 31) == 0)
      return address;
    if (contexts.find(device) == contexts.end()) {
      const std::uint64_t roots = reg64(0x20) & ~std::uint64_t{0xFFF};
      const std::uint64_t root = load(roots + (device >> 8) * 16);
      const std::uint64_t at = (root & ~std::uint64_t{0xFFF}) + (device & 255) * 16;
      contexts[device] = (root & 1) != 0 ? context{load(at), load(at + 8)} : context{};
    }
    const context c = contexts[device];
    if ((c.low & 1) == 0) {
      event(2, device, address, write_access);
      return reloco::nullopt;
    }
    if (field(c.low, 3, 2) == 2)
      return address;
    const auto levels = static_cast<unsigned>(field(c.high, 2, 0)) + 2;
    const auto id = static_cast<std::uint32_t>(field(c.high, 23, 8));
    if (id == 0)
      ++violations;
    const auto key = std::make_tuple(id, address >> 12);
    if (cached.find(key) == cached.end()) {
      const auto p =
          walk(*this, c.low & ~std::uint64_t{0xFFF}, levels, 0, address, [](std::uint64_t e, unsigned level, page &to) {
            if ((e & 3) == 0)
              return step::absent;
            to.phys = e & 0xF'FFFF'FFFF'F000;
            if (level != 0 && (e & 0x80) == 0)
              return step::table;
            to.read = (e & 1) != 0;
            to.write = (e & 2) != 0;
            return level == 3 ? step::bad : step::leaf;
          });
      cached[key] = p ? *p : page{}; // It remembers that there is nothing.
    }
    const page &p = cached[key];
    if (write_access ? !p.write : !p.read) {
      event(write_access ? 5 : 6, device, address, write_access);
      return reloco::nullopt;
    }
    return p.phys | (address & 0xFFF);
  }
};

template <typename Model> struct model_registers {
  static reloco::unexpected<reloco::error> bad() { return reloco::unexpected(reloco::error::unsupported_operation); }
  static reloco::result<std::uint8_t> read8(Model &, std::uint64_t) noexcept { return bad(); }
  static reloco::result<std::uint16_t> read16(Model &, std::uint64_t) noexcept { return bad(); }
  static reloco::result<std::uint32_t> read32(Model &m, std::uint64_t a) noexcept { return m.read(a); }
  static reloco::result<std::uint64_t> read64(Model &, std::uint64_t) noexcept { return bad(); }
  static reloco::result<void> write8(Model &, std::uint64_t, std::uint8_t) noexcept { return bad(); }
  static reloco::result<void> write16(Model &, std::uint64_t, std::uint16_t) noexcept { return bad(); }
  static reloco::result<void> write32(Model &m, std::uint64_t a, std::uint32_t v) noexcept {
    m.write(a, v);
    return {};
  }
  static reloco::result<void> write64(Model &, std::uint64_t, std::uint64_t) noexcept { return bad(); }
};

} // namespace

template <> struct structo::io_space_traits<smmu_model> : model_registers<smmu_model> {};
template <> struct structo::io_space_traits<riscv_model> : model_registers<riscv_model> {};
template <> struct structo::io_space_traits<vtd_model> : model_registers<vtd_model> {};

namespace {

using phys_type = phys_addr<void, host_phys_space>;
using arena = arch::table_arena<phys_type>;

/** The model's memory: the driver's part, then the page tables'. */
template <typename Model> struct bench {
  const test_cell<Model> model{};
  const test_env env{};
  const test_cell<arena> tables{
      reloco::span<std::uint64_t>(model->ram->words).subspan(dma_size / 8, ram_words - dma_size / 8),
      phys_type{ram_base + dma_size}};

  io_space_ref<device_io_space> regs() const { return io_space_ref<device_io_space>(*model); }
  dma_region memory() const {
    const reloco::span<std::uint64_t> words(model->ram->words);
    // Not aligned, as the driver must cope with.
    const auto bytes = words.first(dma_size / 8).cast_to<std::uint8_t>();
    return dma_region(bytes.subspan(64, dma_size - 64), phys_addr<void, dma_bus_space>{ram_base + 64});
  }
};

template <typename Model> class Iommu : public ::testing::Test {
protected:
  using driver = typename Model::driver;
  const bench<Model> b{};
  const test_cell<driver> unit{b.regs(), b.memory(), b.env};
};

using models = ::testing::Types<smmu_model, riscv_model, vtd_model>;
TYPED_TEST_SUITE(Iommu, models, );

/** Runs @p test with the page tables of each kind the driver supports. */
template <typename Model, typename Driver, typename F> void with_tables(const bench<Model> &b, Driver &unit, F test) {
  auto run = [&](auto format) {
    using format_type = decltype(format);
    SCOPED_TRACE(static_cast<int>(format_type::kind));
    const auto shape = unit.shape(format_type::kind);
    ASSERT_TRUE(shape);
    const std::size_t before = b.tables->tables_in_use();
    {
      iommu::page_table<format_type, arena> table(*b.tables);
      ASSERT_TRUE(table.try_init(*shape, 7));
      test(unit, table);
    }
    EXPECT_EQ(b.tables->tables_in_use(), before);
  };
  if constexpr (std::is_same_v<Model, smmu_model>) {
    run(iommu::arm_stage1{});
    run(iommu::arm_stage2{});
  } else if constexpr (std::is_same_v<Model, riscv_model>) {
    run(iommu::riscv_first_stage{});
    run(iommu::riscv_second_stage{});
  } else {
    run(iommu::vtd_second_stage{});
  }
}

constexpr std::uint32_t device = 0x0310; // 03:02.0
constexpr std::uint64_t iova = 0x4000'0000;

TYPED_TEST(Iommu, RefusesEverythingOnceStarted) {
  auto &m = *this->b.model;
  EXPECT_EQ(this->unit->attach(device, {}).error(), reloco::error::not_initialized);
  ASSERT_TRUE(this->unit->start());
  EXPECT_FALSE(m.dma(device, 0x1234, true));
  const auto f = this->unit->poll_fault();
  ASSERT_TRUE(f && *f);
  EXPECT_EQ((*f)->device, device);
  EXPECT_EQ((*f)->reason, fault_reason::device_blocked);
  const auto none = this->unit->poll_fault();
  ASSERT_TRUE(none);
  EXPECT_FALSE(*none);
  EXPECT_EQ(m.violations, 0);

  ASSERT_TRUE(this->unit->stop());
  EXPECT_EQ(m.dma(device, 0x1234, true), 0x1234u);
  ASSERT_TRUE(this->unit->start());
  EXPECT_FALSE(m.dma(device, 0x1234, true));
  EXPECT_EQ(m.violations, 0);
}

TYPED_TEST(Iommu, TranslatesForAttachedDevicesOnly) {
  auto &m = *this->b.model;
  auto &unit = *this->unit;
  ASSERT_TRUE(unit.start());
  with_tables(this->b, unit, [&](auto &u, auto &table) {
    ASSERT_TRUE(u.attach(device, table.domain()));
    EXPECT_FALSE(m.dma(device, iova, false)); // The model may remember that there is nothing.
    ASSERT_TRUE(iommu::map(u, table, iova, 0x9'0000'3000, 0x3000, access::read_write));
    ASSERT_TRUE(iommu::map(u, table, iova + 0x3000, 0x5000, 0x1000, access::read));
    EXPECT_EQ(m.dma(device, iova + 0x1234, true), 0x9'0000'4234u);
    EXPECT_EQ(m.dma(device, iova + 0x3008, false), 0x5008u);
    EXPECT_FALSE(m.dma(device, iova + 0x3008, true));
    EXPECT_FALSE(m.dma(device, iova + 0x4000, false));
    EXPECT_FALSE(m.dma(device, iova - 1, false));
    EXPECT_FALSE(m.dma(device + 1, iova, false));

    ASSERT_TRUE(iommu::unmap(u, table, iova + 0x1000, 0x1000));
    EXPECT_EQ(m.dma(device, iova, true), 0x9'0000'3000u);
    EXPECT_FALSE(m.dma(device, iova + 0x1000, true));
    EXPECT_EQ(m.dma(device, iova + 0x2000, true), 0x9'0000'5000u);

    // A replaced domain: the same number of another table would be a mistake, so take the tables of the other.
    ASSERT_TRUE(u.detach(device));
    EXPECT_FALSE(m.dma(device, iova, false));
    ASSERT_TRUE(u.detach(device));
  });
  EXPECT_EQ(m.violations, 0);
}

TYPED_TEST(Iommu, KeepsDomainsApart) {
  auto &m = *this->b.model;
  auto &unit = *this->unit;
  ASSERT_TRUE(unit.start());
  with_tables(this->b, unit, [&](auto &u, auto &table) {
    std::decay_t<decltype(table)> other(*this->b.tables);
    ASSERT_TRUE(other.try_init(got(u.shape(table.kind)), 8));
    ASSERT_TRUE(table.map(iova, 0x1000, 0x1000, access::read_write));
    ASSERT_TRUE(other.map(iova, 0x2000, 0x1000, access::read_write));
    ASSERT_TRUE(u.attach(1, table.domain()));
    ASSERT_TRUE(u.attach(2, other.domain()));
    ASSERT_TRUE(u.attach(0xFFFF, other.domain()));
    EXPECT_EQ(m.dma(1, iova, true), 0x1000u);
    EXPECT_EQ(m.dma(2, iova, true), 0x2000u);
    EXPECT_EQ(m.dma(0xFFFF, iova, true), 0x2000u);
    ASSERT_TRUE(u.attach(1, other.domain())); // moves it
    EXPECT_EQ(m.dma(1, iova, true), 0x2000u);
    ASSERT_TRUE(iommu::unmap(u, other, iova, 0x1000));
    EXPECT_FALSE(m.dma(1, iova, true));
    EXPECT_FALSE(m.dma(2, iova, true));
    for (const std::uint32_t d : {1u, 2u, 0xFFFFu})
      ASSERT_TRUE(u.detach(d));
  });
  EXPECT_EQ(m.violations, 0);
}

TYPED_TEST(Iommu, FlushesLargeRangesAsAWhole) {
  auto &m = *this->b.model;
  auto &unit = *this->unit;
  ASSERT_TRUE(unit.start());
  with_tables(this->b, unit, [&](auto &u, auto &table) {
    ASSERT_TRUE(u.attach(device, table.domain()));
    constexpr std::uint64_t size = 0x4020'1000; // 1 GiB, 2 MiB and 4 KiB
    ASSERT_TRUE(iommu::map(u, table, iova, 0x4000'0000, size, access::read_write));
    for (const std::uint64_t at : {std::uint64_t{0}, std::uint64_t{0x1234'5678}, size - 1}) {
      EXPECT_EQ(m.dma(device, iova + at, true), 0x4000'0000 + at);
    }
    ASSERT_TRUE(iommu::unmap(u, table, iova, size));
    for (const std::uint64_t at : {std::uint64_t{0}, std::uint64_t{0x1234'5678}, size - 1})
      EXPECT_FALSE(m.dma(device, iova + at, true));
    ASSERT_TRUE(u.detach(device));
  });
  EXPECT_EQ(m.violations, 0);
}

TYPED_TEST(Iommu, BypassesTrustedDevices) {
  auto &m = *this->b.model;
  ASSERT_TRUE(this->unit->start());
  ASSERT_TRUE(this->unit->bypass(device));
  EXPECT_EQ(m.dma(device, 0x7'1234'5678, true), 0x7'1234'5678u);
  EXPECT_FALSE(m.dma(device + 8, 0x7'1234'5678, true));
  ASSERT_TRUE(this->unit->detach(device));
  EXPECT_FALSE(m.dma(device, 0x7'1234'5678, true));
  EXPECT_EQ(m.violations, 0);
}

TYPED_TEST(Iommu, ReportsFaults) {
  auto &m = *this->b.model;
  auto &unit = *this->unit;
  ASSERT_TRUE(unit.start());
  with_tables(this->b, unit, [&](auto &u, auto &table) {
    ASSERT_TRUE(table.map(iova, 0x5000, 0x1000, access::read));
    ASSERT_TRUE(u.attach(device, table.domain()));
    EXPECT_FALSE(m.dma(device, iova + 0x40, true));
    EXPECT_FALSE(m.dma(device, iova + 0x1040, false));
    const auto first = u.poll_fault(), second = u.poll_fault(), third = u.poll_fault();
    ASSERT_TRUE(first && *first && second && *second && third);
    EXPECT_FALSE(*third);
    EXPECT_EQ((*first)->device, device);
    EXPECT_EQ((*first)->attempted, access::write);
    ASSERT_TRUE((*first)->address);
    EXPECT_EQ(*(*first)->address & ~std::uint64_t{0xFFF}, iova);
    EXPECT_EQ((*second)->attempted, access::read);
    EXPECT_EQ(*(*second)->address & ~std::uint64_t{0xFFF}, iova + 0x1000);
    if (std::is_same_v<TypeParam, smmu_model>) {
      EXPECT_EQ((*first)->reason, fault_reason::no_permission);
      EXPECT_EQ((*second)->reason, fault_reason::not_mapped);
    }

    // More than are kept: some are lost, and later ones are reported again.
    for (int i = 0; i < 300; ++i)
      EXPECT_FALSE(m.dma(device, iova + 0x1000, false));
    int seen = 0;
    for (auto f = u.poll_fault(); f && *f; f = u.poll_fault())
      ++seen;
    EXPECT_GE(seen, 4);
    EXPECT_LT(seen, 300);
    EXPECT_FALSE(m.dma(device, iova + 0x2000, false));
    const auto later = u.poll_fault();
    ASSERT_TRUE(later && *later);
    EXPECT_EQ(*(*later)->address, iova + 0x2000);
    ASSERT_TRUE(u.detach(device));
  });
  EXPECT_EQ(m.violations, 0);
}

TYPED_TEST(Iommu, WrapsItsQueues) {
  auto &m = *this->b.model;
  auto &unit = *this->unit;
  ASSERT_TRUE(unit.start());
  with_tables(this->b, unit, [&](auto &u, auto &table) {
    ASSERT_TRUE(u.attach(device, table.domain()));
    for (std::uint64_t i = 0; i < 400; ++i) {
      ASSERT_TRUE(iommu::map(u, table, iova, 0x1000 * (i + 1), 0x1000, access::read_write));
      ASSERT_EQ(m.dma(device, iova, true), 0x1000 * (i + 1));
      ASSERT_TRUE(iommu::unmap(u, table, iova, 0x1000));
      ASSERT_FALSE(m.dma(device, iova, true));
      const auto f = u.poll_fault();
      ASSERT_TRUE(f && *f);
    }
    ASSERT_TRUE(u.detach(device));
  });
  EXPECT_EQ(m.violations, 0);
}

TYPED_TEST(Iommu, GivesUpOnAStuckUnit) {
  auto &m = *this->b.model;
  auto &unit = *this->unit;
  ASSERT_TRUE(unit.start());
  m.stuck = true;
  EXPECT_EQ(unit.bypass(device).error(), reloco::error::timed_out);
  EXPECT_EQ(unit.bypass(device).error(), reloco::error::not_initialized);
  m.stuck = false;
  ASSERT_TRUE(unit.start());
  ASSERT_TRUE(unit.bypass(device));
  EXPECT_EQ(m.dma(device, 0x10, true), 0x10u);
}

TYPED_TEST(Iommu, RejectsWhatItCannotDo) {
  auto &unit = *this->unit;
  ASSERT_TRUE(unit.start());
  with_tables(this->b, unit, [&](auto &u, auto &table) {
    iommu::domain d = table.domain();
    d.id = 0;
    EXPECT_EQ(u.attach(device, d).error(), reloco::error::invalid_argument);
    d = table.domain();
    d.root += 8;
    EXPECT_EQ(u.attach(device, d).error(), reloco::error::invalid_argument);
    d = table.domain();
    d.levels = 2;
    EXPECT_FALSE(u.attach(device, d));
    EXPECT_EQ(u.attach(0x1'0000, table.domain()).error(), reloco::error::out_of_range);
  });
  const table_kind foreign =
      std::is_same_v<TypeParam, vtd_model> ? table_kind::arm_stage1 : table_kind::vtd_second_stage;
  EXPECT_EQ(unit.shape(foreign).error(), reloco::error::unsupported_operation);
  EXPECT_EQ(unit.attach(device, {ram_base, 1, foreign, 4, 48}).error(), reloco::error::unsupported_operation);
  EXPECT_EQ(this->b.model->violations, 0);
}

TYPED_TEST(Iommu, RunsOutOfMemoryForDevices) {
  using driver = typename TypeParam::driver;
  const bench<TypeParam> b{};
  const dma_region memory = b.memory(), part = memory.part(0, driver::dma_bytes(4));
  const test_cell<driver> unit{b.regs(), part, b.env};
  ASSERT_TRUE(unit->start());
  ASSERT_TRUE(unit->bypass(1));
  reloco::result<void> r{};
  std::uint32_t bus = 1;
  for (; bus < 256 && r; ++bus)
    r = unit->bypass(bus << 8);
  EXPECT_LT(bus, 16u);
  EXPECT_EQ(r.error(), reloco::error::resource_exhausted);
  EXPECT_EQ(b.model->dma(0x100, 0x55, true).has_value(), bus > 2);
  EXPECT_EQ(b.model->dma(1, 0x55, true), 0x55u);
  EXPECT_EQ(b.model->violations, 0);
}

TEST(Smmuv3, StopsAtACommandError) {
  const bench<smmu_model> b{};
  const test_cell<iommu::smmuv3<test_env>> unit{b.regs(), b.memory(), b.env};
  ASSERT_TRUE(unit->start());
  b.model->regs[0x60] ^= 1;
  b.model->stuck = true;
  EXPECT_EQ(unit->bypass(1).error(), reloco::error::io_error);
  b.model->stuck = false;
  ASSERT_TRUE(unit->start());
  EXPECT_TRUE(unit->bypass(1));
}

TEST(Smmuv3, UsesOneLevelTablesAndNarrowAddresses) {
  const bench<smmu_model> b{};
  b.model->regs[0x00] &= ~(3u << 27);
  b.model->regs[0x04] = (b.model->regs[0x04] & ~63u) | 6;
  b.model->regs[0x14] = (b.model->regs[0x14] & ~7u) | 0; // 32 bits
  const dma_region all = b.memory(), memory = all.part(4096 - 64, iommu::smmuv3<test_env>::dma_bytes(1));
  const test_cell<iommu::smmuv3<test_env>> unit{b.regs(), memory, b.env};
  ASSERT_TRUE(unit->start());
  const auto shape = unit->shape(table_kind::arm_stage2);
  ASSERT_TRUE(shape);
  EXPECT_EQ(shape->levels, 3);
  EXPECT_EQ(shape->input_bits, 32);
  EXPECT_EQ(shape->output_bits, 32);
  ASSERT_TRUE(unit->bypass(63));
  EXPECT_EQ(b.model->dma(63, 0x55, true), 0x55u);
  EXPECT_EQ(unit->bypass(64).error(), reloco::error::out_of_range);
  EXPECT_EQ(b.model->violations, 0);
}

TEST(Smmuv3, NeedsAArch64Tables) {
  const bench<smmu_model> b{};
  b.model->regs[0x00] = (b.model->regs[0x00] & ~(3u << 2)) | (1u << 2);
  const test_cell<iommu::smmuv3<test_env>> unit{b.regs(), b.memory(), b.env};
  EXPECT_EQ(unit->start().error(), reloco::error::unsupported_operation);
}

TEST(RiscvIommu, UsesTheDirectoryOfTheBaseFormat) {
  for (const std::uint8_t bits : {std::uint8_t{7}, std::uint8_t{16}, std::uint8_t{24}}) {
    SCOPED_TRACE(int{bits});
    const bench<riscv_model> b{};
    b.model->set_extended(false);
    iommu::riscv_iommu_options opts;
    opts.device_bits = bits;
    const test_cell<iommu::riscv_iommu<test_env>> unit{b.regs(), b.memory(), b.env, opts};
    ASSERT_TRUE(unit->start());
    EXPECT_EQ(b.model->regs[0x10] & 15, bits == 7 ? 2u : bits == 16 ? 3u : 4u);
    const std::uint32_t last = (1u << bits) - 1;
    ASSERT_TRUE(unit->bypass(last));
    EXPECT_EQ(b.model->dma(last, 0x55, true), 0x55u);
    EXPECT_FALSE(b.model->dma(last - 1, 0x55, true));
    EXPECT_EQ(unit->bypass(last + 1).error(), reloco::error::out_of_range);
    EXPECT_EQ(b.model->violations, 0);
  }
}

TEST(RiscvIommu, StopsAtACommandError) {
  const bench<riscv_model> b{};
  const test_cell<iommu::riscv_iommu<test_env>> unit{b.regs(), b.memory(), b.env};
  ASSERT_TRUE(unit->start());
  b.model->regs[0x48] |= 1u << 10;
  b.model->stuck = true;
  EXPECT_EQ(unit->bypass(1).error(), reloco::error::io_error);
  b.model->stuck = false;
  ASSERT_TRUE(unit->start());
  EXPECT_TRUE(unit->bypass(1));
}

TEST(Vtd, RemapsInterrupts) {
  const bench<vtd_model> b{};
  iommu::vtd_options opts;
  opts.remap_interrupts = true;
  const test_cell<iommu::vtd<test_env>> unit{b.regs(), b.memory(), b.env, opts};
  ASSERT_TRUE(unit->start());
  auto &m = *b.model;
  EXPECT_FALSE(m.interrupt(device, 0xFEE0'1000, 0x55)); // as without remapping
  const auto one = unit->remap_interrupts(device, 0x41, 3);
  const auto eight = unit->remap_interrupts(device, 0x50, 5, 8);
  ASSERT_TRUE(one && eight);
  using hit = std::pair<std::uint32_t, std::uint32_t>;
  EXPECT_EQ(m.interrupt(device, one->message.address, one->message.data), hit(0x41, 3));
  for (std::uint32_t i = 0; i < 8; ++i)
    EXPECT_EQ(m.interrupt(device, eight->message.address, eight->message.data + i), hit(0x50 + i, 5));
  EXPECT_FALSE(m.interrupt(device, eight->message.address, eight->message.data + 8));
  EXPECT_FALSE(m.interrupt(device + 1, one->message.address, one->message.data));
  // What an I/O APIC with the entry sends.
  const std::uint64_t entry = iommu::vtd<test_env>::io_apic_entry(*one, 0x41);
  EXPECT_EQ(field(entry, 63, 49), one->first);
  EXPECT_EQ(entry & 0x1'0000'00FF'FFFF, 0x1'0000'0000'0041u & 0x1'0000'00FF'FFFF);
  ASSERT_TRUE(unit->release_interrupts(*one));
  EXPECT_FALSE(m.interrupt(device, one->message.address, one->message.data));
  // The free entry is used again, and the table has an end.
  ASSERT_TRUE(unit->remap_interrupts(device, 0x42, 1));
  int more = 0;
  while (unit->remap_interrupts(device, 0x60, 1, 16))
    ++more;
  EXPECT_EQ(more, 15);
  EXPECT_EQ(unit->remap_interrupts(device, 0x60, 0x100).error(), reloco::error::invalid_argument);
  EXPECT_EQ(unit->remap_interrupts(device, 0x10, 1).error(), reloco::error::invalid_argument);
  EXPECT_EQ(unit->remap_interrupts(device, 0x60, 1, 3).error(), reloco::error::invalid_argument);
  EXPECT_EQ(m.violations, 0);
}

TEST(Vtd, AddressesCpusByX2apicId) {
  const bench<vtd_model> b{};
  iommu::vtd_options opts;
  opts.remap_interrupts = opts.x2apic = true;
  const test_cell<iommu::vtd<test_env>> unit{b.regs(), b.memory(), b.env, opts};
  ASSERT_TRUE(unit->start());
  const auto r = unit->remap_interrupts(device, 0x41, 0x12345);
  ASSERT_TRUE(r);
  using hit = std::pair<std::uint32_t, std::uint32_t>;
  EXPECT_EQ(b.model->interrupt(device, r->message.address, r->message.data), hit(0x41, 0x12345));
}

TEST(Vtd, WorksWithoutTheOptionalFeatures) {
  const bench<vtd_model> b{};
  // 3 levels, no large pages, no page-selective invalidation, no pass-through.
  b.model->regs[0x08] = (b.model->regs[0x08] & ~(0x1Fu << 8)) | (2u << 8);
  b.model->regs[0x0C] &= ~((3u << 2) | (1u << 7));
  b.model->regs[0x10] &= ~(1u << 6);
  const test_cell<iommu::vtd<test_env>> unit{b.regs(), b.memory(), b.env};
  ASSERT_TRUE(unit->start());
  EXPECT_EQ(unit->bypass(device).error(), reloco::error::unsupported_operation);
  const auto shape = unit->shape(table_kind::vtd_second_stage);
  ASSERT_TRUE(shape);
  EXPECT_EQ(shape->levels, 3);
  EXPECT_EQ(shape->input_bits, 39);
  EXPECT_EQ(shape->largest_page, 0);
  iommu::page_table<iommu::vtd_second_stage, arena> table(*b.tables);
  ASSERT_TRUE(table.try_init(*shape, 1));
  ASSERT_TRUE(unit->attach(device, table.domain()));
  ASSERT_TRUE(iommu::map(*unit, table, 0x20'0000, 0x40'0000, 0x20'0000, access::read_write));
  EXPECT_EQ(b.model->dma(device, 0x3F'FFFF, true), 0x5F'FFFFu);
  ASSERT_TRUE(iommu::unmap(*unit, table, 0x3F'F000, 0x1000));
  EXPECT_FALSE(b.model->dma(device, 0x3F'FFFF, true));
  ASSERT_TRUE(unit->detach(device));
  EXPECT_EQ(b.model->violations, 0);
}

// ------------------------------------------------------------------------------------------------ Page tables

template <typename Format> class IommuPageTable : public ::testing::Test {
protected:
  const test_cell<reloco::array<std::uint64_t, 512 * 40>> words{};
  const test_cell<arena> memory{reloco::span<std::uint64_t>(*words), phys_type{0x1'0000'0000}};
  static constexpr iommu::table_shape shape{4, 40, 44, 2};
};
using formats = ::testing::Types<iommu::arm_stage1, iommu::arm_stage2, iommu::riscv_first_stage,
                                 iommu::riscv_second_stage, iommu::vtd_second_stage>;
TYPED_TEST_SUITE(IommuPageTable, formats, );

TYPED_TEST(IommuPageTable, UsesTheLargestPagesThatFit) {
  iommu::page_table<TypeParam, arena> table(*this->memory);
  EXPECT_EQ(table.map(0, 0, 0x1000, access::read).error(), reloco::error::not_initialized);
  ASSERT_TRUE(table.try_init(this->shape, 1));
  EXPECT_EQ(table.try_init(this->shape, 1).error(), reloco::error::invalid_state);
  // From 2 MiB below a multiple of 1 GiB to 4 KiB above the next, with addresses that differ by 1 GiB.
  ASSERT_TRUE(table.map(0x3FE0'0000, 0x7FE0'0000, 0x4020'1000, access::read_write));
  for (const auto &[at, left] : {std::pair<std::uint64_t, std::uint64_t>{0x3FE0'1234, 0x20'0000 - 0x1234},
                                 {0x4000'0010, 0x4000'0000 - 0x10},
                                 {0x8000'0004, 0x1000 - 4}}) {
    const auto t = table.translate(at);
    ASSERT_TRUE(t) << at;
    EXPECT_EQ(t->phys, at + 0x4000'0000);
    EXPECT_EQ(t->left, left);
    EXPECT_EQ(t->allowed, access::read_write);
  }
  EXPECT_FALSE(table.translate(0x8000'1000));
  EXPECT_FALSE(table.translate(0x3FDF'FFFF));
  EXPECT_FALSE(table.translate(std::uint64_t{1} << 40));
  EXPECT_EQ(this->memory->tables_in_use(), 5u); // The root, the 1 GiB level, two below that, one with 4 KiB pages.
}

TYPED_TEST(IommuPageTable, ChangesNothingOnAnError) {
  iommu::page_table<TypeParam, arena> table(*this->memory);
  ASSERT_TRUE(table.try_init(this->shape, 1));
  ASSERT_TRUE(table.map(0x20'0000, 0x20'0000, 0x20'0000, access::read));
  EXPECT_EQ(table.map(0x1F'F000, 0, 0x2000, access::read).error(), reloco::error::already_exists);
  EXPECT_FALSE(table.translate(0x1F'F000));
  EXPECT_EQ(table.unmap(0x20'0000, 0x1000).error(), reloco::error::invalid_argument); // part of a large page
  EXPECT_EQ(table.unmap(0x20'0000, 0x20'1000).error(), reloco::error::not_found);
  EXPECT_TRUE(table.translate(0x20'0000));

  EXPECT_EQ(table.map(0x10, 0, 0x1000, access::read).error(), reloco::error::invalid_argument);
  EXPECT_EQ(table.map(0, 0x10, 0x1000, access::read).error(), reloco::error::invalid_argument);
  EXPECT_EQ(table.map(0, 0, 0, access::read).error(), reloco::error::invalid_argument);
  EXPECT_EQ(table.map(0, 0, 0x1000, access::none).error(), reloco::error::invalid_argument);
  EXPECT_EQ(table.map(0, std::uint64_t{1} << 44, 0x1000, access::read).error(), reloco::error::invalid_argument);
  EXPECT_EQ(table.map((std::uint64_t{1} << 40) - 0x1000, 0, 0x2000, access::read).error(), reloco::error::out_of_range);

  // Too few tables for all of it: what was mapped is unmapped again.
  std::uint64_t size = 0x20'0000 * 60;
  EXPECT_EQ(table.map(0x4000'0000, 0x1000, size, access::read).error(), reloco::error::allocation_failed);
  EXPECT_FALSE(table.translate(0x4000'0000));
  EXPECT_FALSE(table.translate(0x4000'0000 + 0x20'0000));
  table.clear();
  EXPECT_EQ(this->memory->tables_in_use(), 1u);
  EXPECT_FALSE(table.translate(0x20'0000));
  ASSERT_TRUE(table.map(0x20'0000, 0x20'0000, 0x20'0000, access::read));
}

TYPED_TEST(IommuPageTable, ReusesEmptyTables) {
  iommu::page_table<TypeParam, arena> table(*this->memory);
  ASSERT_TRUE(table.try_init(this->shape, 1));
  ASSERT_TRUE(table.map(0x20'1000, 0x1000, 0x1000, access::read));
  ASSERT_TRUE(table.unmap(0x20'1000, 0x1000));
  const std::size_t before = this->memory->tables_in_use();
  // A large page would fit, but the IOMMU may still know the table that is there.
  ASSERT_TRUE(table.map(0x20'0000, 0x40'0000, 0x20'0000, access::read));
  EXPECT_EQ(this->memory->tables_in_use(), before);
  EXPECT_EQ(got(table.translate(0x20'0000)).left, 0x1000u);
  EXPECT_EQ(got(table.translate(0x3F'F000)).phys, 0x5F'F000u);
}

} // namespace
