// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

// The RISC-V interrupt controller drivers (PLIC, APLIC, IMSIC) against models of the hardware: probing, setup
// through irqc_ref, claiming and completing, routing between harts, delegation to a child domain, MSI delivery from
// an APLIC into an IMSIC, IPIs, deferral to threads, suspend/hotplug contexts, and what they refuse.
// examples/baremetal_qemu_virt_riscv_irq runs the same drivers on QEMU's virt board.

#include <gtest/gtest.h>

#include "test_cell.hpp"
#include <reloco/lifetime.hpp>
#include <structo/arch/riscv/aplic.hpp>
#include <structo/arch/riscv/imsic.hpp>
#include <structo/arch/riscv/plic.hpp>
#include <structo/hw/irqc_ref.hpp>
#include <structo/io_space_ref.hpp>

#include <reloco/array.hpp>

#include <atomic>
#include <cstdint>

namespace {

namespace riscv = structo::arch::riscv;
namespace irq = structo::arch::riscv::irq;
using structo::hw::irq_config;
using structo::hw::irq_map_data;
using structo::hw::irq_polarity;
using structo::hw::irq_security_domain;
using structo::hw::irq_source;
using structo::hw::irq_trigger;
using structo::hw::irqc_ref;

constexpr irq_config level{irq_trigger::level, irq_polarity::active_high};
constexpr irq_config edge{irq_trigger::edge, irq_polarity::active_high};

std::uint64_t bit(std::uint32_t id) { return std::uint64_t{1} << id; }

struct value_log {
  reloco::array<std::uint64_t, 64> values{};
  std::size_t count = 0;
  void add(std::uint64_t v) noexcept {
    if (count < values.size())
      values[count++] = v;
  }
  [[nodiscard]] std::uint64_t last() const noexcept { return count == 0 ? 0 : values[count - 1]; }
};

template <typename T, std::size_t N> reloco::span<T> span_of(reloco::array<T, N> &a RELOCO_LIFETIMEBOUND) noexcept {
  return reloco::span<T>(a.data(), a.size());
}
template <typename T, std::size_t N>
reloco::span<const T> cspan_of(const reloco::array<T, N> &a RELOCO_LIFETIMEBOUND) noexcept {
  return reloco::span<const T>(a.data(), a.size());
}

/** The hart the drivers run on, switchable by the tests. */
std::atomic<std::uint32_t> current_hart{0};
struct test_hart {
  static std::uint32_t current() noexcept { return current_hart; }
};

struct no_sync {
  static void before_ipi() noexcept {}
  static void after_csr() noexcept {}
};

std::atomic<int> handled_id{-1};
void on_irq(const irq_source &s) noexcept { handled_id = static_cast<int>(s.irq()); }

// ============================================================================
// A PLIC model: 40 sources, 3 priority bits, contexts 0/1 = hart 0 M/S, 2/3 = hart 1 M/S
// ============================================================================

struct fake_plic {
  static constexpr std::uint32_t sources = 40;
  static constexpr std::uint32_t contexts = 4;
  reloco::array<std::uint32_t, 1024> prio{};
  std::uint64_t pending = 0;
  std::uint64_t asserted = 0;
  std::uint64_t claimed = 0;
  reloco::array<std::uint64_t, contexts> enable{};
  reloco::array<std::uint32_t, contexts> threshold{};
  value_log completes;

  static constexpr std::uint64_t implemented = ((std::uint64_t{1} << (sources + 1)) - 1) & ~std::uint64_t{1};

  void raise(std::uint32_t id) noexcept {
    asserted |= bit(id);
    if ((claimed & bit(id)) == 0)
      pending |= bit(id);
  }
  void lower(std::uint32_t id) noexcept { asserted &= ~bit(id); }

  std::uint32_t claim(std::uint32_t ctx) noexcept {
    std::uint32_t best = 0;
    std::uint32_t best_prio = 0;
    for (std::uint32_t id = 1; id <= sources; ++id)
      if ((pending & enable[ctx] & bit(id)) != 0 && prio[id] > threshold[ctx] && prio[id] > best_prio) {
        best = id;
        best_prio = prio[id];
      }
    if (best != 0) {
      pending &= ~bit(best);
      claimed |= bit(best);
    }
    return best;
  }
  void complete(std::uint32_t ctx, std::uint32_t id) noexcept {
    if (id > 63 || (enable[ctx] & bit(id)) == 0)
      return; // Ignored, as the specification says.
    claimed &= ~bit(id);
    completes.add(id);
    if ((asserted & bit(id)) != 0)
      pending |= bit(id);
  }

  std::uint32_t read32(std::uint64_t a) noexcept {
    if (a < 0x1000) {
      const auto id = static_cast<std::uint32_t>(a / 4);
      return id >= 1 && id <= sources ? prio[id] : 0;
    }
    if (a >= 0x1000 && a < 0x1008)
      return static_cast<std::uint32_t>(pending >> ((a - 0x1000) * 8));
    if (a >= 0x1008 && a < 0x2000)
      return 0;
    if (a >= 0x2000 && a < 0x2000 + 0x80 * contexts) {
      const std::uint64_t ctx = (a - 0x2000) / 0x80;
      const std::uint64_t w = ((a - 0x2000) % 0x80) / 4;
      return w < 2 ? static_cast<std::uint32_t>(enable[ctx] >> (w * 32)) : 0;
    }
    if (a >= 0x20'0000 && a < 0x20'0000 + 0x1000 * contexts) {
      const auto ctx = static_cast<std::uint32_t>((a - 0x20'0000) / 0x1000);
      const std::uint64_t reg = a % 0x1000;
      if (reg == 0)
        return threshold[ctx];
      if (reg == 4)
        return claim(ctx);
    }
    return 0;
  }
  void write32(std::uint64_t a, std::uint32_t v) noexcept {
    if (a < 0x1000) {
      const auto id = static_cast<std::uint32_t>(a / 4);
      if (id >= 1 && id <= sources)
        prio[id] = v & 7;
      return;
    }
    if (a >= 0x2000 && a < 0x2000 + 0x80 * contexts) {
      const std::uint64_t ctx = (a - 0x2000) / 0x80;
      const std::uint64_t w = ((a - 0x2000) % 0x80) / 4;
      if (w < 2) {
        const std::uint64_t shift = w * 32;
        enable[ctx] =
            ((enable[ctx] & ~(std::uint64_t{0xFFFF'FFFFu} << shift)) | (std::uint64_t{v} << shift)) & implemented;
      }
      return;
    }
    if (a >= 0x20'0000 && a < 0x20'0000 + 0x1000 * contexts) {
      const auto ctx = static_cast<std::uint32_t>((a - 0x20'0000) / 0x1000);
      const std::uint64_t reg = a % 0x1000;
      if (reg == 0)
        threshold[ctx] = v & 7;
      else if (reg == 4)
        complete(ctx, v);
    }
  }
};

// ============================================================================
// An IMSIC model: one interrupt file per hart, 63 identities (Xlen-bit eip/eie registers)
// ============================================================================

struct imsic_state {
  static constexpr std::uint32_t ids = 63;
  std::uint64_t eidelivery = 0;
  std::uint64_t eithreshold = 0;
  std::uint64_t eip = 0; // Bit per identity (63 fit in one word).
  std::uint64_t eie = 0;
  bool bad_select = false;

  static constexpr std::uint64_t implemented = ~std::uint64_t{1};
  [[nodiscard]] bool deliverable() const noexcept { return claimable() != 0; }
  [[nodiscard]] std::uint32_t claimable() const noexcept {
    if (eidelivery != 1)
      return 0;
    for (std::uint32_t id = 1; id <= ids; ++id)
      if ((eip & eie & bit(id)) != 0 && (eithreshold == 0 || id < eithreshold))
        return id;
    return 0;
  }
};

/** The indirect CSRs of an interrupt file, for an @p Xlen-bit hart. */
template <unsigned Xlen> class fake_imsic_csr {
public:
  static constexpr unsigned xlen = Xlen;
  explicit fake_imsic_csr(imsic_state *s RELOCO_LIFETIMEBOUND = nullptr) noexcept : s_(s) {}

  std::uint64_t read(std::uint32_t sel) const noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") {
      std::uint64_t *r = reg(sel);
      if (r == nullptr)
        return sel == 0x70 ? s_->eidelivery : sel == 0x72 ? s_->eithreshold : 0;
      return part(*r, sel);
    }
  }
  void write(std::uint32_t sel, std::uint64_t v) const noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") {
      if (sel == 0x70) {
        s_->eidelivery = v & 1;
        return;
      }
      if (sel == 0x72) {
        s_->eithreshold = v & 0x7FF;
        return;
      }
      if (std::uint64_t *r = reg(sel))
        put(*r, sel, v);
    }
  }
  void set(std::uint32_t sel, std::uint64_t v) const noexcept { write(sel, read(sel) | v); }
  void clear(std::uint32_t sel, std::uint64_t v) const noexcept { write(sel, read(sel) & ~v); }
  std::uint32_t claim() const noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") {
      const std::uint32_t id = s_->claimable();
      s_->eip &= ~bit(id);
      return (id << 16) | id;
    }
  }

private:
  /** The model's word behind selector @p sel (identities 0..63 only), or null. */
  std::uint64_t *reg(std::uint32_t sel) const noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") {
      const bool eip = sel >= 0x80 && sel < 0xC0;
      const bool eie = sel >= 0xC0 && sel < 0x100;
      if (!eip && !eie)
        return nullptr;
      const std::uint32_t index = sel - (eip ? 0x80u : 0xC0u);
      if (Xlen == 64 && (index & 1) != 0) {
        s_->bad_select = true; // RV64 has no odd-numbered eip/eie registers.
        return nullptr;
      }
      if (index > (Xlen == 64 ? 0u : 1u))
        return nullptr; // Past the 63 identities: read-only zero.
      return eip ? &s_->eip : &s_->eie;
    }
  }
  static std::uint64_t part(std::uint64_t word, std::uint32_t sel) noexcept {
    if (Xlen == 64)
      return word;
    return (sel & 1) != 0 ? word >> 32 : word & 0xFFFF'FFFFu;
  }
  static void put(std::uint64_t &word, std::uint32_t sel, std::uint64_t v) noexcept {
    if (Xlen == 64) {
      word = v & imsic_state::implemented;
    } else if ((sel & 1) != 0) {
      word = (word & 0xFFFF'FFFFu) | ((v & 0xFFFF'FFFFu) << 32);
    } else {
      word = ((word & ~std::uint64_t{0xFFFF'FFFFu}) | (v & 0xFFFF'FFFFu)) & imsic_state::implemented;
    }
  }

  imsic_state *s_;
};

/** Two harts' interrupt files in memory (hart 0's backed by @p files[0]); every write logged. */
struct fake_imsic_files {
  reloco::array<imsic_state *, 2> files{};
  value_log addresses;
  value_log values;

  std::uint32_t read32(std::uint64_t) noexcept { return 0; }
  void write32(std::uint64_t a, std::uint32_t v) noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") {
      addresses.add(a);
      values.add(v);
      const std::uint64_t hart = a / 0x1000;
      if (a % 0x1000 == 0 && hart < files.size() && files[hart] != nullptr && v >= 1 && v <= imsic_state::ids)
        files[hart]->eip |= bit(v);
    }
  }
};

// ============================================================================
// An APLIC model: 32 sources, 3 IPRIO bits, a child domain, both delivery modes, two IDCs
// ============================================================================

struct fake_aplic {
  static constexpr std::uint32_t sources = 32;
  std::uint32_t domaincfg = 0x8000'0000u;
  reloco::array<std::uint32_t, sources + 1> sourcecfg{};
  reloco::array<std::uint32_t, sources + 1> target{};
  std::uint64_t ie = 0;
  std::uint64_t ip = 0;
  std::uint64_t asserted = 0;
  reloco::array<std::uint32_t, 4> msiaddr{};
  reloco::array<std::uint32_t, 2> idelivery{};
  reloco::array<std::uint32_t, 2> ithreshold{};
  value_log setipnum;
  value_log msis;               // (hart index << 16) | eiid
  imsic_state *imsic = nullptr; // Hart index 0's file, for MSIs.

  [[nodiscard]] std::uint32_t sm(std::uint32_t s) const noexcept {
    return (sourcecfg[s] & (1u << 10)) != 0 ? 0 : sourcecfg[s] & 7;
  }
  [[nodiscard]] bool active(std::uint32_t s) const noexcept { return s >= 1 && s <= sources && sm(s) != 0; }
  [[nodiscard]] bool msi() const noexcept { return (domaincfg & 4) != 0; }
  [[nodiscard]] bool is_level(std::uint32_t s) const noexcept { return sm(s) == 6 || sm(s) == 7; }

  void raise(std::uint32_t s) noexcept {
    asserted |= bit(s);
    if (active(s))
      ip |= bit(s);
    deliver();
  }
  void lower(std::uint32_t s) noexcept {
    asserted &= ~bit(s);
    if (is_level(s))
      ip &= ~bit(s);
  }
  void set_pending(std::uint32_t s) noexcept {
    setipnum.add(s);
    if (!active(s) || (is_level(s) && (asserted & bit(s)) == 0))
      return;
    ip |= bit(s);
  }
  void deliver() noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") {
      if (!msi() || (domaincfg & 0x100) == 0)
        return;
      for (std::uint32_t s = 1; s <= sources; ++s)
        if ((ip & ie & bit(s)) != 0) {
          ip &= ~bit(s);
          const std::uint32_t hart_index = target[s] >> 18;
          const std::uint32_t eiid = target[s] & 0x7FF;
          msis.add((std::uint64_t{hart_index} << 16) | eiid);
          if (hart_index == 0 && imsic != nullptr && eiid <= imsic_state::ids)
            imsic->eip |= bit(eiid);
        }
    }
  }
  std::uint32_t claimi(std::uint32_t idc) noexcept {
    std::uint32_t best = 0;
    std::uint32_t best_prio = 256;
    for (std::uint32_t s = 1; s <= sources; ++s) {
      const std::uint32_t iprio = target[s] & 0xFF;
      if ((ip & ie & bit(s)) != 0 && (target[s] >> 18) == idc && iprio < best_prio &&
          (ithreshold[idc] == 0 || iprio < ithreshold[idc])) {
        best = s;
        best_prio = iprio;
      }
    }
    if (best == 0)
      return 0;
    ip &= ~bit(best);
    if (is_level(best) && (asserted & bit(best)) != 0)
      ip |= bit(best); // Direct mode: a level source's pending bit follows its input.
    return (best << 16) | best_prio;
  }

  std::uint32_t read32(std::uint64_t a) noexcept {
    if (a == 0)
      return domaincfg;
    if (a >= 0x4 && a < 0x4 + 4 * sources)
      return sourcecfg[static_cast<std::size_t>((a - 4) / 4 + 1)];
    if (a >= 0x1BC0 && a < 0x1BD0)
      return msiaddr[static_cast<std::size_t>((a - 0x1BC0) / 4)];
    if (a == 0x1C00 || a == 0x1C04)
      return static_cast<std::uint32_t>(ip >> ((a - 0x1C00) * 8));
    if (a == 0x1D00 || a == 0x1D04)
      return static_cast<std::uint32_t>(asserted >> ((a - 0x1D00) * 8));
    if (a == 0x1E00 || a == 0x1E04)
      return static_cast<std::uint32_t>(ie >> ((a - 0x1E00) * 8));
    if (a >= 0x3004 && a < 0x3004 + 4 * sources)
      return target[static_cast<std::size_t>((a - 0x3004) / 4 + 1)];
    if (a >= 0x4000 && a < 0x4040) {
      const auto idc = static_cast<std::uint32_t>((a - 0x4000) / 32);
      switch ((a - 0x4000) % 32) {
      case 0x00:
        return idelivery[idc];
      case 0x08:
        return ithreshold[idc];
      case 0x1C:
        return claimi(idc);
      default:
        return 0;
      }
    }
    return 0;
  }
  void write32(std::uint64_t a, std::uint32_t v) noexcept {
    write(a, v);
    deliver();
  }
  void write(std::uint64_t a, std::uint32_t v) noexcept {
    if (a == 0) {
      domaincfg = 0x8000'0000u | (v & 0x104);
      return;
    }
    if (a >= 0x4 && a < 0x4 + 4 * sources) {
      const auto s = static_cast<std::uint32_t>((a - 4) / 4 + 1);
      if ((v & (1u << 10)) != 0) {
        sourcecfg[s] = (v & 0x3FF) == 0 ? (1u << 10) : 0; // One child, index 0: another reads back D = 0.
      } else {
        const std::uint32_t mode = v & 7;
        sourcecfg[s] = mode == 2 || mode == 3 ? 0 : mode;
      }
      if (!active(s)) {
        target[s] = 0;
        ie &= ~bit(s);
        ip &= ~bit(s);
      }
      return;
    }
    if (a >= 0x1BC0 && a < 0x1BD0) {
      if ((msiaddr[1] & 0x8000'0000u) == 0)
        msiaddr[static_cast<std::size_t>((a - 0x1BC0) / 4)] = v;
      return;
    }
    const std::uint64_t active_mask = active_bits();
    if (a == 0x1C00 || a == 0x1C04) {
      ip |= (std::uint64_t{v} << ((a - 0x1C00) * 8)) & active_mask;
      return;
    }
    if (a == 0x1CDC)
      return set_pending(v);
    if (a == 0x1D00 || a == 0x1D04) {
      ip &= ~(std::uint64_t{v} << ((a - 0x1D00) * 8));
      return;
    }
    if (a == 0x1DDC) {
      ip &= ~bit(v & 63);
      return;
    }
    if (a == 0x1E00 || a == 0x1E04) {
      ie |= (std::uint64_t{v} << ((a - 0x1E00) * 8)) & active_mask;
      return;
    }
    if (a == 0x1EDC) {
      ie |= bit(v & 63) & active_mask;
      return;
    }
    if (a == 0x1F00 || a == 0x1F04) {
      ie &= ~(std::uint64_t{v} << ((a - 0x1F00) * 8));
      return;
    }
    if (a == 0x1FDC) {
      ie &= ~bit(v & 63);
      return;
    }
    if (a >= 0x3004 && a < 0x3004 + 4 * sources) {
      const auto s = static_cast<std::uint32_t>((a - 0x3004) / 4 + 1);
      if (!active(s))
        return;
      if (msi()) {
        target[s] = v & 0xFFFF'F7FFu;
      } else {
        const std::uint32_t iprio = v & 7;
        target[s] = (v & 0xFFFC'0000u) | (iprio == 0 ? 1 : iprio);
      }
      return;
    }
    if (a >= 0x4000 && a < 0x4040) {
      const auto idc = static_cast<std::uint32_t>((a - 0x4000) / 32);
      if ((a - 0x4000) % 32 == 0)
        idelivery[idc] = v & 1;
      else if ((a - 0x4000) % 32 == 8)
        ithreshold[idc] = v & 7;
    }
  }
  [[nodiscard]] std::uint64_t active_bits() const noexcept {
    std::uint64_t m = 0;
    for (std::uint32_t s = 1; s <= sources; ++s)
      if (active(s))
        m |= bit(s);
    return m;
  }
};

template <typename Fake> struct fake_space_traits {
  static reloco::result<std::uint8_t> read8(Fake &, std::uint64_t) noexcept {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  static reloco::result<std::uint16_t> read16(Fake &, std::uint64_t) noexcept {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  static reloco::result<std::uint32_t> read32(Fake &f, std::uint64_t a) noexcept { return f.read32(a); }
  static reloco::result<std::uint64_t> read64(Fake &, std::uint64_t) noexcept {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  static reloco::result<void> write8(Fake &, std::uint64_t, std::uint8_t) noexcept {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  static reloco::result<void> write16(Fake &, std::uint64_t, std::uint16_t) noexcept {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  static reloco::result<void> write32(Fake &f, std::uint64_t a, std::uint32_t v) noexcept {
    f.write32(a, v);
    return {};
  }
  static reloco::result<void> write64(Fake &, std::uint64_t, std::uint64_t) noexcept {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
};

} // namespace

template <> struct structo::io_space_traits<fake_plic> : fake_space_traits<fake_plic> {};
template <> struct structo::io_space_traits<fake_aplic> : fake_space_traits<fake_aplic> {};
template <> struct structo::io_space_traits<fake_imsic_files> : fake_space_traits<fake_imsic_files> {};

namespace {

using plic_t = riscv::plic<no_sync, test_hart>;
using aplic_t = riscv::aplic<no_sync, test_hart>;
using imsic_t = riscv::imsic<fake_imsic_csr<64>, no_sync, test_hart>;
using imsic32_t = riscv::imsic<fake_imsic_csr<32>, no_sync, test_hart>;

struct RiscvIrqTest : ::testing::Test {
  void SetUp() override {
    current_hart = 0;
    handled_id = -1;
  }
};

TEST_F(RiscvIrqTest, DecodesDevicetreeSpecifiers) {
  const reloco::array<std::uint32_t, 1> plic_cells = {10};
  auto p = irq::decode_fdt(reloco::span<const std::uint32_t>(plic_cells));
  ASSERT_TRUE(p);
  EXPECT_EQ(p->id, 10u);
  EXPECT_EQ(p->trigger.trigger, irq_trigger::conform);
  const reloco::array<std::uint32_t, 2> aplic_cells = {7, 2};
  auto a = irq::decode_fdt(reloco::span<const std::uint32_t>(aplic_cells));
  ASSERT_TRUE(a);
  EXPECT_EQ(a->trigger.trigger, irq_trigger::edge);
  EXPECT_EQ(a->trigger.polarity, irq_polarity::active_low);
  const reloco::array<std::uint32_t, 1> zero = {0};
  EXPECT_FALSE(irq::decode_fdt(reloco::span<const std::uint32_t>(zero)));
  const reloco::array<std::uint32_t, 2> bad_type = {3, 3};
  EXPECT_FALSE(irq::decode_fdt(reloco::span<const std::uint32_t>(bad_type)));
}

// ============================================================================
// PLIC
// ============================================================================

struct PlicTest : RiscvIrqTest {
  fake_plic hw;
  structo::io_space_ref<structo::device_io_space> regs{hw};
  const test_cell<plic_t> drv{regs, 0u};
  const test_cell<reloco::array<irq::line, 64>> lines{};
  const reloco::array<riscv::plic_context, 4> contexts{{{0, irq::privilege::machine},
                                                        {0, irq::privilege::supervisor},
                                                        {1, irq::privilege::machine},
                                                        {1, irq::privilege::supervisor}}};

  reloco::result<void> init(irq::privilege at = irq::privilege::supervisor) {
    riscv::plic_config cfg;
    cfg.level = at;
    return drv->try_init(cfg, {span_of(*lines), cspan_of(contexts)}, 63);
  }
};

TEST_F(PlicTest, ProbeFindsSourcesAndPriorityBits) {
  hw.prio[5] = 3;
  auto info = drv->probe(63);
  ASSERT_TRUE(info);
  EXPECT_EQ(info->sources, 40u);
  EXPECT_EQ(info->max_priority, 7u);
  EXPECT_EQ(hw.prio[5], 3u); // Put back.
  auto bounded = drv->probe(20);
  ASSERT_TRUE(bounded);
  EXPECT_EQ(bounded->sources, 20u);
}

TEST_F(PlicTest, InitTouchesOnlyItsOwnLevel) {
  hw.prio[3] = 5;
  hw.enable[0] = bit(3); // Hart 0's machine-level context: not the driver's.
  hw.enable[1] = bit(4);
  hw.enable[3] = bit(5);
  hw.threshold[1] = 2;
  ASSERT_TRUE(init());
  EXPECT_EQ(hw.prio[3], 0u);
  EXPECT_EQ(hw.enable[0], bit(3));
  EXPECT_EQ(hw.enable[1], 0u);
  EXPECT_EQ(hw.enable[3], 0u);
  EXPECT_EQ(hw.threshold[1], 0u);
  auto ctx = drv->context_of(1);
  ASSERT_TRUE(ctx);
  EXPECT_EQ(*ctx, 3u);
}

TEST_F(PlicTest, ClaimsHandlesAndCompletes) {
  ASSERT_TRUE(init());
  irqc_ref pic(*drv);
  const reloco::array<std::uint32_t, 1> cells = {10};
  auto data = irq_map_data::try_from_fdt(reloco::span<const std::uint32_t>(cells));
  ASSERT_TRUE(data);
  auto src = pic.map_intr(*data);
  ASSERT_TRUE(src);
  ASSERT_TRUE(pic.setup_intr(*src, level, on_irq));
  EXPECT_EQ(hw.prio[10], 1u);
  EXPECT_EQ(hw.enable[1], bit(10));
  hw.raise(10);
  hw.lower(10); // The handler would quiet the device; here it is already quiet.
  const irq::dispatch_result r = drv->dispatch();
  EXPECT_EQ(r.handled, 1u);
  EXPECT_EQ(handled_id, 10);
  ASSERT_EQ(hw.completes.count, 1u);
  EXPECT_EQ(hw.completes.values[0], 10u);
  auto caps = pic.capabilities();
  ASSERT_TRUE(caps);
  EXPECT_EQ(caps->max_sources, 40u);
  EXPECT_FALSE(caps->supports_ipi);
}

TEST_F(PlicTest, PriorityAndThresholdDecideTheOrder) {
  ASSERT_TRUE(init());
  irqc_ref pic(*drv);
  for (std::uint32_t id : {3u, 4u}) {
    auto s = pic.map_intr(irq_map_data::from_gsi(id));
    ASSERT_TRUE(s);
    ASSERT_TRUE(pic.setup_intr(*s, level, on_irq));
  }
  ASSERT_TRUE(drv->set_priority(4, 6));
  ASSERT_TRUE(drv->set_threshold(2));
  hw.raise(3);
  hw.raise(4);
  auto first = drv->claim_next();
  ASSERT_TRUE(first);
  EXPECT_EQ(*first, 4u); // Priority 6 over 1...
  auto second = drv->claim_next();
  ASSERT_TRUE(second);
  EXPECT_EQ(*second, 0u); // ... and 1 is not above the threshold.
  EXPECT_EQ(drv->set_priority(4, 8).error(), reloco::error::out_of_range);
}

TEST_F(PlicTest, TargetMovesTheEnableToAnotherHart) {
  ASSERT_TRUE(init());
  irqc_ref pic(*drv);
  auto src = pic.map_intr(irq_map_data::from_gsi(12));
  ASSERT_TRUE(src);
  ASSERT_TRUE(pic.setup_intr(*src, level, on_irq));
  ASSERT_TRUE(pic.assign_cpu(*src, 1));
  EXPECT_EQ(hw.enable[1], 0u);
  EXPECT_EQ(hw.enable[3], bit(12));
  EXPECT_EQ(src->get().target_cpu(), 1u);
  EXPECT_EQ(pic.assign_cpu(*src, 7).error(), reloco::error::not_found);
}

TEST_F(PlicTest, AnInterruptWithNoHandlerIsMaskedAndCompleted) {
  ASSERT_TRUE(init());
  ASSERT_TRUE(drv->set_priority(9, 1));
  ASSERT_TRUE(drv->set_enabled(9, true));
  hw.raise(9); // Stays asserted: without the mask dispatch would never return.
  const irq::dispatch_result r = drv->dispatch();
  EXPECT_EQ(r.unhandled, 1u);
  EXPECT_EQ(hw.enable[1], 0u);
  EXPECT_EQ(hw.completes.count, 1u);
}

plic_t *deferring_plic = nullptr;
void defer_plic(const irq_source &s) noexcept {
  RELOCO_UNSAFE("only this thread uses the global, which names the fixture's driver or model") {
    on_irq(s);
    deferring_plic->defer_to_thread();
  }
}

TEST_F(PlicTest, DeferredInterruptStaysClaimedUntilCompleted) {
  RELOCO_UNSAFE("only this thread uses the global, which names the fixture's driver or model") {
    ASSERT_TRUE(init());
    deferring_plic = &*drv;
    irqc_ref pic(*drv);
    auto src = pic.map_intr(irq_map_data::from_gsi(10));
    ASSERT_TRUE(src);
    ASSERT_TRUE(pic.setup_intr(*src, level, defer_plic));
    hw.raise(10);
    EXPECT_EQ(drv->dispatch().handled, 1u);
    EXPECT_EQ(hw.completes.count, 0u);
    EXPECT_EQ(drv->dispatch().handled, 0u); // Still asserted, but claimed: not forwarded again.
    hw.lower(10);                           // The thread quiets the device...
    ASSERT_TRUE(pic.post_ithread(*src));    // ... and completes it.
    EXPECT_EQ(hw.completes.last(), 10u);
    EXPECT_EQ(hw.enable[1], bit(10));
    ASSERT_TRUE(pic.pre_ithread(*src)); // A caller's own loop masks instead.
    EXPECT_EQ(hw.enable[1], 0u);
    ASSERT_TRUE(drv->complete_deferred(10, false)); // Disabled meanwhile: completed, stays masked.
    EXPECT_EQ(hw.enable[1], 0u);
  }
}

TEST_F(PlicTest, ContextsSurvivePowerLoss) {
  ASSERT_TRUE(init());
  irqc_ref pic(*drv);
  auto src = pic.map_intr(irq_map_data::from_gsi(33));
  ASSERT_TRUE(src);
  ASSERT_TRUE(pic.setup_intr(*src, level, on_irq));
  ASSERT_TRUE(drv->set_priority(33, 5));
  ASSERT_TRUE(drv->set_threshold(1));
  EXPECT_EQ(drv->context_words(), 40u + 2 * 3);
  EXPECT_EQ(drv->hart_context_words(), 3u);
  reloco::array<std::uint32_t, 46> all{};
  reloco::array<std::uint32_t, 3> hart{};
  ASSERT_TRUE(drv->save(span_of(all)));
  ASSERT_TRUE(drv->save_hart(span_of(hart)));
  ASSERT_TRUE(drv->try_disable_hart());
  EXPECT_EQ(hw.threshold[1], 7u);
  hw = fake_plic{};
  ASSERT_TRUE(drv->restore(cspan_of(all)));
  EXPECT_EQ(hw.prio[33], 5u);
  EXPECT_EQ(hw.enable[1], bit(33));
  EXPECT_EQ(hw.threshold[1], 1u);
  hw.enable[1] = 0;
  ASSERT_TRUE(drv->restore_hart(cspan_of(hart)));
  EXPECT_EQ(hw.enable[1], bit(33));
  reloco::array<std::uint32_t, 10> small{};
  EXPECT_EQ(drv->save(span_of(small)).error(), reloco::error::capacity_exceeded);
}

TEST_F(PlicTest, RefusesWhatThePlicCannotDo) {
  ASSERT_TRUE(init());
  EXPECT_EQ(drv->set_pending(3, true).error(), reloco::error::unsupported_operation);
  EXPECT_EQ(drv->set_trigger(3, {irq_trigger::level, irq_polarity::active_low}).error(),
            reloco::error::invalid_argument);
  EXPECT_EQ(drv->set_enabled(41, true).error(), reloco::error::out_of_range);
  irqc_ref pic(*drv);
  EXPECT_EQ(pic.map_intr(irq_map_data::from_msi(1)).error(), reloco::error::unsupported_operation);
  current_hart = 5; // No context for this hart.
  EXPECT_EQ(drv->claim_next().error(), reloco::error::not_found);
}

TEST_F(PlicTest, MachineLevelUsesTheMachineContexts) {
  ASSERT_TRUE(init(irq::privilege::machine));
  ASSERT_TRUE(drv->set_priority(2, 1));
  ASSERT_TRUE(drv->set_enabled(2, true));
  EXPECT_EQ(hw.enable[0], bit(2));
  EXPECT_EQ(hw.enable[1], 0u);
}

// ============================================================================
// APLIC
// ============================================================================

struct AplicTest : RiscvIrqTest {
  fake_aplic hw;
  structo::io_space_ref<structo::device_io_space> regs{hw};
  const test_cell<aplic_t> drv{regs, 0u};
  const test_cell<reloco::array<irq::line, 64>> lines{};
  const reloco::array<riscv::aplic_hart, 2> harts{{{0, 0}, {1, 1}}};

  reloco::result<void> init(const riscv::aplic_config &cfg = {}) {
    return drv->try_init(cfg, {span_of(*lines), cspan_of(harts)}, 63);
  }
};

TEST_F(AplicTest, ProbeFindsSourcesModesAndPriorityBits) {
  hw.sourcecfg[4] = 6;
  auto info = drv->probe(63);
  ASSERT_TRUE(info);
  EXPECT_EQ(info->sources, 32u);
  EXPECT_EQ(info->max_iprio, 7u);
  EXPECT_TRUE(info->direct);
  EXPECT_TRUE(info->msi);
  EXPECT_FALSE(info->msi_addresses_locked);
  EXPECT_EQ(hw.sourcecfg[4], 6u);
  EXPECT_EQ(hw.sourcecfg[5], 0u);
}

fake_aplic *quieted = nullptr;
/** A handler that quiets its device, as a real one does. */
void on_irq_quiet(const irq_source &s) noexcept {
  RELOCO_UNSAFE("only this thread uses the global, which names the fixture's driver or model") {
    on_irq(s);
    quieted->lower(s.irq());
  }
}

TEST_F(AplicTest, DirectModeDeliversThroughTheIdc) {
  RELOCO_UNSAFE("only this thread uses the global, which names the fixture's driver or model") {
    quieted = &hw;
    ASSERT_TRUE(init());
    EXPECT_EQ(hw.domaincfg & 0x104, 0x100u);
    EXPECT_EQ(hw.idelivery[0], 1u);
    irqc_ref pic(*drv);
    const reloco::array<std::uint32_t, 2> cells = {10, 4};
    auto data = irq_map_data::try_from_fdt(reloco::span<const std::uint32_t>(cells));
    ASSERT_TRUE(data);
    auto src = pic.map_intr(*data);
    ASSERT_TRUE(src);
    ASSERT_TRUE(pic.setup_intr(*src, level, on_irq_quiet));
    EXPECT_EQ(hw.sourcecfg[10], 6u);
    EXPECT_EQ(hw.target[10], 1u); // Hart index 0, IPRIO 1.
    EXPECT_EQ(hw.ie, bit(10));
    hw.raise(10);
    EXPECT_EQ(drv->dispatch().handled, 1u);
    EXPECT_EQ(handled_id, 10);
  }
}

TEST_F(AplicTest, EdgeSourcesCanBePendedAndTakeEveryPolarity) {
  ASSERT_TRUE(init());
  irqc_ref pic(*drv);
  auto src = pic.map_intr(irq_map_data::from_gsi(20));
  ASSERT_TRUE(src);
  ASSERT_TRUE(pic.setup_intr(*src, {irq_trigger::edge, irq_polarity::active_low}, on_irq));
  EXPECT_EQ(hw.sourcecfg[20], 5u);
  ASSERT_TRUE(drv->set_priority(20, 3));
  ASSERT_TRUE(drv->set_pending(20, true));
  auto pending = drv->pending(20);
  ASSERT_TRUE(pending);
  EXPECT_TRUE(*pending);
  EXPECT_EQ(drv->dispatch().handled, 1u);
  EXPECT_EQ(handled_id, 20);
  EXPECT_EQ(drv->set_priority(20, 9).error(), reloco::error::out_of_range);
  EXPECT_EQ(drv->set_trigger(21, {}).error(), reloco::error::invalid_argument); // Inactive: needs a trigger.
}

TEST_F(AplicTest, RoutesToTheOtherHartsIdc) {
  ASSERT_TRUE(init());
  irqc_ref pic(*drv);
  auto src = pic.map_intr(irq_map_data::from_gsi(11));
  ASSERT_TRUE(src);
  ASSERT_TRUE(pic.setup_intr(*src, edge, on_irq));
  ASSERT_TRUE(pic.assign_cpu(*src, 1));
  EXPECT_EQ(hw.target[11] >> 18, 1u);
  ASSERT_TRUE(drv->set_pending(11, true));
  EXPECT_EQ(drv->dispatch().handled, 0u); // Hart 0 does not get it...
  current_hart = 1;
  ASSERT_TRUE(drv->try_init_hart());
  EXPECT_EQ(drv->dispatch().handled, 1u); // ... hart 1 does.
}

TEST_F(AplicTest, DelegationHandsSourcesToTheChild) {
  ASSERT_TRUE(init());
  irqc_ref pic(*drv);
  auto src = pic.map_intr(irq_map_data::from_gsi(7));
  ASSERT_TRUE(src);
  ASSERT_TRUE(pic.setup_intr(*src, level, on_irq));
  ASSERT_TRUE(pic.assign_security_domain(*src, irq_security_domain{1}));
  EXPECT_EQ(hw.sourcecfg[7], 1u << 10);
  EXPECT_EQ(src->get().security_domain().value(), 1u);
  auto child = drv->delegated(7);
  ASSERT_TRUE(child);
  ASSERT_TRUE(child->has_value());
  EXPECT_EQ(**child, 0u);
  EXPECT_EQ(drv->set_enabled(7, true).error(), reloco::error::permission_denied);
  EXPECT_EQ(drv->delegate(8, 3).error(), reloco::error::not_found); // No child 3.
  ASSERT_TRUE(pic.assign_security_domain(*src, irq_security_domain{}));
  EXPECT_EQ(hw.sourcecfg[7], 0u);
  ASSERT_TRUE(pic.setup_intr(*src, level, on_irq));
}

aplic_t *deferring_aplic = nullptr;
void defer_aplic(const irq_source &s) noexcept {
  RELOCO_UNSAFE("only this thread uses the global, which names the fixture's driver or model") {
    on_irq(s);
    deferring_aplic->defer_to_thread();
  }
}

TEST_F(AplicTest, DeferredSourceIsMaskedUntilItsThreadIsDone) {
  RELOCO_UNSAFE("only this thread uses the global, which names the fixture's driver or model") {
    ASSERT_TRUE(init());
    deferring_aplic = &*drv;
    irqc_ref pic(*drv);
    auto src = pic.map_intr(irq_map_data::from_gsi(10));
    ASSERT_TRUE(src);
    ASSERT_TRUE(pic.setup_intr(*src, level, defer_aplic));
    hw.raise(10); // Stays asserted until the thread runs.
    EXPECT_EQ(drv->dispatch().handled, 1u);
    EXPECT_EQ(hw.ie, 0u);
    hw.lower(10);
    ASSERT_TRUE(pic.post_ithread(*src));
    EXPECT_EQ(hw.ie, bit(10));
  }
}

TEST_F(AplicTest, AnInterruptWithNoHandlerIsMasked) {
  ASSERT_TRUE(init());
  ASSERT_TRUE(drv->set_trigger(15, level));
  ASSERT_TRUE(drv->route_to_current(15));
  ASSERT_TRUE(drv->set_enabled(15, true));
  hw.raise(15);
  EXPECT_EQ(drv->dispatch().unhandled, 1u);
  EXPECT_EQ(hw.ie, 0u);
}

TEST_F(AplicTest, DomainAndHartContextsSurvivePowerLoss) {
  RELOCO_UNSAFE("a fake without an IMSIC: its pointer to one stays null") {
    ASSERT_TRUE(init());
    irqc_ref pic(*drv);
    auto src = pic.map_intr(irq_map_data::from_gsi(10));
    ASSERT_TRUE(src);
    ASSERT_TRUE(pic.setup_intr(*src, level, on_irq));
    ASSERT_TRUE(drv->set_priority(10, 4));
    ASSERT_TRUE(drv->delegate(12, 0));
    ASSERT_TRUE(drv->set_threshold(6));
    EXPECT_EQ(drv->context_words(), 1u + 64 + 2);
    reloco::array<std::uint32_t, 67> dom{};
    reloco::array<std::uint32_t, 2> hart{};
    ASSERT_TRUE(drv->save(span_of(dom)));
    ASSERT_TRUE(drv->save_hart(span_of(hart)));
    ASSERT_TRUE(drv->try_disable_hart());
    EXPECT_EQ(hw.idelivery[0], 0u);
    hw = fake_aplic{};
    ASSERT_TRUE(drv->restore(cspan_of(dom)));
    ASSERT_TRUE(drv->restore_hart(cspan_of(hart)));
    EXPECT_EQ(hw.sourcecfg[10], 6u);
    EXPECT_EQ(hw.target[10], 4u);
    EXPECT_EQ(hw.sourcecfg[12], 1u << 10);
    EXPECT_EQ(hw.ie, bit(10));
    EXPECT_EQ(hw.domaincfg & 0x100, 0x100u);
    EXPECT_EQ(hw.idelivery[0], 1u);
    EXPECT_EQ(hw.ithreshold[0], 6u);
  }
}

// ============================================================================
// APLIC in MSI mode, into an IMSIC
// ============================================================================

struct AplicMsiTest : AplicTest {
  imsic_state file;
  fake_imsic_files files;
  structo::io_space_ref<structo::device_io_space> file_regs{files};
  const test_cell<imsic_t> imsic{file_regs, fake_imsic_csr<64>(&file), 0x2800'0000u};
  const test_cell<reloco::array<irq::line, 64>> imsic_lines{};
  const reloco::array<riscv::imsic_hart, 2> imsic_harts{{{0, 0x0}, {1, 0x1000}}};

  void SetUp() override {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") {
      AplicTest::SetUp();
      hw.imsic = &file;
      files.files[0] = &file;
      ASSERT_TRUE(imsic->try_init({}, {span_of(*imsic_lines), cspan_of(imsic_harts)}));
      riscv::aplic_config cfg;
      cfg.delivery = riscv::aplic_delivery::msi;
      cfg.eiid_base = 16;
      cfg.program_msi_addresses = true;
      cfg.msi_addresses.machine_base = 0x2400'0000;
      cfg.msi_addresses.supervisor_base = 0x2800'0000;
      cfg.msi_addresses.lhxw = 1;
      ASSERT_TRUE(init(cfg));
      ASSERT_TRUE(drv->connect(*imsic));
    }
  }
};

TEST_F(AplicMsiTest, ProgramsTheMsiAddresses) {
  EXPECT_EQ(hw.domaincfg & 0x104, 0x104u);
  EXPECT_EQ(hw.msiaddr[0], 0x24000u);
  EXPECT_EQ(hw.msiaddr[1], 1u << 12);
  EXPECT_EQ(hw.msiaddr[2], 0x28000u);
}

TEST_F(AplicMsiTest, WiredInterruptsArriveAsIdentitiesOfTheImsic) {
  irqc_ref pic(*drv);
  auto src = pic.map_intr(irq_map_data::from_gsi(10));
  ASSERT_TRUE(src);
  ASSERT_TRUE(pic.setup_intr(*src, level, on_irq));
  EXPECT_EQ(hw.target[10], 26u); // Hart index 0, identity 10 + 16.
  EXPECT_NE(file.eie & bit(26), 0u);
  EXPECT_EQ(drv->set_priority(10, 1).error(), reloco::error::unsupported_operation);
  hw.raise(10);
  ASSERT_EQ(hw.msis.count, 1u);
  EXPECT_EQ(hw.msis.values[0], 26u);
  hw.lower(10);
  const irq::dispatch_result r = imsic->dispatch();
  EXPECT_EQ(r.handled, 1u);
  EXPECT_EQ(handled_id, 10);
  EXPECT_EQ(hw.setipnum.last(), 10u); // A level source is pended again in case it is still asserted.
  EXPECT_EQ(hw.msis.count, 1u);       // It was not.
}

TEST_F(AplicMsiTest, NeedsAnImsicWithEnoughIdentities) {
  riscv::aplic_config cfg;
  cfg.delivery = riscv::aplic_delivery::msi;
  cfg.eiid_base = 40; // 40 + 32 > 63
  ASSERT_TRUE(init(cfg));
  EXPECT_EQ(drv->connect(*imsic).error(), reloco::error::out_of_range);
  ASSERT_TRUE(init({}));
  EXPECT_EQ(drv->connect(*imsic).error(), reloco::error::invalid_state);
}

// ============================================================================
// IMSIC
// ============================================================================

template <typename Driver, unsigned Xlen> struct ImsicFixture : RiscvIrqTest {
  imsic_state file;
  fake_imsic_files files;
  structo::io_space_ref<structo::device_io_space> regs{files};
  reloco::array<irq::line, 64> lines;
  const reloco::array<riscv::imsic_hart, 2> harts{{{0, 0x0}, {1, 0x1000}}};
  Driver drv{regs, fake_imsic_csr<Xlen>(&file), 0x2800'0000};

  void SetUp() override {
    RiscvIrqTest::SetUp();
    files.files[0] = &file;
  }
  reloco::result<void> init() { return drv.try_init({}, {span_of(lines), cspan_of(harts)}); }
};
struct ImsicTest : ImsicFixture<imsic_t, 64> {};
struct Imsic32Test : ImsicFixture<imsic32_t, 32> {};

TEST_F(ImsicTest, ProbesAndInitializesTheFile) {
  file.eie = bit(3);
  auto info = drv.probe();
  ASSERT_TRUE(info);
  EXPECT_EQ(info->ids, 63u);
  EXPECT_EQ(file.eie, bit(3));
  ASSERT_TRUE(init());
  EXPECT_EQ(file.eidelivery, 1u);
  EXPECT_EQ(file.eie, 0u);
  EXPECT_FALSE(file.bad_select);
}

TEST_F(Imsic32Test, ProbesTwoRegistersOnRv32) {
  auto info = drv.probe();
  ASSERT_TRUE(info);
  EXPECT_EQ(info->ids, 63u);
  ASSERT_TRUE(init());
  ASSERT_TRUE(drv.set_enabled(40, true));
  EXPECT_EQ(file.eie, bit(40));
  ASSERT_TRUE(drv.set_pending(40, true));
  irqc_ref pic(drv);
  auto src = pic.map_intr(irq_map_data::from_msi(40));
  ASSERT_TRUE(src);
  ASSERT_TRUE(pic.setup_intr(*src, edge, on_irq));
  ASSERT_TRUE(drv.set_pending(40, true));
  EXPECT_EQ(drv.dispatch().handled, 1u);
  EXPECT_EQ(handled_id, 40);
}

TEST_F(ImsicTest, MsisAreHandledInIdentityOrder) {
  ASSERT_TRUE(init());
  irqc_ref pic(drv);
  for (std::uint32_t id : {5u, 9u}) {
    auto s = pic.map_intr(irq_map_data::from_msi(id));
    ASSERT_TRUE(s);
    ASSERT_TRUE(pic.setup_intr(*s, edge, on_irq));
  }
  EXPECT_EQ(file.eie, bit(5) | bit(9));
  ASSERT_TRUE(drv.set_pending(9, true));
  ASSERT_TRUE(drv.set_pending(5, true));
  EXPECT_EQ(drv.dispatch().handled, 2u);
  EXPECT_EQ(handled_id, 9); // 5 first: a lower identity wins.
  ASSERT_TRUE(drv.set_threshold(6));
  ASSERT_TRUE(drv.set_pending(9, true));
  EXPECT_EQ(drv.dispatch().handled, 0u);
  auto s = pic.map_intr(irq_map_data::from_msi(5));
  ASSERT_TRUE(s);
  EXPECT_EQ(pic.setup_intr(*s, level, on_irq).error(), reloco::error::invalid_argument);
}

TEST_F(ImsicTest, IpisAndMsiAddresses) {
  ASSERT_TRUE(init());
  irqc_ref pic(drv);
  auto s = pic.map_intr(irq_map_data::from_gsi(1));
  ASSERT_TRUE(s);
  ASSERT_TRUE(pic.setup_intr(*s, edge, on_irq));
  const std::uint64_t both = 0b11;
  ASSERT_TRUE(pic.send_ipi(reloco::span<const std::uint64_t>(&both, 1), {}, 1));
  ASSERT_EQ(files.addresses.count, 2u);
  EXPECT_EQ(files.addresses.values[0], 0x0u);
  EXPECT_EQ(files.addresses.values[1], 0x1000u);
  EXPECT_EQ(files.values.values[1], 1u);
  EXPECT_EQ(drv.dispatch().handled, 1u); // Hart 0's own copy.
  auto addr = drv.msi_address(1);
  ASSERT_TRUE(addr);
  EXPECT_EQ(*addr, 0x2800'1000u);
  EXPECT_EQ(pic.send_ipi(reloco::span<const std::uint64_t>(&both, 1), irq_security_domain{1}, 1).error(),
            reloco::error::permission_denied);
  EXPECT_EQ(pic.assign_cpu(*s, 1).error(), reloco::error::unsupported_operation);
  auto caps = pic.capabilities();
  ASSERT_TRUE(caps);
  EXPECT_TRUE(caps->supports_ipi);
  EXPECT_TRUE(caps->supports_msi_mapping);
}

imsic_t *deferring_imsic = nullptr;
void defer_imsic(const irq_source &s) noexcept {
  RELOCO_UNSAFE("only this thread uses the global, which names the fixture's driver or model") {
    on_irq(s);
    deferring_imsic->defer_to_thread();
  }
}

TEST_F(ImsicTest, DeferredIdentityKeepsANewMsiPendingUntilDone) {
  RELOCO_UNSAFE("only this thread uses the global, which names the fixture's driver or model") {
    ASSERT_TRUE(init());
    deferring_imsic = &drv;
    irqc_ref pic(drv);
    auto s = pic.map_intr(irq_map_data::from_msi(7));
    ASSERT_TRUE(s);
    ASSERT_TRUE(pic.setup_intr(*s, edge, defer_imsic));
    ASSERT_TRUE(drv.set_pending(7, true));
    EXPECT_EQ(drv.dispatch().handled, 1u);
    EXPECT_EQ(file.eie, 0u);
    ASSERT_TRUE(drv.set_pending(7, true)); // Another MSI meanwhile.
    EXPECT_EQ(drv.dispatch().handled, 0u);
    ASSERT_TRUE(pic.post_ithread(*s));
    EXPECT_EQ(drv.dispatch().handled, 1u);
  }
}

TEST_F(ImsicTest, AnIdentityWithNoHandlerIsMasked) {
  ASSERT_TRUE(init());
  ASSERT_TRUE(drv.set_enabled(12, true));
  ASSERT_TRUE(drv.set_pending(12, true));
  EXPECT_EQ(drv.dispatch().unhandled, 1u);
  EXPECT_EQ(file.eie, 0u);
}

TEST_F(ImsicTest, HartContextKeepsPendingMsis) {
  ASSERT_TRUE(init());
  ASSERT_TRUE(drv.set_enabled(3, true));
  ASSERT_TRUE(drv.set_threshold(30));
  ASSERT_TRUE(drv.set_pending(4, true));
  EXPECT_EQ(drv.hart_context_words(), 2u + 4);
  reloco::array<std::uint32_t, 6> words{};
  ASSERT_TRUE(drv.save_hart(span_of(words)));
  ASSERT_TRUE(drv.try_disable_hart());
  EXPECT_EQ(file.eidelivery, 0u);
  file = imsic_state{};
  file.eip = bit(9); // Arrived while it was down.
  ASSERT_TRUE(drv.restore_hart(cspan_of(words)));
  EXPECT_EQ(file.eidelivery, 1u);
  EXPECT_EQ(file.eithreshold, 30u);
  EXPECT_EQ(file.eie, bit(3));
  EXPECT_EQ(file.eip, bit(4) | bit(9));
}

} // namespace
