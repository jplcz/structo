// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// The GIC drivers against a register file standing in for the GIC: what they program in each world, how they
// acknowledge, end and defer interrupts, route and send SGIs, the extended INTID ranges and redistributor regions,
// LPIs and the ITS command queue, the hypervisor interfaces, suspend/resume and CPU hotplug contexts, and how they
// refuse what a world may not do. examples/baremetal_qemu_virt_gic runs the same drivers on QEMU's GIC models.

#include <gtest/gtest.h>

#include "test_cell.hpp"
#include <reloco/lifetime.hpp>
#include <structo/arch/arm/gicv2.hpp>
#include <structo/arch/arm/gicv2_hyp.hpp>
#include <structo/arch/arm/gicv3.hpp>
#include <structo/arch/arm/gicv3_hyp.hpp>
#include <structo/arch/arm/gicv3_its.hpp>
#include <structo/hw/irqc_ref.hpp>
#include <structo/io_space_ref.hpp>

#include <reloco/array.hpp>
#include <reloco/cell.hpp>

#include <atomic>
#include <cstdint>

namespace {

namespace arm = structo::arch::arm;
namespace gic = structo::arch::arm::gic;
using structo::hw::irq_config;
using structo::hw::irq_map_data;
using structo::hw::irq_polarity;
using structo::hw::irq_security_domain;
using structo::hw::irq_source;
using structo::hw::irq_trigger;
using structo::hw::irqc_ref;

// ============================================================================
// A register file shaped like a GIC
// ============================================================================

constexpr std::uint64_t gicd = 0x0'0000;
constexpr std::uint64_t gicc = 0x1'0000;  // GICv2 CPU interface (GICC_DIR at +0x1000).
constexpr std::uint64_t gich = 0x1'3000;  // GICv2 hypervisor interface.
constexpr std::uint64_t gicr = 0x2'0000;  // Two redistributors, 128 KiB apart.
constexpr std::uint64_t gicr2 = 0x6'0000; // A second region: one more redistributor.
constexpr std::uint64_t gits = 0x8'0000;  // The ITS.
constexpr std::uint64_t space_size = 0xA'0000;

/** A fixed-capacity log of 64-bit values. */
struct value_log {
  reloco::array<std::uint64_t, 64> values{};
  std::size_t count = 0;
  void add(std::uint64_t v) noexcept {
    if (count < values.size())
      values[count++] = v;
  }
};

/** One ITS command as the fake read it from the queue. */
using its_command = reloco::array<std::uint64_t, 4>;

/**
 * Plain storage, except: the set/clear register pairs (enable, pending, active) of the distributor (both INTID
 * ranges) and of each redistributor's SGI frame share one state word; `GICC_IAR` pops a queue and `GICC_EOIR`,
 * `GICC_DIR`, `GICD_SGIR`, `GICR_SETLPIR`/`INVLPIR` are logged; `GICR_WAKER.ChildrenAsleep` follows
 * `ProcessorSleep`; `GICD_ITARGETSR0..7` read back this CPU (interface 0). The ITS is quiescent, keeps the read-only
 * fields of its `GITS_BASER`s, and on a `GITS_CWRITER` write reads the new commands from the queue the test
 * registered (`its_queue`) and catches `GITS_CREADR` up (or stalls, with `its_stall`). `GICH_ELRSR0` reports the
 * list registers whose state is invalid.
 */
struct fake_gic {
  reloco::array<std::uint32_t, space_size / 4> words{};
  reloco::array<std::uint32_t, 16> iar_queue{};
  std::size_t iar_head = 0;
  std::size_t iar_tail = 0;
  value_log eoi;
  value_log dir;
  value_log sgir;
  value_log setlpir;
  value_log invlpir;
  reloco::span<std::uint8_t> its_queue{};
  bool its_stall = false;
  reloco::array<its_command, 32> its_log{};
  std::size_t its_count = 0;

  void preset(std::uint64_t addr, std::uint32_t value) noexcept { words[addr / 4] = value; }
  [[nodiscard]] std::uint32_t at(std::uint64_t addr) const noexcept { return words[addr / 4]; }
  [[nodiscard]] std::uint64_t at64(std::uint64_t addr) const noexcept {
    return (std::uint64_t{at(addr + 4)} << 32) | at(addr);
  }
  void queue_iar(std::uint32_t raw) noexcept { iar_queue[iar_tail++ % iar_queue.size()] = raw; }

  /** For a set/clear register pair member at @p addr: the address of the state word, and whether it sets. */
  [[nodiscard]] static bool pair_member(std::uint64_t addr, std::uint64_t &state, bool &sets) noexcept {
    std::uint64_t off = ~std::uint64_t{0};
    if (addr < gicc)
      off = addr - gicd;
    else if (addr >= gicr && addr < gits && ((addr - gicr) % 0x2'0000) >= 0x1'0000)
      off = (addr - gicr) % 0x1'0000;
    if (off >= 0x100 && off < 0x400) {
      sets = ((off - 0x100) / 0x80) % 2 == 0;
      state = sets ? addr : addr - 0x80;
      return true;
    }
    if (addr < gicc && off >= 0x1200 && off < 0x1E00) { // Extended SPI range: pairs 0x200 apart.
      sets = ((off - 0x1200) / 0x200) % 2 == 0;
      state = sets ? addr : addr - 0x200;
      return true;
    }
    return false;
  }
  [[nodiscard]] static bool is_rd(std::uint64_t addr, std::uint32_t offset) noexcept {
    return addr >= gicr && addr < gits && (addr - gicr) % 0x2'0000 == offset;
  }

  [[nodiscard]] std::uint32_t read32(std::uint64_t addr) noexcept {
    std::uint64_t state = 0;
    bool sets = false;
    if (pair_member(addr, state, sets))
      return at(state);
    if (addr == gicc + gic::gicc::iar) {
      if (iar_head == iar_tail)
        return gic::spurious;
      return iar_queue[iar_head++ % iar_queue.size()];
    }
    if (is_rd(addr, gic::gicr::waker)) {
      const std::uint32_t w = at(addr);
      return (w & gic::gicr::waker_processor_sleep) != 0 ? (w | gic::gicr::waker_children_asleep)
                                                         : (w & ~gic::gicr::waker_children_asleep);
    }
    if (addr == gits + gic::gits::ctlr)
      return at(addr) | gic::gits::ctlr_quiescent;
    if (addr == gich + gic::gich::elrsr0) {
      const std::uint32_t lrs = (at(gich + gic::gich::vtr) & gic::gich::vtr_list_regs_mask) + 1;
      std::uint32_t empty = 0;
      for (std::uint32_t n = 0; n < lrs; ++n)
        if (((at(gich + gic::gich::lr0 + n * 4) >> gic::gich::lr_state_shift) & 3) == 0)
          empty |= 1u << n;
      return empty;
    }
    return at(addr);
  }

  void write32(std::uint64_t addr, std::uint32_t value) noexcept {
    std::uint64_t state = 0;
    bool sets = false;
    if (pair_member(addr, state, sets)) {
      if (sets)
        words[state / 4] |= value;
      else
        words[state / 4] &= ~value;
      return;
    }
    if (addr == gicc + gic::gicc::eoir)
      return eoi.add(value);
    if (addr == gicc + gic::gicc::dir)
      return dir.add(value);
    if (addr == gicd + gic::gicd::sgir)
      return sgir.add(value);
    if (addr >= gicd + gic::gicd::itargetsr && addr < gicd + gic::gicd::itargetsr + 32)
      return; // Read-only.
    if (is_rd(addr, gic::gicr::setlpir))
      return setlpir.add(value);
    if (is_rd(addr, gic::gicr::invlpir))
      return invlpir.add(value);
    if (addr >= gits + gic::gits::baser && addr < gits + gic::gits::baser + 64 && (addr % 8) == 4) {
      const std::uint32_t ro = (7u << 24) | (0x1Fu << 16); // Type, Entry_Size.
      words[addr / 4] = (words[addr / 4] & ro) | (value & ~ro);
      return;
    }
    if (addr == gits + gic::gits::cbaser)
      words[(gits + gic::gits::creadr) / 4] = 0;
    words[addr / 4] = value;
    if (addr == gits + gic::gits::cwriter)
      run_its();
  }

  void run_its() noexcept {
    const std::uint64_t to = at(gits + gic::gits::cwriter) & gic::gits::queue_offset_mask;
    std::uint64_t from = at(gits + gic::gits::creadr) & gic::gits::queue_offset_mask;
    if (its_stall) {
      words[(gits + gic::gits::creadr) / 4] = static_cast<std::uint32_t>(from | gic::gits::creadr_stalled);
      return;
    }
    while (from != to && its_queue.size() != 0) {
      its_command c{};
      for (std::size_t w = 0; w < 4; ++w)
        for (std::size_t b = 0; b < 8; ++b)
          c[w] |= std::uint64_t{its_queue[static_cast<std::size_t>(from) + w * 8 + b]} << (b * 8);
      if (its_count < its_log.size())
        its_log[its_count++] = c;
      from = (from + gic::gits::command_size) % its_queue.size();
    }
    words[(gits + gic::gits::creadr) / 4] = static_cast<std::uint32_t>(to);
  }

  [[nodiscard]] std::uint8_t read8(std::uint64_t addr) noexcept {
    return static_cast<std::uint8_t>(read32(addr & ~std::uint64_t{3}) >> ((addr & 3) * 8));
  }
  void write8(std::uint64_t addr, std::uint8_t value) noexcept {
    if (addr >= gicd + gic::gicd::itargetsr && addr < gicd + gic::gicd::itargetsr + 32)
      return;
    const std::uint32_t shift = static_cast<std::uint32_t>(addr & 3) * 8;
    std::uint32_t &w = words[addr / 4];
    w = (w & ~(0xFFu << shift)) | (std::uint32_t{value} << shift);
  }
};

} // namespace

template <> struct structo::io_space_traits<fake_gic> {
  static reloco::result<std::uint8_t> read8(fake_gic &g, std::uint64_t a) noexcept { return g.read8(a); }
  static reloco::result<std::uint16_t> read16(fake_gic &, std::uint64_t) noexcept {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  static reloco::result<std::uint32_t> read32(fake_gic &g, std::uint64_t a) noexcept { return g.read32(a); }
  static reloco::result<std::uint64_t> read64(fake_gic &, std::uint64_t) noexcept {
    return reloco::unexpected(reloco::error::invalid_argument); // The drivers split 64-bit registers.
  }
  static reloco::result<void> write8(fake_gic &g, std::uint64_t a, std::uint8_t v) noexcept {
    g.write8(a, v);
    return {};
  }
  static reloco::result<void> write16(fake_gic &, std::uint64_t, std::uint16_t) noexcept {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
  static reloco::result<void> write32(fake_gic &g, std::uint64_t a, std::uint32_t v) noexcept {
    g.write32(a, v);
    return {};
  }
  static reloco::result<void> write64(fake_gic &, std::uint64_t, std::uint64_t) noexcept {
    return reloco::unexpected(reloco::error::invalid_argument);
  }
};

namespace {

// ============================================================================
// A GICv3 CPU interface model
// ============================================================================

struct icc_state {
  gic::exception_level level = gic::exception_level::el1;
  std::uint64_t mpidr = 0;
  bool sre_sticks = true;
  reloco::array<std::uint64_t, 4> sre{}; // Index: exception level.
  std::uint32_t pmr = 0;
  std::uint64_t ctlr = gic::icc::ctlr_eoimode;
  std::uint64_t ctlr_el3 = gic::icc::ctlr_el3_eoimode_el3;
  std::uint32_t igrpen0 = 0;
  std::uint32_t igrpen1 = 0;
  std::uint64_t igrpen1_el3 = 0;
  reloco::array<std::uint32_t, 8> iar0{};
  std::size_t iar0_count = 0;
  reloco::array<std::uint32_t, 8> iar1{};
  std::size_t iar1_count = 0;
  value_log eoir0;
  value_log eoir1;
  value_log dir;
  value_log sgi0r;
  value_log sgi1r;
  value_log asgi1r;
};

/** Pops @p q (consumed from the front), or spurious. */
std::uint32_t pop(reloco::array<std::uint32_t, 8> &q, std::size_t &count) noexcept {
  if (count == 0)
    return gic::spurious;
  const std::uint32_t v = q[0];
  for (std::size_t i = 1; i < count; ++i)
    q[i - 1] = q[i];
  --count;
  return v;
}

class fake_icc {
public:
  using el = gic::exception_level;
  explicit fake_icc(icc_state *s RELOCO_LIFETIMEBOUND = nullptr) noexcept : s_(s) {}

  el exception_level() const noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { return s_->level; }
  }
  std::uint64_t mpidr() const noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { return s_->mpidr; }
  }
  std::uint64_t read_sre(el l) const noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") {
      return s_->sre[static_cast<std::size_t>(l)];
    }
  }
  void write_sre(el l, std::uint64_t v) noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") {
      s_->sre[static_cast<std::size_t>(l)] = s_->sre_sticks ? v : (v & ~gic::icc::sre_sre);
    }
  }
  void write_pmr(std::uint32_t v) noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { s_->pmr = v; }
  }
  std::uint64_t read_ctlr() const noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { return s_->ctlr; }
  }
  void write_ctlr(std::uint64_t v) noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { s_->ctlr = v; }
  }
  std::uint64_t read_ctlr_el3() const noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { return s_->ctlr_el3; }
  }
  void write_ctlr_el3(std::uint64_t v) noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { s_->ctlr_el3 = v; }
  }
  void write_igrpen0(std::uint32_t v) noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { s_->igrpen0 = v; }
  }
  void write_igrpen1(std::uint32_t v) noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { s_->igrpen1 = v; }
  }
  std::uint64_t read_igrpen1_el3() const noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { return s_->igrpen1_el3; }
  }
  void write_igrpen1_el3(std::uint64_t v) noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { s_->igrpen1_el3 = v; }
  }
  std::uint32_t read_iar0() noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") {
      return pop(s_->iar0, s_->iar0_count);
    }
  }
  std::uint32_t read_iar1() noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") {
      return pop(s_->iar1, s_->iar1_count);
    }
  }
  void write_eoir0(std::uint32_t v) noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { s_->eoir0.add(v); }
  }
  void write_eoir1(std::uint32_t v) noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { s_->eoir1.add(v); }
  }
  void write_dir(std::uint32_t v) noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { s_->dir.add(v); }
  }
  void write_sgi0r(std::uint64_t v) noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { s_->sgi0r.add(v); }
  }
  void write_sgi1r(std::uint64_t v) noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { s_->sgi1r.add(v); }
  }
  void write_asgi1r(std::uint64_t v) noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { s_->asgi1r.add(v); }
  }

private:
  icc_state *s_;
};

struct no_sync {
  static void before_sgi() noexcept {}
  static void isb() noexcept {}
  static void publish() noexcept {}
  static void clean(const void *, std::size_t) noexcept {}
};

using gicv2_t = arm::gicv2<no_sync>;
using gicv3_t = arm::gicv3<fake_icc, no_sync>;
using its_t = arm::gicv3_its<gicv3_t, no_sync>;

template <typename T, std::size_t N> reloco::span<T> span_of(reloco::array<T, N> &a RELOCO_LIFETIMEBOUND) noexcept {
  return reloco::span<T>(a.data(), a.size());
}
/** Caller memory the GIC "reads": host bytes with a made-up bus address. */
template <std::size_t N> struct dma_memory {
  reloco::array<std::uint8_t, N> bytes{};
  std::uint64_t bus;
  explicit dma_memory(std::uint64_t b) noexcept : bus(b) {}
  gic::dma_buffer buffer() noexcept RELOCO_LIFETIMEBOUND {
    return {span_of(bytes), structo::phys_addr<void, structo::dma_bus_space>{bus}};
  }
};

constexpr irq_config level{irq_trigger::level, irq_polarity::active_high};
constexpr irq_config edge{irq_trigger::edge, irq_polarity::active_high};

std::atomic<int> handled_intid{-1};
void on_irq(const irq_source &s) noexcept { handled_intid = static_cast<int>(s.irq()); }

gic::config with_world(gic::world w) noexcept {
  gic::config c;
  c.security = w;
  return c;
}

// ============================================================================
// Encodings shared by both drivers
// ============================================================================

struct GicEncodingTest : ::testing::Test {};

TEST_F(GicEncodingTest, DecodesDevicetreeSpecifiers) {
  const reloco::array<std::uint32_t, 3> spi_level = {0, 1, 4};
  auto spi = gic::decode_fdt(reloco::span<const std::uint32_t>(spi_level));
  ASSERT_TRUE(spi);
  EXPECT_EQ(spi->intid, 33u);
  EXPECT_EQ(spi->trigger, level);

  const reloco::array<std::uint32_t, 3> ppi_edge = {1, 11, 0x0F01}; // GICv2 CPU mask in [15:8], ignored.
  auto ppi = gic::decode_fdt(reloco::span<const std::uint32_t>(ppi_edge));
  ASSERT_TRUE(ppi);
  EXPECT_EQ(ppi->intid, 27u);
  EXPECT_EQ(ppi->trigger, edge);

  const reloco::array<std::uint32_t, 2> too_short = {0, 1};
  EXPECT_FALSE(gic::decode_fdt(reloco::span<const std::uint32_t>(too_short)));
  const reloco::array<std::uint32_t, 3> espi = {2, 7, 1};
  auto e = gic::decode_fdt(reloco::span<const std::uint32_t>(espi));
  ASSERT_TRUE(e);
  EXPECT_EQ(e->intid, 4103u);
  const reloco::array<std::uint32_t, 3> eppi = {3, 63, 4};
  auto p = gic::decode_fdt(reloco::span<const std::uint32_t>(eppi));
  ASSERT_TRUE(p);
  EXPECT_EQ(p->intid, 1119u);
  const reloco::array<std::uint32_t, 3> eppi_out_of_range = {3, 64, 4};
  EXPECT_FALSE(gic::decode_fdt(reloco::span<const std::uint32_t>(eppi_out_of_range)));
  const reloco::array<std::uint32_t, 3> unknown = {4, 0, 4};
  EXPECT_FALSE(gic::decode_fdt(reloco::span<const std::uint32_t>(unknown)));
  const reloco::array<std::uint32_t, 3> ppi_out_of_range = {1, 16, 4};
  EXPECT_FALSE(gic::decode_fdt(reloco::span<const std::uint32_t>(ppi_out_of_range)));
  const reloco::array<std::uint32_t, 3> spi_out_of_range = {0, 988, 4};
  EXPECT_FALSE(gic::decode_fdt(reloco::span<const std::uint32_t>(spi_out_of_range)));
}

TEST_F(GicEncodingTest, AffinityAndSgiRegisterLayouts) {
  // MPIDR Aff3 [39:32], Aff2.Aff1.Aff0 [23:0]; MT/U bits dropped.
  EXPECT_EQ(gic::gicd::affinity_of_mpidr(0x0000'00AB'C1FF'0102ull | (1ull << 31)), 0x00AB'00FF'0102ull);
  // GICR_TYPER affinity: Aff3 in [63:56], Aff2.Aff1.Aff0 in [55:32].
  EXPECT_EQ(gic::gicr::mpidr_affinity_of_typer(0xAB01'0203'0000'0010ull), 0xAB'0001'0203ull);
  // ICC_SGI1R: TargetList, Aff1 [23:16], INTID [27:24], Aff2 [39:32], RS [47:44], Aff3 [55:48].
  EXPECT_EQ(gic::icc::sgir_value(0x07'0003'0200ull, 1, 0x0005, 9),
            0x0005ull | (2ull << 16) | (9ull << 24) | (3ull << 32) | (1ull << 44) | (7ull << 48));
  EXPECT_EQ(gic::gicd::lines_from_typer(0x1F), gic::max_intids);
  EXPECT_EQ(gic::gicd::lines_from_typer(0x08), 288u);
}

// ============================================================================
// GICv2
// ============================================================================

struct Gicv2Test : ::testing::Test {
  const test_cell<fake_gic> hw{};
  structo::io_space_ref<structo::device_io_space> regs{*hw};
  const test_cell<gicv2_t> drv{regs, gicd, gicc};
  const test_cell<reloco::array<gic::line, 96>> lines{};

  reloco::result<void> init(const gic::config &cfg) const { return drv->try_init(cfg, span_of(*lines)); }

  void SetUp() override {
    handled_intid = -1;
    hw->preset(gicd + gic::gicd::pidr2_v2, 0x2B); // ArchRev 2
    hw->preset(gicd + gic::gicd::typer, 0x02);    // 96 lines, no Security Extensions
    for (std::uint32_t i = 0; i < 32; i += 4)
      hw->preset(gicd + gic::gicd::itargetsr + i, 0x01010101u);
  }
  void two_security_states() const { hw->preset(gicd + gic::gicd::typer, 0x02 | gic::gicd::typer_security_extn); }
};

TEST_F(Gicv2Test, RejectsSomethingElse) {
  hw->preset(gicd + gic::gicd::pidr2_v2, 0x3B);
  auto r = init(gic::config{});
  ASSERT_FALSE(r);
  EXPECT_EQ(r.error(), reloco::error::not_found);
}

TEST_F(Gicv2Test, SingleSecurityStateUsesGroup0AsIrq) {
  ASSERT_TRUE(init(with_world(gic::world::non_secure)));
  EXPECT_FALSE(drv->two_security_states());
  EXPECT_EQ(drv->lines(), 96u);
  EXPECT_EQ(hw->at(gicd + gic::gicd::ctlr), gic::gicd::ctlr_v2_enable_grp0 | gic::gicd::ctlr_v2_enable_grp1);
  EXPECT_EQ(hw->at(gicd + gic::gicd::igroupr + 4), 0u); // SPIs 32..63 in Group 0
  EXPECT_EQ(hw->at(gicd + gic::gicd::ipriorityr + 32), 0xA0A0A0A0u);
  EXPECT_EQ(hw->at(gicd + gic::gicd::itargetsr + 32), 0x01010101u); // Routed to this CPU
  const std::uint32_t ctlr = hw->at(gicc + gic::gicc::ctlr);
  EXPECT_NE(ctlr & gic::gicc::ctlr_s_enable_grp0, 0u);
  EXPECT_NE(ctlr & gic::gicc::ctlr_s_ack_ctl, 0u);
  EXPECT_EQ(ctlr & gic::gicc::ctlr_s_fiq_en, 0u); // automatic: IRQ with one Security state
  EXPECT_EQ(hw->at(gicc + gic::gicc::pmr), 0xFFu);
  EXPECT_EQ(drv->own_group(), gic::group0);
}

TEST_F(Gicv2Test, SecureWorldLeavesEverythingToNonSecureAndTakesGroup0AsFiq) {
  two_security_states();
  ASSERT_TRUE(init(with_world(gic::world::secure)));
  EXPECT_TRUE(drv->two_security_states());
  EXPECT_EQ(hw->at(gicd + gic::gicd::igroupr), 0xFFFFFFFFu);     // SGIs/PPIs: Group 1
  EXPECT_EQ(hw->at(gicd + gic::gicd::igroupr + 8), 0xFFFFFFFFu); // SPIs: Group 1
  const std::uint32_t ctlr = hw->at(gicc + gic::gicc::ctlr);
  EXPECT_NE(ctlr & gic::gicc::ctlr_s_enable_grp0, 0u);
  EXPECT_NE(ctlr & gic::gicc::ctlr_s_fiq_en, 0u);
  EXPECT_EQ(ctlr & gic::gicc::ctlr_s_enable_grp1, 0u); // The Non-secure world enables its own group.
  EXPECT_EQ(ctlr & gic::gicc::ctlr_s_ack_ctl, 0u);

  irqc_ref pic(*drv);
  auto src = pic.map_intr(irq_map_data::from_gsi(40));
  ASSERT_TRUE(src);
  ASSERT_TRUE(pic.setup_intr(*src, edge, on_irq));
  EXPECT_EQ(src->get().security_domain(), gic::group0);
  EXPECT_EQ(hw->at(gicd + gic::gicd::igroupr + 4) & gic::bit_mask(40), 0u);         // Claimed: Group 0
  EXPECT_EQ(hw->read8(gicd + gic::gicd::ipriorityr + 40), 0x40u);                   // secure_priority
  EXPECT_NE(hw->at(gicd + gic::gicd::icfgr + 8) & (2u << gic::pair_shift(40)), 0u); // Edge
  EXPECT_NE(hw->at(gicd + gic::gicd::isenabler + 4) & gic::bit_mask(40), 0u);

  ASSERT_TRUE(pic.assign_security_domain(*src, gic::group1_non_secure));
  EXPECT_NE(hw->at(gicd + gic::gicd::igroupr + 4) & gic::bit_mask(40), 0u);
  EXPECT_EQ(hw->read8(gicd + gic::gicd::ipriorityr + 40), 0xA0u);
  auto g = drv->group(40);
  ASSERT_TRUE(g);
  EXPECT_EQ(*g, gic::group1_non_secure);
  EXPECT_EQ(pic.assign_security_domain(*src, gic::group1_secure).error(), reloco::error::invalid_argument);
}

TEST_F(Gicv2Test, NonSecureWorldOwnsOnlyGroup1) {
  two_security_states();
  ASSERT_TRUE(init(with_world(gic::world::non_secure)));
  EXPECT_EQ(hw->at(gicd + gic::gicd::ctlr), gic::gicd::ctlr_v2_ns_enable);
  EXPECT_EQ(hw->at(gicc + gic::gicc::ctlr) & gic::gicc::ctlr_ns_enable_grp1, gic::gicc::ctlr_ns_enable_grp1);
  EXPECT_EQ(drv->own_group(), gic::group1_non_secure);
  EXPECT_EQ(drv->set_group(40, gic::group0).error(), reloco::error::permission_denied);
  EXPECT_TRUE(drv->set_group(40, gic::group1_non_secure));
  auto caps = drv->capabilities();
  ASSERT_TRUE(caps);
  EXPECT_FALSE(caps->supports_security_domains);
  const std::uint64_t self = 1;
  EXPECT_EQ(drv->send_sgi(1, reloco::span<const std::uint64_t>(&self, 1), gic::group0).error(),
            reloco::error::permission_denied);
}

TEST_F(Gicv2Test, MapsDevicetreeAndRejectsWhatItCannotDo) {
  ASSERT_TRUE(init(gic::config{}));
  irqc_ref pic(*drv);
  const reloco::array<std::uint32_t, 3> cells = {0, 1, 4};
  auto data = irq_map_data::try_from_fdt(reloco::span<const std::uint32_t>(cells));
  ASSERT_TRUE(data);
  auto src = pic.map_intr(*data);
  ASSERT_TRUE(src);
  EXPECT_EQ(src->get().irq(), 33u);
  EXPECT_EQ(src->get().config(), level);
  EXPECT_EQ(pic.map_intr(irq_map_data::from_gsi(96)).error(), reloco::error::not_found);
  EXPECT_EQ(pic.map_intr(irq_map_data::from_msi(1)).error(), reloco::error::unsupported_operation);
  EXPECT_EQ(pic.setup_intr(*src, {irq_trigger::level, irq_polarity::active_low}, on_irq).error(),
            reloco::error::invalid_argument);
  EXPECT_EQ(drv->set_pending(3, true).error(), reloco::error::invalid_argument); // SGIs are sent, not pended.
  EXPECT_EQ(drv->set_target(20, 0).error(), reloco::error::invalid_argument);    // PPIs are not routed.
  EXPECT_EQ(drv->set_target(40, 5).error(), reloco::error::not_found);           // CPU 5 never initialized.
}

TEST_F(Gicv2Test, DispatchEndsEveryInterruptWithItsRawValue) {
  ASSERT_TRUE(init(gic::config{}));
  irqc_ref pic(*drv);
  auto sgi = pic.map_intr(irq_map_data::from_gsi(1));
  ASSERT_TRUE(sgi);
  ASSERT_TRUE(pic.setup_intr(*sgi, edge, on_irq));
  hw->queue_iar((2u << gic::gicc::iar_cpuid_shift) | 1u); // SGI 1 from CPU interface 2
  hw->queue_iar(50);                                      // No handler
  const gic::dispatch_result r = drv->dispatch();
  EXPECT_EQ(r.handled, 1u);
  EXPECT_EQ(r.unhandled, 1u);
  EXPECT_EQ(handled_intid, 1);
  ASSERT_EQ(hw->eoi.count, 2u);
  EXPECT_EQ(hw->eoi.values[0], (2u << gic::gicc::iar_cpuid_shift) | 1u);
  EXPECT_EQ(hw->eoi.values[1], 50u);
}

TEST_F(Gicv2Test, SendsSgisToCpuInterfaces) {
  two_security_states();
  ASSERT_TRUE(init(with_world(gic::world::secure)));
  const std::uint64_t self = 1;
  ASSERT_TRUE(drv->send_sgi(3, reloco::span<const std::uint64_t>(&self, 1), gic::group1_non_secure));
  ASSERT_EQ(hw->sgir.count, 1u);
  EXPECT_EQ(hw->sgir.values[0], (1u << gic::gicd::sgir_targets_shift) | gic::gicd::sgir_nsatt | 3u);
  ASSERT_TRUE(drv->send_sgi_to_self(4));
  EXPECT_EQ(hw->sgir.values[1], gic::gicd::sgir_filter_self | 4u);
  EXPECT_EQ(drv->send_sgi(16, reloco::span<const std::uint64_t>(&self, 1), gic::group0).error(),
            reloco::error::out_of_range);
  const std::uint64_t nobody = 0x2; // CPU 1 never ran try_init_cpu: nothing is sent.
  ASSERT_TRUE(drv->send_sgi(3, reloco::span<const std::uint64_t>(&nobody, 1), gic::group0));
  EXPECT_EQ(hw->sgir.count, 2u);
}

// ============================================================================
// GICv3
// ============================================================================

struct Gicv3Test : ::testing::Test {
  const test_cell<fake_gic> hw{};
  const test_cell<icc_state> icc{};
  structo::io_space_ref<structo::device_io_space> regs{*hw};
  const test_cell<gicv3_t> drv{regs, gicd, gicr, fake_icc(&*icc)};
  const test_cell<reloco::array<gic::line, 96 + 32 + 32>> lines{};
  const test_cell<reloco::array<arm::gicv3_cpu, 4>> cpus{};

  reloco::result<void> init(const gic::config &cfg) const {
    return drv->try_init(cfg, {span_of(*lines), span_of(*cpus)});
  }

  void SetUp() override {
    handled_intid = -1;
    hw->preset(gicd + gic::gicd::pidr2_v3, 0x3B);
    hw->preset(gicd + gic::gicd::typer, 0x02 | gic::gicd::typer_security_extn);
    // Redistributor 0: MPIDR 0.0.0.0; redistributor 1: 0.0.1.0, the last one.
    for (std::uint64_t rd : {gicr, gicr + 0x2'0000}) {
      hw->preset(rd + gic::gicr::pidr2, 0x3B);
      hw->preset(rd + gic::gicr::waker, gic::gicr::waker_processor_sleep);
    }
    hw->preset(gicr + 0x2'0000 + gic::gicr::typer, static_cast<std::uint32_t>(gic::gicr::typer_last));
    hw->preset(gicr + 0x2'0000 + gic::gicr::typer + 4, 0x0000'0100u);
  }
  void single_security_state() const { hw->preset(gicd + gic::gicd::typer, 0x02); }
};

TEST_F(Gicv3Test, NonSecureEl1) {
  ASSERT_TRUE(init(with_world(gic::world::non_secure)));
  EXPECT_TRUE(drv->two_security_states());
  EXPECT_EQ(hw->at(gicd + gic::gicd::ctlr), gic::gicd::ctlr_ns_are_ns | gic::gicd::ctlr_ns_enable_grp1a);
  EXPECT_EQ(hw->at(gicr + gic::gicr::waker) & gic::gicr::waker_processor_sleep, 0u); // Woken
  EXPECT_NE(icc->sre[1] & gic::icc::sre_sre, 0u);
  EXPECT_EQ(icc->pmr, 0xFFu);
  EXPECT_EQ(icc->ctlr & gic::icc::ctlr_eoimode, 0u);
  EXPECT_EQ(icc->igrpen1, 1u);
  EXPECT_EQ(icc->igrpen0, 0u);
  EXPECT_EQ(drv->own_group(), gic::group1_non_secure);
  EXPECT_EQ(drv->set_group(40, gic::group1_secure).error(), reloco::error::permission_denied);
}

TEST_F(Gicv3Test, SecureEl3OwnsGroup0AndRoutesToItsCpu) {
  icc->level = gic::exception_level::el3;
  ASSERT_TRUE(init(with_world(gic::world::secure)));
  EXPECT_EQ(hw->at(gicd + gic::gicd::ctlr), gic::gicd::ctlr_s_are_s | gic::gicd::ctlr_s_are_ns |
                                                gic::gicd::ctlr_s_enable_grp0 | gic::gicd::ctlr_s_enable_grp1s);
  EXPECT_EQ(hw->at(gicd + gic::gicd::igroupr + 4), 0xFFFFFFFFu); // SPIs to Non-secure Group 1
  EXPECT_EQ(hw->at(gicd + gic::gicd::igrpmodr + 4), 0u);
  EXPECT_NE(icc->sre[3] & gic::icc::sre_enable, 0u); // Lower levels may use the system registers.
  EXPECT_NE(icc->sre[1] & gic::icc::sre_sre, 0u);
  EXPECT_EQ(icc->ctlr_el3 & gic::icc::ctlr_el3_eoimode_el3, 0u);
  EXPECT_EQ(icc->igrpen0, 1u);
  EXPECT_NE(icc->igrpen1_el3 & gic::icc::igrpen1_el3_enable_grp1s, 0u);
  EXPECT_EQ(drv->own_group(), gic::group0);

  irqc_ref pic(*drv);
  auto spi = pic.map_intr(irq_map_data::from_gsi(40));
  ASSERT_TRUE(spi);
  ASSERT_TRUE(pic.setup_intr(*spi, level, on_irq));
  EXPECT_EQ(hw->at(gicd + gic::gicd::igroupr + 4) & gic::bit_mask(40), 0u);
  EXPECT_EQ(hw->at(gicd + gic::gicd::irouter_of(40)), 0u); // MPIDR 0, IRM clear
  EXPECT_EQ(hw->at(gicd + gic::gicd::irouter_of(40) + 4), 0u);

  ASSERT_TRUE(pic.assign_security_domain(*spi, gic::group1_secure));
  EXPECT_NE(hw->at(gicd + gic::gicd::igroupr + 4) & gic::bit_mask(40), 0u);
  EXPECT_NE(hw->at(gicd + gic::gicd::igrpmodr + 4) & gic::bit_mask(40), 0u);
  auto g = drv->group(40);
  ASSERT_TRUE(g);
  EXPECT_EQ(*g, gic::group1_secure);
}

TEST_F(Gicv3Test, SecureEl1OwnsSecureGroup1) {
  icc->level = gic::exception_level::el1;
  ASSERT_TRUE(init(with_world(gic::world::secure)));
  EXPECT_EQ(drv->own_group(), gic::group1_secure);
  EXPECT_EQ(icc->igrpen1, 1u);
  EXPECT_EQ(icc->igrpen0, 0u);
}

TEST_F(Gicv3Test, PrivateInterruptsGoToTheCallersRedistributor) {
  ASSERT_TRUE(init(with_world(gic::world::non_secure)));
  icc->mpidr = 0x100; // Now running on the second CPU.
  ASSERT_TRUE(drv->try_init_cpu(1));
  EXPECT_EQ(hw->at(gicr + 0x2'0000 + gic::gicr::waker) & gic::gicr::waker_processor_sleep, 0u);
  ASSERT_TRUE(drv->set_enabled(27, true));
  const std::uint64_t sgi_frame_1 = gicr + 0x2'0000 + gic::gicr::sgi_frame;
  EXPECT_NE(hw->at(sgi_frame_1 + gic::gicr::isenabler0) & gic::bit_mask(27), 0u);
  EXPECT_EQ(hw->at(gicr + gic::gicr::sgi_frame + gic::gicr::isenabler0) & gic::bit_mask(27), 0u);
  ASSERT_TRUE(drv->set_target(40, 1));
  EXPECT_EQ(hw->at(gicd + gic::gicd::irouter_of(40)), 0x100u);

  icc->mpidr = 0x200; // A CPU with no redistributor.
  EXPECT_EQ(drv->try_init_cpu(2).error(), reloco::error::not_found);
  EXPECT_EQ(drv->set_enabled(27, true).error(), reloco::error::not_found);
}

TEST_F(Gicv3Test, SgisAreSentOncePerClusterThroughTheRightRegister) {
  icc->level = gic::exception_level::el3;
  ASSERT_TRUE(init(with_world(gic::world::secure)));
  icc->mpidr = 0x100;
  ASSERT_TRUE(drv->try_init_cpu(1));
  icc->mpidr = 0;
  const std::uint64_t both = 0x3;
  ASSERT_TRUE(drv->send_sgi(5, reloco::span<const std::uint64_t>(&both, 1), gic::group1_non_secure));
  ASSERT_EQ(icc->asgi1r.count, 2u); // From the Secure world, Non-secure Group 1 is the "other" group.
  EXPECT_EQ(icc->asgi1r.values[0], gic::icc::sgir_value(0, 0, 0x1, 5));
  EXPECT_EQ(icc->asgi1r.values[1], gic::icc::sgir_value(0x100, 0, 0x1, 5));
  ASSERT_TRUE(drv->send_sgi(6, reloco::span<const std::uint64_t>(&both, 1), gic::group0));
  EXPECT_EQ(icc->sgi0r.count, 2u);
  ASSERT_TRUE(drv->send_sgi(7, reloco::span<const std::uint64_t>(&both, 1), gic::group1_secure));
  EXPECT_EQ(icc->sgi1r.count, 2u);
  ASSERT_TRUE(drv->send_sgi_to_self(8));
  EXPECT_EQ(icc->sgi0r.count, 3u); // Own group at EL3: Group 0.
}

TEST_F(Gicv3Test, SingleSecurityStateAcknowledgesBothGroups) {
  single_security_state();
  ASSERT_TRUE(init(with_world(gic::world::non_secure)));
  EXPECT_FALSE(drv->two_security_states());
  EXPECT_EQ(hw->at(gicd + gic::gicd::ctlr),
            gic::gicd::ctlr_ds_are | gic::gicd::ctlr_ds_enable_grp0 | gic::gicd::ctlr_ds_enable_grp1);
  EXPECT_EQ(icc->igrpen0, 1u);
  EXPECT_EQ(icc->igrpen1, 1u);
  EXPECT_EQ(drv->set_group(40, gic::group1_secure).error(), reloco::error::invalid_argument);

  irqc_ref pic(*drv);
  auto a = pic.map_intr(irq_map_data::from_gsi(40));
  auto b = pic.map_intr(irq_map_data::from_gsi(41));
  ASSERT_TRUE(a && b);
  ASSERT_TRUE(pic.setup_intr(*a, level, on_irq));
  ASSERT_TRUE(pic.setup_intr(*b, level, on_irq));
  icc->iar1[icc->iar1_count++] = 40;
  icc->iar0[icc->iar0_count++] = 41; // Group 0 is taken once Group 1 has nothing.
  const gic::dispatch_result r = drv->dispatch();
  EXPECT_EQ(r.handled, 2u);
  ASSERT_EQ(icc->eoir1.count, 1u);
  EXPECT_EQ(icc->eoir1.values[0], 40u);
  ASSERT_EQ(icc->eoir0.count, 1u);
  EXPECT_EQ(icc->eoir0.values[0], 41u);
}

TEST_F(Gicv3Test, FailsWithoutSystemRegisterAccess) {
  icc->sre_sticks = false;
  EXPECT_EQ(init(gic::config{}).error(), reloco::error::unsupported_operation);
}

TEST_F(Gicv3Test, FailsWithoutARedistributorForThisCpu) {
  icc->mpidr = 0x300;
  EXPECT_EQ(init(gic::config{}).error(), reloco::error::not_found);
}

// ============================================================================
// List-register encodings
// ============================================================================

TEST_F(GicEncodingTest, VirtualInterruptsRoundTripThroughListRegisters) {
  gic::virtual_interrupt sw;
  sw.vintid = 3;
  sw.priority = 0xA8;
  sw.eoi_maintenance = true;
  sw.source_cpu = 2;
  auto v2 = gic::detail::encode_lr_v2(sw);
  ASSERT_TRUE(v2);
  EXPECT_EQ(*v2, 3u | (2u << gic::gich::lr_cpuid_shift) | gic::gich::lr_eoi | (21u << gic::gich::lr_priority_shift) |
                     (1u << gic::gich::lr_state_shift) | gic::gich::lr_group1);
  EXPECT_EQ(gic::detail::decode_lr_v2(*v2), sw);

  gic::virtual_interrupt hw;
  hw.vintid = 40;
  hw.hw = true;
  hw.pintid = 40;
  hw.priority = 0x80;
  hw.group1 = false;
  auto v3 = gic::detail::encode_lr_v3(hw);
  ASSERT_TRUE(v3);
  EXPECT_EQ(*v3, 40ull | (40ull << 32) | (0x80ull << 48) | gic::ich::lr_hw | (1ull << 62));
  EXPECT_EQ(gic::detail::decode_lr_v3(*v3), hw);
  hw.priority = 0x80; // GICv2 keeps 5 bits: 0x80 survives.
  auto v2hw = gic::detail::encode_lr_v2(hw);
  ASSERT_TRUE(v2hw);
  EXPECT_EQ(gic::detail::decode_lr_v2(*v2hw), hw);

  hw.pintid = 5; // An SGI cannot be a hardware interrupt.
  EXPECT_FALSE(gic::detail::encode_lr_v2(hw));
  EXPECT_FALSE(gic::detail::encode_lr_v3(hw));
  sw.vintid = 2000; // GICv2 virtual INTIDs are 10 bits.
  EXPECT_FALSE(gic::detail::encode_lr_v2(sw));
  EXPECT_TRUE(gic::detail::encode_lr_v3(sw));
}

// ============================================================================
// GICv2: split EOI, deferral, contexts
// ============================================================================

gicv2_t *deferring_v2 = nullptr;
void defer_v2(const irq_source &s) noexcept {
  RELOCO_UNSAFE("only this thread uses the global, which names the fixture's driver or model") {
    handled_intid = static_cast<int>(s.irq());
    deferring_v2->defer_to_thread();
  }
}

TEST_F(Gicv2Test, SplitEoiDropsPriorityThenDeactivates) {
  gic::config cfg;
  cfg.split_eoi = true;
  ASSERT_TRUE(init(cfg));
  EXPECT_NE(hw->at(gicc + gic::gicc::ctlr) & gic::gicc::ctlr_s_eoimode_s, 0u);
  irqc_ref pic(*drv);
  auto src = pic.map_intr(irq_map_data::from_gsi(40));
  ASSERT_TRUE(src);
  ASSERT_TRUE(pic.setup_intr(*src, level, on_irq));
  hw->queue_iar(40);
  EXPECT_EQ(drv->dispatch().handled, 1u);
  ASSERT_EQ(hw->eoi.count, 1u);
  ASSERT_EQ(hw->dir.count, 1u);
  EXPECT_EQ(hw->dir.values[0], 40u);
}

TEST_F(Gicv2Test, DeferToThreadMasksUntilCompleted) {
  RELOCO_UNSAFE("only this thread uses the global, which names the fixture's driver or model") {
    ASSERT_TRUE(init(gic::config{}));
    deferring_v2 = &*drv;
    irqc_ref pic(*drv);
    auto src = pic.map_intr(irq_map_data::from_gsi(40));
    ASSERT_TRUE(src);
    ASSERT_TRUE(pic.setup_intr(*src, level, defer_v2));
    hw->queue_iar(40);
    EXPECT_EQ(drv->dispatch().handled, 1u);
    EXPECT_EQ(handled_intid, 40);
    EXPECT_EQ(hw->at(gicd + gic::gicd::isenabler + 4) & gic::bit_mask(40), 0u); // Masked...
    EXPECT_EQ(hw->eoi.count, 1u);                                               // ... and ended.
    ASSERT_TRUE(pic.post_ithread(*src));
    EXPECT_NE(hw->at(gicd + gic::gicd::isenabler + 4) & gic::bit_mask(40), 0u);
    EXPECT_TRUE(pic.post_filter(*src));
    ASSERT_TRUE(pic.pre_ithread(*src)); // A caller's own loop masks it the same way.
    EXPECT_EQ(hw->at(gicd + gic::gicd::isenabler + 4) & gic::bit_mask(40), 0u);
    ASSERT_TRUE(pic.disable_intr(*src));
    ASSERT_TRUE(pic.post_ithread(*src)); // Disabled meanwhile: stays masked.
    EXPECT_EQ(hw->at(gicd + gic::gicd::isenabler + 4) & gic::bit_mask(40), 0u);
  }
}

TEST_F(Gicv2Test, DeferToThreadWithSplitEoiLeavesItActive) {
  RELOCO_UNSAFE("only this thread uses the global, which names the fixture's driver or model") {
    gic::config cfg;
    cfg.split_eoi = true;
    ASSERT_TRUE(init(cfg));
    deferring_v2 = &*drv;
    irqc_ref pic(*drv);
    auto src = pic.map_intr(irq_map_data::from_gsi(40));
    ASSERT_TRUE(src);
    ASSERT_TRUE(pic.setup_intr(*src, level, defer_v2));
    hw->preset(gicd + gic::gicd::isactiver + 4, gic::bit_mask(40)); // What acknowledging it did.
    hw->queue_iar(40);
    EXPECT_EQ(drv->dispatch().handled, 1u);
    EXPECT_EQ(hw->eoi.count, 1u);
    EXPECT_EQ(hw->dir.count, 0u); // Still active: it cannot fire again.
    EXPECT_NE(hw->at(gicd + gic::gicd::isenabler + 4) & gic::bit_mask(40), 0u);
    ASSERT_TRUE(pic.post_ithread(*src));
    EXPECT_EQ(hw->at(gicd + gic::gicd::isactiver + 4) & gic::bit_mask(40), 0u);
  }
}

TEST_F(Gicv2Test, DistributorAndCpuContextsSurvivePowerLoss) {
  ASSERT_TRUE(init(gic::config{}));
  irqc_ref pic(*drv);
  for (std::uint32_t intid : {27u, 40u}) {
    auto src = pic.map_intr(irq_map_data::from_gsi(intid));
    ASSERT_TRUE(src);
    ASSERT_TRUE(pic.setup_intr(*src, edge, on_irq));
    ASSERT_TRUE(drv->set_priority(intid, 0x50));
  }
  ASSERT_TRUE(drv->set_group(41, gic::group1_non_secure));
  EXPECT_EQ(drv->distributor_context_words(), 1u + 2 * 21);
  reloco::array<std::uint32_t, 64> dist{};
  reloco::array<std::uint32_t, gicv2_t::cpu_context_words> cpu{};
  ASSERT_TRUE(drv->save_distributor(span_of(dist)));
  ASSERT_TRUE(drv->save_cpu(span_of(cpu)));
  ASSERT_TRUE(drv->try_disable_cpu());

  for (std::uint64_t a = gicd; a < gicd + 0x1000; a += 4) // Power off: everything back to zero ...
    if (a < gicd + gic::gicd::itargetsr || a >= gicd + gic::gicd::itargetsr + 32)
      hw->preset(a, 0);
  hw->preset(gicd + gic::gicd::pidr2_v2, 0x2B); // ... but the ID registers.
  hw->preset(gicd + gic::gicd::typer, 0x02);
  hw->preset(gicc + gic::gicc::ctlr, 0);

  ASSERT_TRUE(drv->restore_distributor(reloco::span<const std::uint32_t>(dist.data(), dist.size())));
  ASSERT_TRUE(drv->restore_cpu(reloco::span<const std::uint32_t>(cpu.data(), cpu.size())));
  EXPECT_NE(hw->at(gicd + gic::gicd::isenabler + 4) & gic::bit_mask(40), 0u);
  EXPECT_NE(hw->at(gicd + gic::gicd::isenabler) & gic::bit_mask(27), 0u);
  EXPECT_EQ(hw->read8(gicd + gic::gicd::ipriorityr + 40), 0x50u);
  EXPECT_EQ(hw->read8(gicd + gic::gicd::ipriorityr + 27), 0x50u);
  EXPECT_NE(hw->at(gicd + gic::gicd::icfgr + 8) & (2u << gic::pair_shift(40)), 0u);
  EXPECT_NE(hw->at(gicd + gic::gicd::igroupr + 4) & gic::bit_mask(41), 0u);
  EXPECT_EQ(hw->read8(gicd + gic::gicd::itargetsr + 40), 0x01u);
  EXPECT_NE(hw->at(gicd + gic::gicd::ctlr), 0u);
  EXPECT_NE(hw->at(gicc + gic::gicc::ctlr) & gic::gicc::ctlr_s_enable_grp0, 0u);
  EXPECT_EQ(hw->at(gicc + gic::gicc::pmr), 0xFFu);

  reloco::array<std::uint32_t, 4> small{};
  EXPECT_EQ(drv->save_distributor(span_of(small)).error(), reloco::error::capacity_exceeded);
}

// ============================================================================
// GICv3: extended ranges, regions, split EOI, deferral, contexts
// ============================================================================

gicv3_t *deferring_v3 = nullptr;
void defer_v3(const irq_source &s) noexcept {
  RELOCO_UNSAFE("only this thread uses the global, which names the fixture's driver or model") {
    handled_intid = static_cast<int>(s.irq());
    deferring_v3->defer_to_thread();
  }
}

TEST_F(Gicv3Test, ExtendedPpiAndSpiRanges) {
  hw->preset(gicd + gic::gicd::typer, 0x02 | gic::gicd::typer_security_extn | gic::gicd::typer_espi);
  hw->preset(gicr + gic::gicr::typer, 1u << gic::gicr::typer_ppinum_shift);
  hw->preset(gicr + 0x2'0000 + gic::gicr::typer,
             static_cast<std::uint32_t>(gic::gicr::typer_last) | (1u << gic::gicr::typer_ppinum_shift));
  hw->preset(gicd + gic::gicd::irouter_e_of(4101), 0xFF);
  auto info = drv->probe();
  ASSERT_TRUE(info);
  EXPECT_EQ(info->ext_spis, 32u);
  EXPECT_EQ(info->ext_ppis, 32u);
  EXPECT_EQ(info->line_slots(), 160u);
  ASSERT_TRUE(init(with_world(gic::world::non_secure)));
  EXPECT_EQ(hw->at(gicd + gic::gicd::irouter_e_of(4101)), 0u); // Initialized: routed to this CPU.

  ASSERT_TRUE(drv->set_enabled(4099, true));
  EXPECT_NE(hw->at(gicd + gic::gicd::isenabler_e) & gic::bit_mask(3), 0u);
  ASSERT_TRUE(drv->set_enabled(4099, false));
  EXPECT_EQ(hw->at(gicd + gic::gicd::isenabler_e) & gic::bit_mask(3), 0u);
  ASSERT_TRUE(drv->set_trigger(4100, edge));
  EXPECT_NE(hw->at(gicd + gic::gicd::icfgr_e) & (2u << gic::pair_shift(4)), 0u);

  const std::uint64_t sgi_frame = gicr + gic::gicr::sgi_frame;
  ASSERT_TRUE(drv->set_enabled(1058, true));
  EXPECT_NE(hw->at(sgi_frame + gic::gicr::isenabler0 + 4) & gic::bit_mask(2), 0u);
  ASSERT_TRUE(drv->set_priority(1058, 0x80));
  EXPECT_EQ(hw->read8(sgi_frame + gic::gicr::ipriorityr + 32 + 2), 0x80u);
  EXPECT_EQ(drv->set_target(1058, 0).error(), reloco::error::invalid_argument);
  EXPECT_FALSE(drv->set_enabled(4096 + 32, true)); // Past the implemented extended SPIs.

  irqc_ref pic(*drv);
  const reloco::array<std::uint32_t, 3> espi_cells = {2, 5, 4};
  auto data = irq_map_data::try_from_fdt(reloco::span<const std::uint32_t>(espi_cells));
  ASSERT_TRUE(data);
  auto espi = pic.map_intr(*data);
  ASSERT_TRUE(espi);
  EXPECT_EQ(espi->get().irq(), 4101u);
  hw->preset(gicd + gic::gicd::irouter_e_of(4101), 0xFF);
  ASSERT_TRUE(pic.setup_intr(*espi, level, on_irq));
  EXPECT_EQ(hw->at(gicd + gic::gicd::irouter_e_of(4101)), 0u);
  auto caps = pic.capabilities();
  ASSERT_TRUE(caps);
  EXPECT_EQ(caps->max_sources, 160u);
}

TEST_F(Gicv3Test, RedistributorsInSeveralRegions) {
  // Region 1: redistributor 0 (the last of its region); region 2: one more, MPIDR 0.0.1.0.
  hw->preset(gicr + gic::gicr::typer, static_cast<std::uint32_t>(gic::gicr::typer_last));
  hw->preset(gicr2 + gic::gicr::pidr2, 0x3B);
  hw->preset(gicr2 + gic::gicr::typer,
             static_cast<std::uint32_t>(gic::gicr::typer_last) | (7u << gic::gicr::typer_processor_number_shift));
  hw->preset(gicr2 + gic::gicr::typer + 4, 0x0000'0100u);
  const reloco::array<gic::redistributor_region, 2> regions{{{gicr, 0x2'0000, 0}, {gicr2, 0, 0}}};
  gicv3_t two(regs, gicd, reloco::span<const gic::redistributor_region>(regions.data(), regions.size()),
              fake_icc(&*icc));
  auto info = two.probe();
  ASSERT_TRUE(info);
  EXPECT_EQ(info->redistributors, 2u);
  ASSERT_TRUE(two.try_init(with_world(gic::world::non_secure), {span_of(*lines), span_of(*cpus)}));
  icc->mpidr = 0x100;
  ASSERT_TRUE(two.try_init_cpu(1));
  auto c = two.cpu(1);
  ASSERT_TRUE(c);
  EXPECT_EQ(c->rd, gicr2);
  EXPECT_EQ(c->processor_number, 7u);
}

TEST_F(Gicv3Test, SplitEoiAndDeferral) {
  RELOCO_UNSAFE("only this thread uses the global, which names the fixture's driver or model") {
    gic::config cfg;
    cfg.split_eoi = true;
    ASSERT_TRUE(init(cfg));
    EXPECT_NE(icc->ctlr & gic::icc::ctlr_eoimode, 0u);
    deferring_v3 = &*drv;
    irqc_ref pic(*drv);
    auto a = pic.map_intr(irq_map_data::from_gsi(40));
    auto b = pic.map_intr(irq_map_data::from_gsi(41));
    ASSERT_TRUE(a && b);
    ASSERT_TRUE(pic.setup_intr(*a, level, on_irq));
    ASSERT_TRUE(pic.setup_intr(*b, level, defer_v3));
    icc->iar1[icc->iar1_count++] = 40;
    icc->iar1[icc->iar1_count++] = 41;
    EXPECT_EQ(drv->dispatch().handled, 2u);
    EXPECT_EQ(icc->eoir1.count, 2u);
    ASSERT_EQ(icc->dir.count, 1u); // 41 went to a thread: still active.
    EXPECT_EQ(icc->dir.values[0], 40u);
    hw->preset(gicd + gic::gicd::isactiver + 4, gic::bit_mask(41));
    ASSERT_TRUE(pic.post_ithread(*b));
    EXPECT_EQ(hw->at(gicd + gic::gicd::isactiver + 4) & gic::bit_mask(41), 0u);
  }
}

TEST_F(Gicv3Test, SplitEoiAtEl3CoversMonitorAndTheOtherSecureModes) {
  icc->level = gic::exception_level::el3;
  gic::config cfg;
  cfg.security = gic::world::secure;
  cfg.split_eoi = true;
  ASSERT_TRUE(init(cfg));
  EXPECT_NE(icc->ctlr_el3 & gic::icc::ctlr_el3_eoimode_el3, 0u);
  EXPECT_NE(icc->ctlr_el3 & gic::icc::ctlr_el3_eoimode_el1s, 0u); // AArch32 EL3: Secure SVC/IRQ/FIQ.
  EXPECT_EQ(icc->ctlr_el3 & gic::icc::ctlr_el3_eoimode_el1ns, 0u);
}

TEST_F(Gicv3Test, DeferToThreadMasksInEoiMode0) {
  RELOCO_UNSAFE("only this thread uses the global, which names the fixture's driver or model") {
    ASSERT_TRUE(init(gic::config{}));
    deferring_v3 = &*drv;
    irqc_ref pic(*drv);
    auto src = pic.map_intr(irq_map_data::from_gsi(27)); // A PPI: the calling CPU's redistributor.
    ASSERT_TRUE(src);
    ASSERT_TRUE(pic.setup_intr(*src, level, defer_v3));
    const std::uint64_t enable0 = gicr + gic::gicr::sgi_frame + gic::gicr::isenabler0;
    icc->iar1[icc->iar1_count++] = 27;
    EXPECT_EQ(drv->dispatch().handled, 1u);
    EXPECT_EQ(hw->at(enable0) & gic::bit_mask(27), 0u);
    EXPECT_EQ(icc->dir.count, 0u);
    ASSERT_TRUE(pic.post_ithread(*src));
    EXPECT_NE(hw->at(enable0) & gic::bit_mask(27), 0u);
  }
}

TEST_F(Gicv3Test, DistributorAndCpuContextsSurvivePowerLoss) {
  single_security_state();
  ASSERT_TRUE(init(gic::config{}));
  irqc_ref pic(*drv);
  for (std::uint32_t intid : {27u, 40u}) {
    auto src = pic.map_intr(irq_map_data::from_gsi(intid));
    ASSERT_TRUE(src);
    ASSERT_TRUE(pic.setup_intr(*src, edge, on_irq));
    ASSERT_TRUE(drv->set_priority(intid, 0x50));
  }
  ASSERT_TRUE(drv->set_group(41, gic::group0));
  icc->mpidr = 0x100;
  ASSERT_TRUE(drv->try_init_cpu(1));
  ASSERT_TRUE(drv->set_target(40, 1));
  icc->mpidr = 0;
  EXPECT_EQ(drv->distributor_context_words(), 1u + 2 * (14 + 64));
  EXPECT_EQ(drv->cpu_context_words(), 14u);
  reloco::array<std::uint32_t, 160> dist{};
  reloco::array<std::uint32_t, 14> cpu{};
  ASSERT_TRUE(drv->save_distributor(span_of(dist)));
  ASSERT_TRUE(drv->save_cpu(span_of(cpu)));
  ASSERT_TRUE(drv->try_disable_cpu());
  ASSERT_TRUE(drv->try_sleep_cpu());
  EXPECT_NE(hw->at(gicr + gic::gicr::waker) & gic::gicr::waker_processor_sleep, 0u);

  for (std::uint64_t a = gicd; a < gicd + 0xFF00; a += 4)
    hw->preset(a, 0);
  for (std::uint64_t a = gicr + gic::gicr::sgi_frame; a < gicr + gic::gicr::sgi_frame + 0x1000; a += 4)
    hw->preset(a, 0);
  hw->preset(gicd + gic::gicd::typer, 0x02);
  icc->igrpen0 = icc->igrpen1 = 0;
  icc->pmr = 0;

  ASSERT_TRUE(drv->restore_distributor(reloco::span<const std::uint32_t>(dist.data(), dist.size())));
  ASSERT_TRUE(drv->restore_cpu(reloco::span<const std::uint32_t>(cpu.data(), cpu.size())));
  EXPECT_EQ(hw->at(gicr + gic::gicr::waker) & gic::gicr::waker_processor_sleep, 0u);
  EXPECT_NE(hw->at(gicd + gic::gicd::isenabler + 4) & gic::bit_mask(40), 0u);
  EXPECT_EQ(hw->read8(gicd + gic::gicd::ipriorityr + 40), 0x50u);
  EXPECT_NE(hw->at(gicd + gic::gicd::icfgr + 8) & (2u << gic::pair_shift(40)), 0u);
  EXPECT_EQ(hw->at(gicd + gic::gicd::igroupr + 4) & gic::bit_mask(41), 0u);
  EXPECT_NE(hw->at(gicd + gic::gicd::igroupr + 4) & gic::bit_mask(40), 0u);
  EXPECT_EQ(hw->at(gicd + gic::gicd::irouter_of(40)), 0x100u);
  EXPECT_EQ(hw->at(gicd + gic::gicd::ctlr),
            gic::gicd::ctlr_ds_are | gic::gicd::ctlr_ds_enable_grp0 | gic::gicd::ctlr_ds_enable_grp1);
  const std::uint64_t sgi_frame = gicr + gic::gicr::sgi_frame;
  EXPECT_NE(hw->at(sgi_frame + gic::gicr::isenabler0) & gic::bit_mask(27), 0u);
  EXPECT_EQ(hw->read8(sgi_frame + gic::gicr::ipriorityr + 27), 0x50u);
  EXPECT_EQ(icc->igrpen0, 1u);
  EXPECT_EQ(icc->igrpen1, 1u);
  EXPECT_EQ(icc->pmr, 0xFFu);
}

TEST_F(Gicv3Test, NonSecureWorldLeavesRedistributorSleepToFirmware) {
  ASSERT_TRUE(init(with_world(gic::world::non_secure)));
  EXPECT_EQ(drv->try_sleep_cpu().error(), reloco::error::permission_denied);
}

// ============================================================================
// GICv3 LPIs
// ============================================================================

struct Gicv3LpiTest : Gicv3Test {
  dma_memory<8192> props{0x4000'0000};
  dma_memory<2048> pending{0x4010'0000};
  reloco::array<gic::line, 64> lpi_lines;

  void SetUp() override {
    Gicv3Test::SetUp();
    hw->preset(gicd + gic::gicd::typer,
               0x02 | gic::gicd::typer_security_extn | gic::gicd::typer_lpis | (15u << gic::gicd::typer_id_bits_shift));
    hw->preset(gicr + gic::gicr::typer, static_cast<std::uint32_t>(gic::gicr::typer_plpis));
    hw->preset(gicr + 0x2'0000 + gic::gicr::typer,
               static_cast<std::uint32_t>(gic::gicr::typer_last | gic::gicr::typer_plpis));
  }
  void direct_lpi() {
    hw->preset(gicr + gic::gicr::typer,
               static_cast<std::uint32_t>(gic::gicr::typer_plpis | gic::gicr::typer_direct_lpi));
  }
  reloco::result<void> init_lpis() {
    return drv->try_init_lpis({span_of(lpi_lines), props.buffer()}, pending.buffer());
  }
};

TEST_F(Gicv3LpiTest, TablesAndConfiguration) {
  direct_lpi();
  ASSERT_TRUE(init(with_world(gic::world::non_secure)));
  auto info = drv->probe();
  ASSERT_TRUE(info);
  EXPECT_TRUE(info->lpis);
  EXPECT_EQ(info->id_bits, 16u);
  EXPECT_EQ(gicv3_t::lpi_id_bits(64), 14u);
  EXPECT_EQ(gicv3_t::lpi_id_bits(8193), 15u);
  EXPECT_EQ(gicv3_t::property_table_bytes(14), 8192u);
  EXPECT_EQ(gicv3_t::pending_table_bytes(14), 2048u);
  pending.bytes[7] = 0x55;
  ASSERT_TRUE(init_lpis());
  const std::uint32_t cached = (7u << gic::gicr::baser_inner_cache_shift) | (1u << gic::gicr::baser_shareability_shift);
  EXPECT_EQ(hw->at(gicr + gic::gicr::propbaser), 0x4000'0000u | 13u | cached);
  EXPECT_EQ(hw->at(gicr + gic::gicr::pendbaser), 0x4010'0000u | cached);
  EXPECT_EQ(hw->at(gicr + gic::gicr::pendbaser + 4), 1u << 30); // PTZ
  EXPECT_NE(hw->at(gicr + gic::gicr::ctlr) & gic::gicr::ctlr_enable_lpis, 0u);
  EXPECT_EQ(pending.bytes[7], 0u);
  EXPECT_EQ(props.bytes[0], gic::gicr::lpi_property(0xA0, false));
  EXPECT_EQ(props.bytes[8191], gic::gicr::lpi_property(0xA0, false));
  EXPECT_EQ((*cpus)[0].pending_table, 0x4010'0000u);
  EXPECT_EQ(drv->lpi_count(), 64u);

  irqc_ref pic(*drv);
  auto src = pic.map_intr(irq_map_data::from_msi(5));
  ASSERT_TRUE(src);
  EXPECT_EQ(src->get().irq(), 8197u);
  EXPECT_EQ(pic.map_intr(irq_map_data::from_msi(64)).error(), reloco::error::not_found);
  EXPECT_EQ(pic.setup_intr(*src, level, on_irq).error(), reloco::error::invalid_argument);
  ASSERT_TRUE(pic.setup_intr(*src, edge, on_irq));
  EXPECT_EQ(props.bytes[5], gic::gicr::lpi_property(0xA0, true));
  ASSERT_GE(hw->invlpir.count, 1u);
  EXPECT_EQ(hw->invlpir.values[hw->invlpir.count - 1], 8197u);
  EXPECT_FALSE(drv->routable(8197));
  EXPECT_EQ(drv->set_target(8197, 0).error(), reloco::error::unsupported_operation);
  ASSERT_TRUE(drv->set_pending(8197, true));
  EXPECT_EQ(hw->setlpir.values[0], 8197u);

  icc->iar1[icc->iar1_count++] = 8197;
  EXPECT_EQ(drv->dispatch().handled, 1u);
  EXPECT_EQ(handled_intid, 8197);
  EXPECT_EQ(icc->eoir1.values[0], 8197u);
  auto caps = pic.capabilities();
  ASSERT_TRUE(caps);
  EXPECT_TRUE(caps->supports_msi_mapping);
  EXPECT_EQ(caps->max_sources, 96u + 64u);
}

struct invalidation_counter final : gic::lpi_invalidator {
  reloco::cell<int> invalidations{0};
  reloco::result<void> invalidate_lpis() const noexcept override {
    invalidations.set(invalidations.get() + 1);
    return {};
  }
};

TEST_F(Gicv3LpiTest, WithoutDirectLpiTheInvalidatorIsCalled) {
  ASSERT_TRUE(init(with_world(gic::world::non_secure)));
  ASSERT_TRUE(init_lpis());
  invalidation_counter counter;
  drv->link_lpi_invalidator(counter);
  ASSERT_TRUE(drv->set_priority(8200, 0x30));
  EXPECT_EQ(counter.invalidations.get(), 1);
  EXPECT_EQ(props.bytes[8], gic::gicr::lpi_property(0x30, false));
  EXPECT_EQ(drv->set_pending(8200, true).error(), reloco::error::unsupported_operation);
  EXPECT_EQ(hw->invlpir.count, 0u);
}

TEST_F(Gicv3LpiTest, RefusesWhatItCannotDo) {
  ASSERT_TRUE(init(with_world(gic::world::non_secure)));
  dma_memory<2048> misaligned{0x4010'1000};
  EXPECT_EQ(drv->try_init_lpis({span_of(lpi_lines), props.buffer()}, misaligned.buffer()).error(),
            reloco::error::invalid_argument);
  dma_memory<4096> small{0x4000'0000};
  EXPECT_EQ(drv->try_init_lpis({span_of(lpi_lines), small.buffer()}, pending.buffer()).error(),
            reloco::error::invalid_argument);
  hw->preset(gicr + gic::gicr::ctlr, gic::gicr::ctlr_enable_lpis);
  EXPECT_EQ(init_lpis().error(), reloco::error::busy);
}

TEST_F(Gicv3LpiTest, SecureWorldHasNoLpis) {
  icc->level = gic::exception_level::el3;
  ASSERT_TRUE(init(with_world(gic::world::secure)));
  EXPECT_EQ(init_lpis().error(), reloco::error::permission_denied);
}

TEST_F(Gicv3LpiTest, RestoringACpuReenablesItsLpisKeepingPendingState) {
  ASSERT_TRUE(init(with_world(gic::world::non_secure)));
  ASSERT_TRUE(init_lpis());
  reloco::array<std::uint32_t, 14> cpu{};
  ASSERT_TRUE(drv->save_cpu(span_of(cpu)));
  hw->preset(gicr + gic::gicr::ctlr, 0); // Power lost.
  hw->preset(gicr + gic::gicr::pendbaser, 0);
  hw->preset(gicr + gic::gicr::pendbaser + 4, 0);
  pending.bytes[100] = 0x10; // An LPI pending when it went down.
  ASSERT_TRUE(drv->restore_cpu(reloco::span<const std::uint32_t>(cpu.data(), cpu.size())));
  EXPECT_NE(hw->at(gicr + gic::gicr::ctlr) & gic::gicr::ctlr_enable_lpis, 0u);
  EXPECT_EQ(hw->at(gicr + gic::gicr::pendbaser) & ~0xFFFu, 0x4010'0000u);
  EXPECT_EQ(hw->at(gicr + gic::gicr::pendbaser + 4), 0u); // No PTZ: the table is kept.
  EXPECT_EQ(pending.bytes[100], 0x10u);
}

// ============================================================================
// GICv3 ITS
// ============================================================================

struct RELOCO_OWNER Gicv3ItsTest : Gicv3LpiTest {
  dma_memory<4096> commands{0x5000'0000};
  dma_memory<4096> devices{0x5001'0000};
  dma_memory<4096> collections{0x5002'0000};
  dma_memory<256> itt{0x5003'0000};
  reloco::array<std::uint64_t, 4> targets{}; // One per cpus entry.
  its_t its{regs, gits, 0x0800'0000};

  void SetUp() override {
    Gicv3LpiTest::SetUp();
    hw->preset(gits + gic::gits::pidr2, 0x3B);
    hw->preset(gits + gic::gits::typer, 1u | (7u << gic::gits::typer_itt_entry_size_shift) |
                                            (15u << gic::gits::typer_id_bits_shift) |
                                            (15u << gic::gits::typer_dev_bits_shift));
    hw->preset(gits + gic::gits::baser + 4, (gic::gits::baser_type_devices << 24) | (7u << 16));
    hw->preset(gits + gic::gits::baser + 8 + 4, (gic::gits::baser_type_collections << 24) | (7u << 16));
    hw->its_queue = span_of(commands.bytes);
    ASSERT_TRUE(init(with_world(gic::world::non_secure)));
    ASSERT_TRUE(init_lpis());
  }
  reloco::result<void> init_its() {
    return its.try_init(*drv, {commands.buffer(), devices.buffer(), collections.buffer(), span_of(targets)});
  }
  [[nodiscard]] const its_command &last(std::size_t back = 0) const RELOCO_LIFETIMEBOUND {
    return hw->its_log[hw->its_count - 1 - back];
  }
};

TEST_F(Gicv3ItsTest, ProbesAndInitializes) {
  auto info = its.probe();
  ASSERT_TRUE(info);
  EXPECT_EQ(info->itt_entry_size, 8u);
  EXPECT_EQ(info->device_bits, 16u);
  EXPECT_EQ(info->event_bits, 16u);
  EXPECT_EQ(info->device_entry_size, 8u);
  EXPECT_EQ(info->collection_entry_size, 8u);
  EXPECT_FALSE(info->physical_targets);

  ASSERT_TRUE(init_its());
  const std::uint32_t shared = 1u << gic::gicr::baser_shareability_shift;
  EXPECT_EQ(hw->at(gits + gic::gits::cbaser), 0x5000'0000u | shared);
  EXPECT_NE(hw->at(gits + gic::gits::cbaser + 4) & (1u << 31), 0u);
  EXPECT_EQ(hw->at(gits + gic::gits::baser), 0x5001'0000u | shared);
  EXPECT_EQ(hw->at(gits + gic::gits::baser + 4) >> 24, 0x80u | gic::gits::baser_type_devices | (7u << 3));
  EXPECT_EQ(hw->at(gits + gic::gits::baser + 8), 0x5002'0000u | shared);
  EXPECT_NE(hw->at(gits + gic::gits::ctlr) & gic::gits::ctlr_enabled, 0u);
  EXPECT_EQ(its.device_capacity(), 512u);
  ASSERT_EQ(hw->its_count, 2u); // MAPC for CPU 0, then SYNC.
  EXPECT_EQ(hw->its_log[0][0], gic::gits::cmd::mapc);
  EXPECT_EQ(hw->its_log[0][2], (1ull << 63) | (0ull << 16) | 0u);
  EXPECT_EQ(hw->its_log[1][0], gic::gits::cmd::sync);
  EXPECT_EQ(its.doorbell(), 0x0800'0000u + gits + 0x1'0040u);
}

TEST_F(Gicv3ItsTest, MapsDevicesAndEventsAndRaisesThem) {
  ASSERT_TRUE(init_its());
  itt.bytes[3] = 0xEE;
  ASSERT_TRUE(its.map_device(7, 32, itt.buffer()));
  EXPECT_EQ(itt.bytes[3], 0u);
  EXPECT_EQ(last()[0], gic::gits::cmd::mapd | (7ull << 32));
  EXPECT_EQ(last()[1], 4u); // 5 EventID bits.
  EXPECT_EQ(last()[2], 0x5003'0000ull | (1ull << 63));

  ASSERT_TRUE(its.map_event(7, 3, 8197, 0));
  EXPECT_EQ(last(1)[0], gic::gits::cmd::mapti | (7ull << 32));
  EXPECT_EQ(last(1)[1], 3ull | (8197ull << 32));
  EXPECT_EQ(last(1)[2], 0u);
  EXPECT_EQ(last()[0], gic::gits::cmd::sync);

  ASSERT_TRUE(its.trigger(7, 3));
  EXPECT_EQ(last(1)[0], gic::gits::cmd::int_ | (7ull << 32));
  EXPECT_EQ(last(1)[1], 3u);

  ASSERT_TRUE(drv->set_enabled(8197, true)); // Through the ITS's invalidator: INVALL per collection.
  EXPECT_EQ(last(1)[0], gic::gits::cmd::invall);
  EXPECT_EQ(last(1)[2], 0u);

  ASSERT_TRUE(its.move_event(7, 3, 0));
  EXPECT_EQ(last(1)[0], gic::gits::cmd::movi | (7ull << 32));
  ASSERT_TRUE(its.unmap_event(7, 3));
  EXPECT_EQ(last(1)[0], gic::gits::cmd::discard | (7ull << 32));
  ASSERT_TRUE(its.unmap_device(7));
  EXPECT_EQ(last()[2], 0u);

  EXPECT_EQ(its.map_device(600, 32, itt.buffer()).error(), reloco::error::out_of_range);
  dma_memory<256> misaligned{0x5003'0010};
  EXPECT_EQ(its.map_device(8, 32, misaligned.buffer()).error(), reloco::error::invalid_argument);
  EXPECT_EQ(its.map_device(8, 64, itt.buffer()).error(), reloco::error::invalid_argument); // ITT too small.
  EXPECT_EQ(its.map_event(7, 3, 40, 0).error(), reloco::error::invalid_argument);          // Not an LPI.
}

TEST_F(Gicv3ItsTest, AStalledQueueIsAnError) {
  ASSERT_TRUE(init_its());
  hw->its_stall = true;
  EXPECT_EQ(its.trigger(1, 0).error(), reloco::error::io_error);
}

TEST_F(Gicv3ItsTest, NeedsLpis) {
  gicv3_t other(regs, gicd, gicr, fake_icc(&*icc));
  its_t lonely(regs, gits);
  EXPECT_EQ(
      lonely.try_init(other, {commands.buffer(), devices.buffer(), collections.buffer(), span_of(targets)}).error(),
      reloco::error::invalid_argument);
}

TEST_F(Gicv3ItsTest, ContextSurvivesPowerLoss) {
  ASSERT_TRUE(init_its());
  ASSERT_TRUE(its.map_device(7, 32, itt.buffer()));
  arm::gicv3_its_context ctx;
  ASSERT_TRUE(its.save(ctx));
  for (std::uint64_t a = gits; a < gits + 0x200; a += 4)
    if (a != gits + gic::gits::typer && a != gits + gic::gits::typer + 4)
      hw->preset(a,
                 a == gits + gic::gits::baser + 4 || a == gits + gic::gits::baser + 12 ? hw->at(a) & 0x071F'0000u : 0);
  const std::size_t before = hw->its_count;
  ASSERT_TRUE(its.restore(ctx));
  EXPECT_EQ(hw->at(gits + gic::gits::cbaser), 0x5000'0000u | (1u << gic::gicr::baser_shareability_shift));
  EXPECT_EQ(hw->at(gits + gic::gits::baser) & ~0xFFFu, 0x5001'0000u);
  EXPECT_NE(hw->at(gits + gic::gits::ctlr) & gic::gits::ctlr_enabled, 0u);
  ASSERT_EQ(hw->its_count, before + 2); // Collections mapped again.
  EXPECT_EQ(hw->its_log[before][0], gic::gits::cmd::mapc);
  ASSERT_TRUE(its.trigger(7, 0)); // The queue runs from its start again.
}

// ============================================================================
// Hypervisor interfaces
// ============================================================================

struct Gicv2HypTest : ::testing::Test {
  fake_gic hw;
  structo::io_space_ref<structo::device_io_space> regs{hw};
  arm::gicv2_hyp<no_sync> hyp{regs, gich};

  void SetUp() override { hw.preset(gich + gic::gich::vtr, 3u | (4u << 26) | (4u << 29)); }
};

TEST_F(Gicv2HypTest, InjectsRetiresSavesAndRestores) {
  auto info = hyp.probe();
  ASSERT_TRUE(info);
  EXPECT_EQ(info->list_regs, 4u);
  EXPECT_EQ(info->pri_bits, 5u);
  ASSERT_TRUE(hyp.try_init(gic::vgic::hcr_uie));
  EXPECT_EQ(hw.at(gich + gic::gich::hcr), gic::vgic::hcr_en | gic::vgic::hcr_uie);

  gic::virtual_interrupt v;
  v.vintid = 27;
  v.eoi_maintenance = true;
  for (std::uint32_t n = 0; n < 4; ++n) {
    auto lr = hyp.inject(v);
    ASSERT_TRUE(lr);
    EXPECT_EQ(*lr, n);
  }
  EXPECT_EQ(hyp.inject(v).error(), reloco::error::resource_exhausted);
  auto back = hyp.read_lr(2);
  ASSERT_TRUE(back);
  EXPECT_EQ(*back, v);

  hw.preset(gich + gic::gich::misr, gic::vgic::misr_eoi);
  hw.preset(gich + gic::gich::eisr0, 0b0100);
  auto m = hyp.maintenance();
  ASSERT_TRUE(m);
  EXPECT_EQ(m->misr, gic::vgic::misr_eoi);
  EXPECT_EQ(m->eoi_lrs, 0b0100u);
  EXPECT_EQ(m->empty_lrs, 0u);
  ASSERT_TRUE(hyp.retire(m->eoi_lrs));
  auto empty = hyp.empty_lrs();
  ASSERT_TRUE(empty);
  EXPECT_EQ(*empty, 0b0100u);

  reloco::array<std::uint64_t, 4> lrs{};
  gic::vcpu_state state;
  state.lrs = span_of(lrs);
  hw.preset(gich + gic::gich::apr, 0x8);
  ASSERT_TRUE(hyp.set_vmcr(gic::gich::vmcr_grp1_en));
  ASSERT_TRUE(hyp.save(state));
  EXPECT_EQ(hw.at(gich + gic::gich::hcr), 0u);
  for (std::uint32_t n = 0; n < 4; ++n)
    ASSERT_TRUE(hyp.clear_lr(n));
  ASSERT_TRUE(hyp.set_vmcr(0));
  hw.preset(gich + gic::gich::apr, 0);
  ASSERT_TRUE(hyp.restore(state));
  EXPECT_EQ(hw.at(gich + gic::gich::hcr), gic::vgic::hcr_en | gic::vgic::hcr_uie);
  EXPECT_EQ(hw.at(gich + gic::gich::vmcr), gic::gich::vmcr_grp1_en);
  EXPECT_EQ(hw.at(gich + gic::gich::apr), 0x8u);
  auto lr0 = hyp.read_lr(0);
  ASSERT_TRUE(lr0);
  EXPECT_EQ(*lr0, v);
  auto lr2 = hyp.read_lr(2);
  ASSERT_TRUE(lr2);
  const gic::virtual_interrupt cleared{0, 0, false, gic::lr_state::invalid};
  EXPECT_EQ(*lr2, cleared);

  reloco::array<std::uint64_t, 2> too_few{};
  gic::vcpu_state short_state;
  short_state.lrs = span_of(too_few);
  EXPECT_EQ(hyp.save(short_state).error(), reloco::error::invalid_argument);
  EXPECT_EQ(hyp.read_lr(4).error(), reloco::error::out_of_range);
}

struct ich_state {
  std::uint64_t hcr = 0;
  std::uint64_t vtr = 3u | (5u << 26) | (4u << 29); // 4 LRs, 6 preemption bits: two APRs per group.
  std::uint64_t vmcr = 0;
  std::uint64_t misr = 0;
  std::uint64_t eisr = 0;
  reloco::array<std::uint32_t, 4> ap0r{};
  reloco::array<std::uint32_t, 4> ap1r{};
  reloco::array<std::uint64_t, 16> lr{};
};

class fake_ich {
public:
  explicit fake_ich(ich_state *s RELOCO_LIFETIMEBOUND = nullptr) noexcept : s_(s) {}
  std::uint64_t read_hcr() const noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { return s_->hcr; }
  }
  void write_hcr(std::uint64_t v) noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { s_->hcr = v; }
  }
  std::uint64_t read_vtr() const noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { return s_->vtr; }
  }
  std::uint64_t read_vmcr() const noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { return s_->vmcr; }
  }
  void write_vmcr(std::uint64_t v) noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { s_->vmcr = v; }
  }
  std::uint64_t read_misr() const noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { return s_->misr; }
  }
  std::uint64_t read_eisr() const noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { return s_->eisr; }
  }
  std::uint64_t read_elrsr() const noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") {
      std::uint64_t empty = 0;
      for (std::uint32_t n = 0; n < 16; ++n)
        if ((s_->lr[n] >> gic::ich::lr_state_shift) == 0)
          empty |= std::uint64_t{1} << n;
      return empty;
    }
  }
  std::uint32_t read_ap0r(std::uint32_t n) const noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { return s_->ap0r[n]; }
  }
  void write_ap0r(std::uint32_t n, std::uint32_t v) noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { s_->ap0r[n] = v; }
  }
  std::uint32_t read_ap1r(std::uint32_t n) const noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { return s_->ap1r[n]; }
  }
  void write_ap1r(std::uint32_t n, std::uint32_t v) noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { s_->ap1r[n] = v; }
  }
  std::uint64_t read_lr(std::uint32_t n) const noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { return s_->lr[n]; }
  }
  void write_lr(std::uint32_t n, std::uint64_t v) noexcept {
    RELOCO_UNSAFE("the handle holds the fixture's register state, which outlives it") { s_->lr[n] = v; }
  }

private:
  ich_state *s_;
};

struct Gicv3HypTest : ::testing::Test {
  ich_state ich;
  arm::gicv3_hyp<fake_ich, no_sync> hyp{fake_ich(&ich)};
};

TEST_F(Gicv3HypTest, InjectsRetiresSavesAndRestores) {
  const gic::hyp_info info = hyp.probe();
  EXPECT_EQ(info.list_regs, 4u);
  EXPECT_EQ(info.pre_bits, 6u);
  EXPECT_EQ(info.apr_regs, 2u);
  ich.lr[1] = 0xDEAD;
  ich.ap1r[1] = 7;
  ASSERT_TRUE(hyp.try_init());
  EXPECT_EQ(ich.lr[1], 0u);
  EXPECT_EQ(ich.ap1r[1], 0u);
  EXPECT_EQ(ich.hcr, gic::vgic::hcr_en);

  gic::virtual_interrupt hw_irq;
  hw_irq.vintid = 4101; // An extended SPI forwarded as itself.
  hw_irq.hw = true;
  hw_irq.pintid = 4101;
  auto lr = hyp.inject(hw_irq);
  ASSERT_TRUE(lr);
  EXPECT_EQ(*lr, 0u);
  const auto encoded = gic::detail::encode_lr_v3(hw_irq);
  ASSERT_TRUE(encoded);
  EXPECT_EQ(ich.lr[0], *encoded);

  ich.misr = gic::vgic::misr_eoi;
  ich.eisr = 0b1;
  const gic::maintenance_status m = hyp.maintenance();
  EXPECT_EQ(m.eoi_lrs, 1u);
  EXPECT_EQ(m.empty_lrs, 0b1110u);
  ASSERT_TRUE(hyp.retire(m.eoi_lrs));
  EXPECT_EQ(ich.lr[0], 0u);

  ASSERT_TRUE(hyp.inject(hw_irq));
  ich.ap1r[1] = 0x40;
  ich.vmcr = gic::ich::vmcr_eng1;
  reloco::array<std::uint64_t, 4> lrs{};
  gic::vcpu_state state;
  state.lrs = span_of(lrs);
  ASSERT_TRUE(hyp.save(state));
  EXPECT_EQ(ich.hcr, 0u);
  ich = ich_state{};
  ASSERT_TRUE(hyp.restore(state));
  EXPECT_EQ(ich.hcr, gic::vgic::hcr_en);
  EXPECT_EQ(ich.vmcr, gic::ich::vmcr_eng1);
  EXPECT_EQ(ich.ap1r[1], 0x40u);
  EXPECT_EQ(gic::detail::decode_lr_v3(ich.lr[0]), hw_irq);
}

} // namespace
