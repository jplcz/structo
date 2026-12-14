// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// The GICv2 and GICv3 drivers against a register file standing in for the GIC: what they program in each world,
// how they acknowledge and end interrupts, route and send SGIs, and how they refuse what a world may not do.
// examples/baremetal_qemu_virt_gic runs the same drivers on QEMU's GIC models, on AArch64 and AArch32.

#include <gtest/gtest.h>

#include <structo/arch/arm/gicv2.hpp>
#include <structo/arch/arm/gicv3.hpp>
#include <structo/hw/irqc_ref.hpp>
#include <structo/io_space_ref.hpp>

#include <reloco/array.hpp>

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
constexpr std::uint64_t gicc = 0x1'0000;
constexpr std::uint64_t gicr = 0x2'0000; // Two redistributors, 128 KiB apart.
constexpr std::uint64_t space_size = 0x6'0000;

/** A fixed-capacity log of 64-bit values. */
struct value_log {
  reloco::array<std::uint64_t, 64> values{};
  std::size_t count = 0;
  void add(std::uint64_t v) noexcept {
    if (count < values.size())
      values[count++] = v;
  }
};

/**
 * Plain storage, except: the set/clear register pairs (enable, pending, active) of the distributor and of each
 * redistributor's SGI frame share one state word; `GICC_IAR` pops a queue and `GICC_EOIR`/`GICD_SGIR` are logged;
 * `GICR_WAKER.ChildrenAsleep` follows `ProcessorSleep`; `GICD_ITARGETSR0..7` read back this CPU (interface 0).
 */
struct fake_gic {
  reloco::array<std::uint32_t, space_size / 4> words{};
  reloco::array<std::uint32_t, 16> iar_queue{};
  std::size_t iar_head = 0;
  std::size_t iar_tail = 0;
  value_log eoi;
  value_log sgir;

  void preset(std::uint64_t addr, std::uint32_t value) noexcept { words[addr / 4] = value; }
  [[nodiscard]] std::uint32_t at(std::uint64_t addr) const noexcept { return words[addr / 4]; }
  void queue_iar(std::uint32_t raw) noexcept { iar_queue[iar_tail++ % iar_queue.size()] = raw; }

  /** The offset of @p addr inside an interrupt-register frame (GICD, or a GICR SGI_base), or ~0. */
  [[nodiscard]] static std::uint64_t frame_offset(std::uint64_t addr) noexcept {
    if (addr < gicc)
      return addr - gicd;
    if (addr >= gicr && ((addr - gicr) % 0x2'0000) >= 0x1'0000)
      return (addr - gicr) % 0x1'0000;
    return ~std::uint64_t{0};
  }

  [[nodiscard]] std::uint32_t read32(std::uint64_t addr) noexcept {
    const std::uint64_t off = frame_offset(addr);
    if (off >= 0x180 && off < 0x400 && ((off - 0x100) / 0x80) % 2 == 1)
      return at(addr - 0x80); // ICENABLER/ICPENDR/ICACTIVER read the state.
    if (addr == gicc + gic::gicc::iar) {
      if (iar_head == iar_tail)
        return gic::spurious;
      return iar_queue[iar_head++ % iar_queue.size()];
    }
    if (addr >= gicr && (addr - gicr) % 0x2'0000 == gic::gicr::waker) {
      const std::uint32_t w = at(addr);
      return (w & gic::gicr::waker_processor_sleep) != 0 ? (w | gic::gicr::waker_children_asleep)
                                                         : (w & ~gic::gicr::waker_children_asleep);
    }
    return at(addr);
  }

  void write32(std::uint64_t addr, std::uint32_t value) noexcept {
    const std::uint64_t off = frame_offset(addr);
    if (off >= 0x100 && off < 0x400) {
      if (((off - 0x100) / 0x80) % 2 == 0)
        words[addr / 4] |= value; // ISENABLER/ISPENDR/ISACTIVER
      else
        words[(addr - 0x80) / 4] &= ~value;
      return;
    }
    if (addr == gicc + gic::gicc::eoir) {
      eoi.add(value);
      return;
    }
    if (addr == gicd + gic::gicd::sgir) {
      sgir.add(value);
      return;
    }
    if (addr >= gicd + gic::gicd::itargetsr && addr < gicd + gic::gicd::itargetsr + 32)
      return; // Read-only.
    words[addr / 4] = value;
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
  explicit fake_icc(icc_state *s = nullptr) noexcept : s_(s) {}

  el exception_level() const noexcept { return s_->level; }
  std::uint64_t mpidr() const noexcept { return s_->mpidr; }
  std::uint64_t read_sre(el l) const noexcept { return s_->sre[static_cast<std::size_t>(l)]; }
  void write_sre(el l, std::uint64_t v) noexcept {
    s_->sre[static_cast<std::size_t>(l)] = s_->sre_sticks ? v : (v & ~gic::icc::sre_sre);
  }
  void write_pmr(std::uint32_t v) noexcept { s_->pmr = v; }
  std::uint64_t read_ctlr() const noexcept { return s_->ctlr; }
  void write_ctlr(std::uint64_t v) noexcept { s_->ctlr = v; }
  std::uint64_t read_ctlr_el3() const noexcept { return s_->ctlr_el3; }
  void write_ctlr_el3(std::uint64_t v) noexcept { s_->ctlr_el3 = v; }
  void write_igrpen0(std::uint32_t v) noexcept { s_->igrpen0 = v; }
  void write_igrpen1(std::uint32_t v) noexcept { s_->igrpen1 = v; }
  std::uint64_t read_igrpen1_el3() const noexcept { return s_->igrpen1_el3; }
  void write_igrpen1_el3(std::uint64_t v) noexcept { s_->igrpen1_el3 = v; }
  std::uint32_t read_iar0() noexcept { return pop(s_->iar0, s_->iar0_count); }
  std::uint32_t read_iar1() noexcept { return pop(s_->iar1, s_->iar1_count); }
  void write_eoir0(std::uint32_t v) noexcept { s_->eoir0.add(v); }
  void write_eoir1(std::uint32_t v) noexcept { s_->eoir1.add(v); }
  void write_sgi0r(std::uint64_t v) noexcept { s_->sgi0r.add(v); }
  void write_sgi1r(std::uint64_t v) noexcept { s_->sgi1r.add(v); }
  void write_asgi1r(std::uint64_t v) noexcept { s_->asgi1r.add(v); }

private:
  icc_state *s_;
};

struct no_sync {
  static void before_sgi() noexcept {}
  static void isb() noexcept {}
};

using gicv2_t = arm::gicv2<96, no_sync>;
using gicv3_t = arm::gicv3<fake_icc, 96, 4, no_sync>;

constexpr irq_config level{irq_trigger::level, irq_polarity::active_high};
constexpr irq_config edge{irq_trigger::edge, irq_polarity::active_high};

int handled_intid = -1;
void on_irq(irq_source &s) noexcept { handled_intid = static_cast<int>(s.irq()); }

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
  const std::uint32_t spi_level[] = {0, 1, 4};
  auto spi = gic::decode_fdt(reloco::span<const std::uint32_t>(spi_level, 3));
  ASSERT_TRUE(spi);
  EXPECT_EQ(spi->intid, 33u);
  EXPECT_EQ(spi->trigger, level);

  const std::uint32_t ppi_edge[] = {1, 11, 0x0F01}; // GICv2 CPU mask in [15:8], ignored.
  auto ppi = gic::decode_fdt(reloco::span<const std::uint32_t>(ppi_edge, 3));
  ASSERT_TRUE(ppi);
  EXPECT_EQ(ppi->intid, 27u);
  EXPECT_EQ(ppi->trigger, edge);

  const std::uint32_t too_short[] = {0, 1};
  EXPECT_FALSE(gic::decode_fdt(reloco::span<const std::uint32_t>(too_short, 2)));
  const std::uint32_t extended[] = {2, 0, 4};
  EXPECT_FALSE(gic::decode_fdt(reloco::span<const std::uint32_t>(extended, 3)));
  const std::uint32_t ppi_out_of_range[] = {1, 16, 4};
  EXPECT_FALSE(gic::decode_fdt(reloco::span<const std::uint32_t>(ppi_out_of_range, 3)));
  const std::uint32_t spi_out_of_range[] = {0, 988, 4};
  EXPECT_FALSE(gic::decode_fdt(reloco::span<const std::uint32_t>(spi_out_of_range, 3)));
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
  fake_gic hw;
  structo::io_space_ref<structo::device_io_space> regs{hw};
  gicv2_t drv{regs, gicd, gicc};

  void SetUp() override {
    handled_intid = -1;
    hw.preset(gicd + gic::gicd::pidr2_v2, 0x2B); // ArchRev 2
    hw.preset(gicd + gic::gicd::typer, 0x02);    // 96 lines, no Security Extensions
    for (std::uint32_t i = 0; i < 32; i += 4)
      hw.preset(gicd + gic::gicd::itargetsr + i, 0x01010101u);
  }
  void two_security_states() { hw.preset(gicd + gic::gicd::typer, 0x02 | gic::gicd::typer_security_extn); }
};

TEST_F(Gicv2Test, RejectsSomethingElse) {
  hw.preset(gicd + gic::gicd::pidr2_v2, 0x3B);
  auto r = drv.try_init(gic::config{});
  ASSERT_FALSE(r);
  EXPECT_EQ(r.error(), reloco::error::not_found);
}

TEST_F(Gicv2Test, SingleSecurityStateUsesGroup0AsIrq) {
  ASSERT_TRUE(drv.try_init(with_world(gic::world::non_secure)));
  EXPECT_FALSE(drv.two_security_states());
  EXPECT_EQ(drv.lines(), 96u);
  EXPECT_EQ(hw.at(gicd + gic::gicd::ctlr), gic::gicd::ctlr_v2_enable_grp0 | gic::gicd::ctlr_v2_enable_grp1);
  EXPECT_EQ(hw.at(gicd + gic::gicd::igroupr + 4), 0u); // SPIs 32..63 in Group 0
  EXPECT_EQ(hw.at(gicd + gic::gicd::ipriorityr + 32), 0xA0A0A0A0u);
  EXPECT_EQ(hw.at(gicd + gic::gicd::itargetsr + 32), 0x01010101u); // Routed to this CPU
  const std::uint32_t ctlr = hw.at(gicc + gic::gicc::ctlr);
  EXPECT_NE(ctlr & gic::gicc::ctlr_s_enable_grp0, 0u);
  EXPECT_NE(ctlr & gic::gicc::ctlr_s_ack_ctl, 0u);
  EXPECT_EQ(ctlr & gic::gicc::ctlr_s_fiq_en, 0u); // automatic: IRQ with one Security state
  EXPECT_EQ(hw.at(gicc + gic::gicc::pmr), 0xFFu);
  EXPECT_EQ(drv.own_group(), gic::group0);
}

TEST_F(Gicv2Test, SecureWorldLeavesEverythingToNonSecureAndTakesGroup0AsFiq) {
  two_security_states();
  ASSERT_TRUE(drv.try_init(with_world(gic::world::secure)));
  EXPECT_TRUE(drv.two_security_states());
  EXPECT_EQ(hw.at(gicd + gic::gicd::igroupr), 0xFFFFFFFFu);     // SGIs/PPIs: Group 1
  EXPECT_EQ(hw.at(gicd + gic::gicd::igroupr + 8), 0xFFFFFFFFu); // SPIs: Group 1
  const std::uint32_t ctlr = hw.at(gicc + gic::gicc::ctlr);
  EXPECT_NE(ctlr & gic::gicc::ctlr_s_enable_grp0, 0u);
  EXPECT_NE(ctlr & gic::gicc::ctlr_s_fiq_en, 0u);
  EXPECT_EQ(ctlr & gic::gicc::ctlr_s_enable_grp1, 0u); // The Non-secure world enables its own group.
  EXPECT_EQ(ctlr & gic::gicc::ctlr_s_ack_ctl, 0u);

  irqc_ref pic(drv);
  auto src = pic.map_intr(irq_map_data::from_gsi(40));
  ASSERT_TRUE(src);
  ASSERT_TRUE(pic.setup_intr(*src, edge, on_irq));
  EXPECT_EQ(src->get().security_domain(), gic::group0);
  EXPECT_EQ(hw.at(gicd + gic::gicd::igroupr + 4) & gic::bit_mask(40), 0u);         // Claimed: Group 0
  EXPECT_EQ(hw.read8(gicd + gic::gicd::ipriorityr + 40), 0x40u);                   // secure_priority
  EXPECT_NE(hw.at(gicd + gic::gicd::icfgr + 8) & (2u << gic::pair_shift(40)), 0u); // Edge
  EXPECT_NE(hw.at(gicd + gic::gicd::isenabler + 4) & gic::bit_mask(40), 0u);

  ASSERT_TRUE(pic.assign_security_domain(*src, gic::group1_non_secure));
  EXPECT_NE(hw.at(gicd + gic::gicd::igroupr + 4) & gic::bit_mask(40), 0u);
  EXPECT_EQ(hw.read8(gicd + gic::gicd::ipriorityr + 40), 0xA0u);
  auto g = drv.group(40);
  ASSERT_TRUE(g);
  EXPECT_EQ(*g, gic::group1_non_secure);
  EXPECT_EQ(pic.assign_security_domain(*src, gic::group1_secure).error(), reloco::error::invalid_argument);
}

TEST_F(Gicv2Test, NonSecureWorldOwnsOnlyGroup1) {
  two_security_states();
  ASSERT_TRUE(drv.try_init(with_world(gic::world::non_secure)));
  EXPECT_EQ(hw.at(gicd + gic::gicd::ctlr), gic::gicd::ctlr_v2_ns_enable);
  EXPECT_EQ(hw.at(gicc + gic::gicc::ctlr) & gic::gicc::ctlr_ns_enable_grp1, gic::gicc::ctlr_ns_enable_grp1);
  EXPECT_EQ(drv.own_group(), gic::group1_non_secure);
  EXPECT_EQ(drv.set_group(40, gic::group0).error(), reloco::error::permission_denied);
  EXPECT_TRUE(drv.set_group(40, gic::group1_non_secure));
  auto caps = drv.capabilities();
  ASSERT_TRUE(caps);
  EXPECT_FALSE(caps->supports_security_domains);
  const std::uint64_t self = 1;
  EXPECT_EQ(drv.send_sgi(1, reloco::span<const std::uint64_t>(&self, 1), gic::group0).error(),
            reloco::error::permission_denied);
}

TEST_F(Gicv2Test, MapsDevicetreeAndRejectsWhatItCannotDo) {
  ASSERT_TRUE(drv.try_init(gic::config{}));
  irqc_ref pic(drv);
  const std::uint32_t cells[] = {0, 1, 4};
  auto data = irq_map_data::try_from_fdt(reloco::span<const std::uint32_t>(cells, 3));
  ASSERT_TRUE(data);
  auto src = pic.map_intr(*data);
  ASSERT_TRUE(src);
  EXPECT_EQ(src->get().irq(), 33u);
  EXPECT_EQ(src->get().config(), level);
  EXPECT_EQ(pic.map_intr(irq_map_data::from_gsi(96)).error(), reloco::error::not_found);
  EXPECT_EQ(pic.map_intr(irq_map_data::from_msi(1)).error(), reloco::error::unsupported_operation);
  EXPECT_EQ(pic.setup_intr(*src, {irq_trigger::level, irq_polarity::active_low}, on_irq).error(),
            reloco::error::invalid_argument);
  EXPECT_EQ(drv.set_pending(3, true).error(), reloco::error::invalid_argument); // SGIs are sent, not pended.
  EXPECT_EQ(drv.set_target(20, 0).error(), reloco::error::invalid_argument);    // PPIs are not routed.
  EXPECT_EQ(drv.set_target(40, 5).error(), reloco::error::not_found);           // CPU 5 never initialized.
}

TEST_F(Gicv2Test, DispatchEndsEveryInterruptWithItsRawValue) {
  ASSERT_TRUE(drv.try_init(gic::config{}));
  irqc_ref pic(drv);
  auto sgi = pic.map_intr(irq_map_data::from_gsi(1));
  ASSERT_TRUE(sgi);
  ASSERT_TRUE(pic.setup_intr(*sgi, edge, on_irq));
  hw.queue_iar((2u << gic::gicc::iar_cpuid_shift) | 1u); // SGI 1 from CPU interface 2
  hw.queue_iar(50);                                      // No handler
  const gic::dispatch_result r = drv.dispatch();
  EXPECT_EQ(r.handled, 1u);
  EXPECT_EQ(r.unhandled, 1u);
  EXPECT_EQ(handled_intid, 1);
  ASSERT_EQ(hw.eoi.count, 2u);
  EXPECT_EQ(hw.eoi.values[0], (2u << gic::gicc::iar_cpuid_shift) | 1u);
  EXPECT_EQ(hw.eoi.values[1], 50u);
}

TEST_F(Gicv2Test, SendsSgisToCpuInterfaces) {
  two_security_states();
  ASSERT_TRUE(drv.try_init(with_world(gic::world::secure)));
  const std::uint64_t self = 1;
  ASSERT_TRUE(drv.send_sgi(3, reloco::span<const std::uint64_t>(&self, 1), gic::group1_non_secure));
  ASSERT_EQ(hw.sgir.count, 1u);
  EXPECT_EQ(hw.sgir.values[0], (1u << gic::gicd::sgir_targets_shift) | gic::gicd::sgir_nsatt | 3u);
  ASSERT_TRUE(drv.send_sgi_to_self(4));
  EXPECT_EQ(hw.sgir.values[1], gic::gicd::sgir_filter_self | 4u);
  EXPECT_EQ(drv.send_sgi(16, reloco::span<const std::uint64_t>(&self, 1), gic::group0).error(),
            reloco::error::out_of_range);
  const std::uint64_t nobody = 0x2; // CPU 1 never ran try_init_cpu: nothing is sent.
  ASSERT_TRUE(drv.send_sgi(3, reloco::span<const std::uint64_t>(&nobody, 1), gic::group0));
  EXPECT_EQ(hw.sgir.count, 2u);
}

// ============================================================================
// GICv3
// ============================================================================

struct Gicv3Test : ::testing::Test {
  fake_gic hw;
  icc_state icc;
  structo::io_space_ref<structo::device_io_space> regs{hw};
  gicv3_t drv{regs, gicd, gicr, fake_icc(&icc)};

  void SetUp() override {
    handled_intid = -1;
    hw.preset(gicd + gic::gicd::pidr2_v3, 0x3B);
    hw.preset(gicd + gic::gicd::typer, 0x02 | gic::gicd::typer_security_extn);
    // Redistributor 0: MPIDR 0.0.0.0; redistributor 1: 0.0.1.0, the last one.
    for (std::uint64_t rd : {gicr, gicr + 0x2'0000}) {
      hw.preset(rd + gic::gicr::pidr2, 0x3B);
      hw.preset(rd + gic::gicr::waker, gic::gicr::waker_processor_sleep);
    }
    hw.preset(gicr + 0x2'0000 + gic::gicr::typer, static_cast<std::uint32_t>(gic::gicr::typer_last));
    hw.preset(gicr + 0x2'0000 + gic::gicr::typer + 4, 0x0000'0100u);
  }
  void single_security_state() { hw.preset(gicd + gic::gicd::typer, 0x02); }
};

TEST_F(Gicv3Test, NonSecureEl1) {
  ASSERT_TRUE(drv.try_init(with_world(gic::world::non_secure)));
  EXPECT_TRUE(drv.two_security_states());
  EXPECT_EQ(hw.at(gicd + gic::gicd::ctlr), gic::gicd::ctlr_ns_are_ns | gic::gicd::ctlr_ns_enable_grp1a);
  EXPECT_EQ(hw.at(gicr + gic::gicr::waker) & gic::gicr::waker_processor_sleep, 0u); // Woken
  EXPECT_NE(icc.sre[1] & gic::icc::sre_sre, 0u);
  EXPECT_EQ(icc.pmr, 0xFFu);
  EXPECT_EQ(icc.ctlr & gic::icc::ctlr_eoimode, 0u);
  EXPECT_EQ(icc.igrpen1, 1u);
  EXPECT_EQ(icc.igrpen0, 0u);
  EXPECT_EQ(drv.own_group(), gic::group1_non_secure);
  EXPECT_EQ(drv.set_group(40, gic::group1_secure).error(), reloco::error::permission_denied);
}

TEST_F(Gicv3Test, SecureEl3OwnsGroup0AndRoutesToItsCpu) {
  icc.level = gic::exception_level::el3;
  ASSERT_TRUE(drv.try_init(with_world(gic::world::secure)));
  EXPECT_EQ(hw.at(gicd + gic::gicd::ctlr), gic::gicd::ctlr_s_are_s | gic::gicd::ctlr_s_are_ns |
                                               gic::gicd::ctlr_s_enable_grp0 | gic::gicd::ctlr_s_enable_grp1s);
  EXPECT_EQ(hw.at(gicd + gic::gicd::igroupr + 4), 0xFFFFFFFFu); // SPIs to Non-secure Group 1
  EXPECT_EQ(hw.at(gicd + gic::gicd::igrpmodr + 4), 0u);
  EXPECT_NE(icc.sre[3] & gic::icc::sre_enable, 0u); // Lower levels may use the system registers.
  EXPECT_NE(icc.sre[1] & gic::icc::sre_sre, 0u);
  EXPECT_EQ(icc.ctlr_el3 & gic::icc::ctlr_el3_eoimode_el3, 0u);
  EXPECT_EQ(icc.igrpen0, 1u);
  EXPECT_NE(icc.igrpen1_el3 & gic::icc::igrpen1_el3_enable_grp1s, 0u);
  EXPECT_EQ(drv.own_group(), gic::group0);

  irqc_ref pic(drv);
  auto spi = pic.map_intr(irq_map_data::from_gsi(40));
  ASSERT_TRUE(spi);
  ASSERT_TRUE(pic.setup_intr(*spi, level, on_irq));
  EXPECT_EQ(hw.at(gicd + gic::gicd::igroupr + 4) & gic::bit_mask(40), 0u);
  EXPECT_EQ(hw.at(gicd + gic::gicd::irouter_of(40)), 0u); // MPIDR 0, IRM clear
  EXPECT_EQ(hw.at(gicd + gic::gicd::irouter_of(40) + 4), 0u);

  ASSERT_TRUE(pic.assign_security_domain(*spi, gic::group1_secure));
  EXPECT_NE(hw.at(gicd + gic::gicd::igroupr + 4) & gic::bit_mask(40), 0u);
  EXPECT_NE(hw.at(gicd + gic::gicd::igrpmodr + 4) & gic::bit_mask(40), 0u);
  auto g = drv.group(40);
  ASSERT_TRUE(g);
  EXPECT_EQ(*g, gic::group1_secure);
}

TEST_F(Gicv3Test, SecureEl1OwnsSecureGroup1) {
  icc.level = gic::exception_level::el1;
  ASSERT_TRUE(drv.try_init(with_world(gic::world::secure)));
  EXPECT_EQ(drv.own_group(), gic::group1_secure);
  EXPECT_EQ(icc.igrpen1, 1u);
  EXPECT_EQ(icc.igrpen0, 0u);
}

TEST_F(Gicv3Test, PrivateInterruptsGoToTheCallersRedistributor) {
  ASSERT_TRUE(drv.try_init(with_world(gic::world::non_secure), 0));
  icc.mpidr = 0x100; // Now running on the second CPU.
  ASSERT_TRUE(drv.try_init_cpu(1));
  EXPECT_EQ(hw.at(gicr + 0x2'0000 + gic::gicr::waker) & gic::gicr::waker_processor_sleep, 0u);
  ASSERT_TRUE(drv.set_enabled(27, true));
  const std::uint64_t sgi_frame_1 = gicr + 0x2'0000 + gic::gicr::sgi_frame;
  EXPECT_NE(hw.at(sgi_frame_1 + gic::gicr::isenabler0) & gic::bit_mask(27), 0u);
  EXPECT_EQ(hw.at(gicr + gic::gicr::sgi_frame + gic::gicr::isenabler0) & gic::bit_mask(27), 0u);
  ASSERT_TRUE(drv.set_target(40, 1));
  EXPECT_EQ(hw.at(gicd + gic::gicd::irouter_of(40)), 0x100u);

  icc.mpidr = 0x200; // A CPU with no redistributor.
  EXPECT_EQ(drv.try_init_cpu(2).error(), reloco::error::not_found);
  EXPECT_EQ(drv.set_enabled(27, true).error(), reloco::error::invalid_argument);
}

TEST_F(Gicv3Test, SgisAreSentOncePerClusterThroughTheRightRegister) {
  icc.level = gic::exception_level::el3;
  ASSERT_TRUE(drv.try_init(with_world(gic::world::secure), 0));
  icc.mpidr = 0x100;
  ASSERT_TRUE(drv.try_init_cpu(1));
  icc.mpidr = 0;
  const std::uint64_t both = 0x3;
  ASSERT_TRUE(drv.send_sgi(5, reloco::span<const std::uint64_t>(&both, 1), gic::group1_non_secure));
  ASSERT_EQ(icc.asgi1r.count, 2u); // From the Secure world, Non-secure Group 1 is the "other" group.
  EXPECT_EQ(icc.asgi1r.values[0], gic::icc::sgir_value(0, 0, 0x1, 5));
  EXPECT_EQ(icc.asgi1r.values[1], gic::icc::sgir_value(0x100, 0, 0x1, 5));
  ASSERT_TRUE(drv.send_sgi(6, reloco::span<const std::uint64_t>(&both, 1), gic::group0));
  EXPECT_EQ(icc.sgi0r.count, 2u);
  ASSERT_TRUE(drv.send_sgi(7, reloco::span<const std::uint64_t>(&both, 1), gic::group1_secure));
  EXPECT_EQ(icc.sgi1r.count, 2u);
  ASSERT_TRUE(drv.send_sgi_to_self(8));
  EXPECT_EQ(icc.sgi0r.count, 3u); // Own group at EL3: Group 0.
}

TEST_F(Gicv3Test, SingleSecurityStateAcknowledgesBothGroups) {
  single_security_state();
  ASSERT_TRUE(drv.try_init(with_world(gic::world::non_secure)));
  EXPECT_FALSE(drv.two_security_states());
  EXPECT_EQ(hw.at(gicd + gic::gicd::ctlr),
            gic::gicd::ctlr_ds_are | gic::gicd::ctlr_ds_enable_grp0 | gic::gicd::ctlr_ds_enable_grp1);
  EXPECT_EQ(icc.igrpen0, 1u);
  EXPECT_EQ(icc.igrpen1, 1u);
  EXPECT_EQ(drv.set_group(40, gic::group1_secure).error(), reloco::error::invalid_argument);

  irqc_ref pic(drv);
  auto a = pic.map_intr(irq_map_data::from_gsi(40));
  auto b = pic.map_intr(irq_map_data::from_gsi(41));
  ASSERT_TRUE(a && b);
  ASSERT_TRUE(pic.setup_intr(*a, level, on_irq));
  ASSERT_TRUE(pic.setup_intr(*b, level, on_irq));
  icc.iar1[icc.iar1_count++] = 40;
  icc.iar0[icc.iar0_count++] = 41; // Group 0 is taken once Group 1 has nothing.
  const gic::dispatch_result r = drv.dispatch();
  EXPECT_EQ(r.handled, 2u);
  ASSERT_EQ(icc.eoir1.count, 1u);
  EXPECT_EQ(icc.eoir1.values[0], 40u);
  ASSERT_EQ(icc.eoir0.count, 1u);
  EXPECT_EQ(icc.eoir0.values[0], 41u);
}

TEST_F(Gicv3Test, FailsWithoutSystemRegisterAccess) {
  icc.sre_sticks = false;
  EXPECT_EQ(drv.try_init(gic::config{}).error(), reloco::error::unsupported_operation);
}

TEST_F(Gicv3Test, FailsWithoutARedistributorForThisCpu) {
  icc.mpidr = 0x300;
  EXPECT_EQ(drv.try_init(gic::config{}).error(), reloco::error::not_found);
}

} // namespace
