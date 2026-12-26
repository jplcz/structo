// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file gicv3_its.hpp
 * @brief `structo::arch::arm::gicv3_its<Gic>`: a driver for the GICv3 Interrupt Translation Service, which turns a
 * device's message (its DeviceID, from the bus, and the EventID it writes to `GITS_TRANSLATER`) into an LPI on a
 * CPU. It works with a `gicv3` whose LPIs are set up (`gicv3::try_init_lpis`).
 *
 * The ITS reads its tables and command queue from memory the caller gives it (`gic::dma_buffer`): the command queue,
 * the device table, the collection table (unless the ITS holds enough collections itself, `GITS_TYPER.HCC`), and one
 * interrupt translation table (ITT) per mapped device. Tables are flat (one level); the device table's size bounds
 * the DeviceIDs that can be mapped. Sizes: `probe()` reports the entry sizes, `itt_bytes(events)` an ITT's.
 *
 * Each CPU that ran `gicv3::try_init`/`try_init_cpu` gets a collection, numbered with its logical CPU number, mapped
 * to its redistributor. An event is mapped to an LPI and a CPU with `map_event`; `move_event` retargets it.
 *
 * @code
 * namespace arm = structo::arch::arm;
 * // QEMU virt: the ITS at 0x0808'0000 (offset 0x8'0000 in the GIC window), MMU off: bus address = CPU address.
 * static arm::gicv3_its<decltype(gic)> its(regs, 0x8'0000, gic, 0x0800'0000);
 * auto info = its.probe();
 * (void)its.try_init({commands, device_table, collection_table});
 * (void)its.map_device(device_id, 32, itt);             // events 0..31 of this device
 * (void)its.map_event(device_id, 3, arm::gic::lpi_base + 5, 0);   // event 3 -> LPI 8197 on CPU 0
 * // The device writes 3 to its.doorbell(); or, by software:
 * (void)its.trigger(device_id, 3);
 * @endcode
 *
 * The driver installs itself as the `gicv3`'s LPI invalidator: changing an LPI's enable or priority through the
 * `gicv3` then issues `INVALL` for every collection.
 *
 * Commands are issued one at a time and waited for (`GITS_CREADR` catching up with `GITS_CWRITER`); a command the ITS
 * rejects stalls the queue (`GITS_CREADR.Stalled`) and fails with `error::io_error`. Not covered: two-level (indirect)
 * tables, GICv4 virtual commands (`VMAPP`, `VMAPTI`, ...), and the ITS's own power management.
 */

#include "gic_common.hpp"
#include "gicv3.hpp"

#include "../../io_space_ref.hpp"

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::arch::arm {

/** @brief What `gicv3_its::probe` found. */
struct gicv3_its_info {
  std::uint32_t device_bits = 0;           ///< DeviceID bits.
  std::uint32_t event_bits = 0;            ///< EventID bits.
  std::uint32_t itt_entry_size = 0;        ///< Bytes per ITT entry.
  std::uint32_t collection_bits = 16;      ///< Collection ID bits.
  std::uint32_t held_collections = 0;      ///< Collections the ITS keeps without a table (`HCC`).
  std::uint32_t device_entry_size = 0;     ///< Bytes per device table entry (0: no device table register).
  std::uint32_t collection_entry_size = 0; ///< Bytes per collection table entry (0: no such register).
  bool physical_targets = false;           ///< `PTA`: collections target redistributor addresses.
};

/** @brief The memory `gicv3_its::try_init` hands the ITS (4 KiB aligned and sized; 64 KiB if the ITS insists on
 * 64 KiB pages). `collections` may be empty when `held_collections` covers every CPU. */
struct RELOCO_POINTER gicv3_its_memory {
  gic::dma_buffer commands{};    ///< 4 KiB .. 1 MiB.
  gic::dma_buffer devices{};     ///< `device_entry_size` bytes per DeviceID, from 0.
  gic::dma_buffer collections{}; ///< `collection_entry_size` bytes per collection.
  /// CPU memory, not the ITS's: one word per logical CPU of the `gicv3` (`cpu_count()`), where the driver keeps the
  /// redistributor each CPU's collection maps to.
  reloco::span<std::uint64_t> targets{};
};

/** @brief The ITS registers a power-down erases, saved by `gicv3_its::save` (its tables stay in memory). */
struct gicv3_its_context {
  std::uint32_t ctlr = 0;
  std::uint64_t cbaser = 0;
  reloco::array<std::uint64_t, gic::gits::baser_count> baser{};
};

/**
 * @brief GICv3 ITS driver. @tparam Gic the `gicv3` it delivers LPIs through. @tparam Sync barrier policy.
 * Pinned (neither copyable nor movable): `try_init` links it into the `gicv3` as its LPI invalidator, and it unlinks
 * itself when it goes. Every operation after `try_init` is shared (Rust's `&self`): the GIC calls `invalidate_all`
 * through its link, so the driver keeps what it needs from the GIC (the collections' targets) and never reads it.
 */
template <typename Gic, typename Sync = gic::native_sync>
class RELOCO_POINTER gicv3_its final : public gic::lpi_invalidator {
public:
  static constexpr std::uint32_t poll_limit = 1'000'000;
  static constexpr std::uint64_t itt_alignment = 256;

  /** @param regs The register space. @param gits_base Offset of the ITS's control frame in it. @param regs_bus_base
   * The bus address of offset 0 of @p regs: what `doorbell()` and, when `GITS_TYPER.PTA` is set, collection targets
   * are computed from. */
  gicv3_its(io_space_ref<device_io_space> regs RELOCO_LIFETIMEBOUND, std::uint64_t gits_base,
            std::uint64_t regs_bus_base = 0) noexcept
      : regs_(regs, gits_base), gits_base_(gits_base), bus_base_(regs_bus_base) {}
  ~gicv3_its() { unlink(); }

  gicv3_its(const gicv3_its &) = delete;
  gicv3_its &operator=(const gicv3_its &) = delete;
  gicv3_its(gicv3_its &&) = delete;
  gicv3_its &operator=(gicv3_its &&) = delete;

  /** @brief Bytes of the ITT for a device with @p events EventIDs (`itt_entry_size` from `probe`). */
  [[nodiscard]] static constexpr std::uint64_t itt_bytes(std::uint32_t events, std::uint32_t itt_entry_size) noexcept {
    return (std::uint64_t{1} << event_bits_for(events)) * itt_entry_size;
  }

  /** @brief Reads what the ITS implements. Fails with `error::not_found` if there is no GICv3/v4 ITS, or one without
   * physical LPIs. */
  [[nodiscard]] reloco::result<gicv3_its_info> probe() const noexcept {
    namespace s = gic::gits;
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t pidr2, regs_.read32(s::pidr2));
    const std::uint32_t rev = gic::gicd::arch_rev(pidr2);
    if (rev != 3 && rev != 4)
      return reloco::unexpected(reloco::error::not_found);
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t typer, regs_.read64(s::typer));
    if ((typer & s::typer_physical) == 0)
      return reloco::unexpected(reloco::error::not_found);
    gicv3_its_info info;
    info.itt_entry_size = static_cast<std::uint32_t>((typer >> s::typer_itt_entry_size_shift) & 0xF) + 1;
    info.event_bits = static_cast<std::uint32_t>((typer >> s::typer_id_bits_shift) & 0x1F) + 1;
    info.device_bits = static_cast<std::uint32_t>((typer >> s::typer_dev_bits_shift) & 0x1F) + 1;
    info.physical_targets = (typer & s::typer_pta) != 0;
    info.held_collections = static_cast<std::uint32_t>((typer >> s::typer_hcc_shift) & 0xFF);
    if ((typer & s::typer_cil) != 0)
      info.collection_bits = static_cast<std::uint32_t>((typer >> s::typer_cid_bits_shift) & 0xF) + 1;
    for (std::uint32_t n = 0; n < s::baser_count; ++n) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint64_t b, regs_.read64(s::baser + n * 8));
      const std::uint32_t size = static_cast<std::uint32_t>((b >> s::baser_entry_size_shift) & 0x1F) + 1;
      switch ((b >> s::baser_type_shift) & 7) {
      case s::baser_type_devices:
        info.device_entry_size = size;
        break;
      case s::baser_type_collections:
        info.collection_entry_size = size;
        break;
      default:
        break;
      }
    }
    return info;
  }

  /**
   * @brief Points the ITS at its tables and command queue, enables it, links itself into @p gic as its LPI invalidator
   * and maps one collection per initialized CPU. @p gic must have LPIs, and `memory.targets` a word per CPU of it
   * (`error::invalid_argument` otherwise).
   * Fails with `error::invalid_argument` for memory too small or misaligned, `error::timed_out` if the ITS never
   * goes quiescent, `error::io_error` if it rejects a command.
   */
  [[nodiscard]] reloco::result<void> try_init(const Gic &gic,
                                              gicv3_its_memory memory RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    namespace s = gic::gits;
    if (!gic.lpis_enabled() || memory.targets.size() < gic.cpu_count())
      return reloco::unexpected(reloco::error::invalid_argument);
    RELOCO_ASSIGN_OR_RETURN(const gicv3_its_info info, probe());
    info_ = info;

    // Disable and wait for quiescence before reprogramming.
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t ctlr, regs_.read32(s::ctlr));
    RELOCO_RETURN_IF_ERROR(regs_.write32(s::ctlr, ctlr & ~s::ctlr_enabled));
    RELOCO_RETURN_IF_ERROR(wait([&]() -> reloco::result<bool> {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t c, regs_.read32(s::ctlr));
      return (c & s::ctlr_quiescent) != 0;
    }));

    RELOCO_RETURN_IF_ERROR(init_queue(memory.commands));
    devices_ = 0;
    collections_ = info.held_collections;
    for (std::uint32_t n = 0; n < s::baser_count; ++n) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint64_t b, regs_.read64(s::baser + n * 8));
      const std::uint32_t type = static_cast<std::uint32_t>((b >> s::baser_type_shift) & 7);
      const std::uint32_t entry = static_cast<std::uint32_t>((b >> s::baser_entry_size_shift) & 0x1F) + 1;
      if (type == s::baser_type_devices) {
        RELOCO_ASSIGN_OR_RETURN(const std::uint64_t entries, init_table(n, b, memory.devices, entry));
        devices_ = entries;
      } else if (type == s::baser_type_collections && memory.collections.size() != 0) {
        RELOCO_ASSIGN_OR_RETURN(const std::uint64_t entries, init_table(n, b, memory.collections, entry));
        collections_ = entries > collections_ ? entries : collections_;
      }
    }
    if (devices_ == 0)
      return reloco::unexpected(reloco::error::invalid_argument);
    const std::uint64_t max_devices = std::uint64_t{1} << info.device_bits;
    devices_ = devices_ < max_devices ? devices_ : max_devices;

    RELOCO_RETURN_IF_ERROR(regs_.write32(s::ctlr, (ctlr & ~s::ctlr_enabled) | s::ctlr_enabled));
    enabled_ = true;
    for (std::uint64_t &t : memory.targets)
      t = no_target;
    targets_ = reloco::cells_of(memory.targets);
    gic.link_lpi_invalidator(*this);
    for (std::size_t cpu = 0; cpu < gic.cpu_count(); ++cpu)
      if (gic.cpu(cpu).has_value())
        RELOCO_RETURN_IF_ERROR(map_collection(gic, cpu));
    return {};
  }

  /** @brief Maps logical CPU @p cpu's collection (number @p cpu) to its redistributor in @p gic (the one `try_init`
   * was given): call for a CPU that ran `gicv3::try_init_cpu` after `try_init`. */
  [[nodiscard]] reloco::result<void> map_collection(const Gic &gic, std::size_t cpu) const noexcept {
    if (!enabled_)
      return reloco::unexpected(reloco::error::invalid_argument);
    RELOCO_ASSIGN_OR_RETURN(const gicv3_cpu c, gic.cpu(cpu));
    if (cpu >= collections_ || cpu >= targets_.size())
      return reloco::unexpected(reloco::error::out_of_range);
    const std::uint64_t target = info_.physical_targets ? (bus_base_ + c.rd) & 0x000F'FFFF'FFFF'0000ull
                                                        : std::uint64_t{c.processor_number} << 16;
    targets_[cpu].set(target);
    return map_target(cpu, target);
  }

  /** @brief Maps device @p device_id with EventIDs 0 .. @p events - 1, translated through @p itt
   * (`itt_bytes(events, itt_entry_size)` bytes, 256-byte aligned, zeroed here). */
  [[nodiscard]] reloco::result<void> map_device(std::uint32_t device_id, std::uint32_t events,
                                                gic::dma_buffer itt) const noexcept {
    RELOCO_RETURN_IF_ERROR(check_device(device_id));
    const std::uint32_t bits = event_bits_for(events);
    if (bits > info_.event_bits || itt.size() < itt_bytes(events, info_.itt_entry_size) ||
        !itt.aligned_to(itt_alignment))
      return reloco::unexpected(reloco::error::invalid_argument);
    for (std::uint8_t &b : itt.cpu)
      b = 0;
    if (noncoherent_)
      Sync::clean(itt.cpu.data(), itt.cpu.size());
    const std::uint64_t itt_field = itt.bus.value & 0x000F'FFFF'FFFF'FF00ull;
    return issue(command(gic::gits::cmd::mapd, device_id, bits - 1, itt_field | valid_bit));
  }
  /** @brief Unmaps device @p device_id (its events stop being translated; their LPIs are not touched). */
  [[nodiscard]] reloco::result<void> unmap_device(std::uint32_t device_id) const noexcept {
    RELOCO_RETURN_IF_ERROR(check_device(device_id));
    return issue(command(gic::gits::cmd::mapd, device_id, 0, 0));
  }

  /** @brief Maps event @p event_id of device @p device_id to LPI @p intid (8192 and up) on logical CPU @p cpu. */
  [[nodiscard]] reloco::result<void> map_event(std::uint32_t device_id, std::uint32_t event_id, std::uint32_t intid,
                                               std::size_t cpu) const noexcept {
    RELOCO_RETURN_IF_ERROR(check_device(device_id));
    if (!gic::is_lpi(intid))
      return reloco::unexpected(reloco::error::invalid_argument);
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t target, target_of(cpu));
    RELOCO_RETURN_IF_ERROR(
        issue(command(gic::gits::cmd::mapti, device_id, event_id | (std::uint64_t{intid} << 32), std::uint64_t{cpu})));
    return issue(command(gic::gits::cmd::sync, 0, 0, target));
  }
  /** @brief Retargets event @p event_id of device @p device_id to logical CPU @p cpu. */
  [[nodiscard]] reloco::result<void> move_event(std::uint32_t device_id, std::uint32_t event_id,
                                                std::size_t cpu) const noexcept {
    RELOCO_RETURN_IF_ERROR(check_device(device_id));
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t target, target_of(cpu));
    RELOCO_RETURN_IF_ERROR(issue(command(gic::gits::cmd::movi, device_id, event_id, std::uint64_t{cpu})));
    return issue(command(gic::gits::cmd::sync, 0, 0, target));
  }
  /** @brief Unmaps event @p event_id of device @p device_id, dropping a pending LPI it raised. */
  [[nodiscard]] reloco::result<void> unmap_event(std::uint32_t device_id, std::uint32_t event_id) const noexcept {
    RELOCO_RETURN_IF_ERROR(check_device(device_id));
    RELOCO_RETURN_IF_ERROR(issue(command(gic::gits::cmd::discard, device_id, event_id, 0)));
    return sync_all();
  }
  /** @brief Raises event @p event_id of device @p device_id by software, as if the device had written it. */
  [[nodiscard]] reloco::result<void> trigger(std::uint32_t device_id, std::uint32_t event_id) const noexcept {
    RELOCO_RETURN_IF_ERROR(check_device(device_id));
    RELOCO_RETURN_IF_ERROR(issue(command(gic::gits::cmd::int_, device_id, event_id, 0)));
    return sync_all();
  }
  /** @brief Clears the pending state of the LPI event @p event_id of device @p device_id maps to. */
  [[nodiscard]] reloco::result<void> clear(std::uint32_t device_id, std::uint32_t event_id) const noexcept {
    RELOCO_RETURN_IF_ERROR(check_device(device_id));
    RELOCO_RETURN_IF_ERROR(issue(command(gic::gits::cmd::clear, device_id, event_id, 0)));
    return sync_all();
  }
  /** @brief Has the GIC reread the configuration of the LPI event @p event_id of device @p device_id maps to. */
  [[nodiscard]] reloco::result<void> invalidate(std::uint32_t device_id, std::uint32_t event_id) const noexcept {
    RELOCO_RETURN_IF_ERROR(check_device(device_id));
    RELOCO_RETURN_IF_ERROR(issue(command(gic::gits::cmd::inv, device_id, event_id, 0)));
    return sync_all();
  }
  /** @brief Has the GIC reread every LPI's configuration, for every mapped collection. */
  [[nodiscard]] reloco::result<void> invalidate_all() const noexcept {
    for (std::size_t cpu = 0; cpu < targets_.size(); ++cpu)
      if (targets_[cpu].get() != no_target)
        RELOCO_RETURN_IF_ERROR(issue(command(gic::gits::cmd::invall, 0, 0, std::uint64_t{cpu})));
    return sync_all();
  }
  /** @brief The GIC's link: `invalidate_all`. */
  [[nodiscard]] reloco::result<void> invalidate_lpis() const noexcept override { return invalidate_all(); }

  /** @brief Suspend: saves the ITS's registers into @p ctx (with no command outstanding: every command the driver
   * issues is waited for). The tables, the queue and the ITTs must be kept in memory. */
  [[nodiscard]] reloco::result<void> save(gicv3_its_context &ctx) const noexcept {
    if (!enabled_)
      return reloco::unexpected(reloco::error::invalid_argument);
    RELOCO_ASSIGN_OR_RETURN(ctx.ctlr, regs_.read32(gic::gits::ctlr));
    RELOCO_ASSIGN_OR_RETURN(ctx.cbaser, regs_.read64(gic::gits::cbaser));
    for (std::uint32_t n = 0; n < gic::gits::baser_count; ++n) {
      RELOCO_ASSIGN_OR_RETURN(ctx.baser[n], regs_.read64(gic::gits::baser + n * 8));
    }
    return {};
  }
  /** @brief Resume (after the `gicv3`'s `restore_cpu` on every CPU with collections): points the ITS at the same
   * tables and queue, restarts the queue, enables it as it was, and maps the collections again (collections held
   * in the ITS itself are lost with power). */
  [[nodiscard]] reloco::result<void> restore(const gicv3_its_context &ctx) const noexcept {
    namespace s = gic::gits;
    if (!enabled_)
      return reloco::unexpected(reloco::error::invalid_argument);
    RELOCO_RETURN_IF_ERROR(regs_.write32(s::ctlr, 0));
    RELOCO_RETURN_IF_ERROR(wait([&]() -> reloco::result<bool> {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t c, regs_.read32(s::ctlr));
      return (c & s::ctlr_quiescent) != 0;
    }));
    for (std::uint32_t n = 0; n < s::baser_count; ++n)
      RELOCO_RETURN_IF_ERROR(regs_.write64(s::baser + n * 8, ctx.baser[n]));
    RELOCO_RETURN_IF_ERROR(regs_.write64(s::cbaser, ctx.cbaser)); // Resets GITS_CREADR to 0.
    write_offset_.set(0);
    RELOCO_RETURN_IF_ERROR(regs_.write64(s::cwriter, 0));
    RELOCO_RETURN_IF_ERROR(regs_.write32(s::ctlr, ctx.ctlr & ~s::ctlr_quiescent));
    for (std::size_t cpu = 0; cpu < targets_.size(); ++cpu)
      if (const std::uint64_t target = targets_[cpu].get(); target != no_target)
        RELOCO_RETURN_IF_ERROR(map_target(cpu, target));
    return {};
  }

  /** @brief The bus address devices write their EventID to (`GITS_TRANSLATER`): a PCI MSI's address. */
  [[nodiscard]] std::uint64_t doorbell() const noexcept { return bus_base_ + gits_base_ + gic::gits::translater; }
  [[nodiscard]] const gicv3_its_info &info() const & noexcept RELOCO_LIFETIMEBOUND { return info_; }
  const gicv3_its_info &info() const && = delete;
  /** @brief DeviceIDs `map_device` accepts: 0 .. device_capacity() - 1 (after `try_init`). */
  [[nodiscard]] std::uint64_t device_capacity() const noexcept { return devices_; }

private:
  static constexpr std::uint64_t valid_bit = std::uint64_t{1} << 63;
  /// A CPU without a mapped collection (no `RDbase` field has bit 63).
  static constexpr std::uint64_t no_target = ~std::uint64_t{0};
  using command_words = reloco::array<std::uint64_t, 4>;

  [[nodiscard]] static constexpr std::uint32_t event_bits_for(std::uint32_t events) noexcept {
    std::uint32_t bits = 1;
    while (bits < 32 && (std::uint64_t{1} << bits) < events)
      ++bits;
    return bits;
  }
  [[nodiscard]] static constexpr command_words command(std::uint8_t op, std::uint32_t device_id, std::uint64_t dw1,
                                                       std::uint64_t dw2) noexcept {
    return command_words{{std::uint64_t{op} | (std::uint64_t{device_id} << 32), dw1, dw2, 0}};
  }

  [[nodiscard]] reloco::result<void> check_device(std::uint32_t device_id) const noexcept {
    if (!enabled_)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (device_id >= devices_)
      return reloco::unexpected(reloco::error::out_of_range);
    return {};
  }

  /** The `RDbase` field of commands targeting logical CPU @p cpu: its redistributor's address (`PTA`) or number,
   * as `map_collection` found it (`error::not_found` for a CPU without a collection). */
  [[nodiscard]] reloco::result<std::uint64_t> target_of(std::size_t cpu) const noexcept {
    const std::uint64_t target = cpu < targets_.size() ? targets_[cpu].get() : no_target;
    if (target == no_target)
      return reloco::unexpected(reloco::error::not_found);
    return target;
  }
  /** Maps collection @p cpu to @p target. */
  [[nodiscard]] reloco::result<void> map_target(std::size_t cpu, std::uint64_t target) const noexcept {
    RELOCO_RETURN_IF_ERROR(issue(command(gic::gits::cmd::mapc, 0, 0, cpu | target | valid_bit)));
    return issue(command(gic::gits::cmd::sync, 0, 0, target));
  }

  [[nodiscard]] reloco::result<void> sync_all() const noexcept {
    for (std::size_t cpu = 0; cpu < targets_.size(); ++cpu)
      if (const std::uint64_t target = targets_[cpu].get(); target != no_target)
        RELOCO_RETURN_IF_ERROR(issue(command(gic::gits::cmd::sync, 0, 0, target)));
    return {};
  }

  template <typename F> [[nodiscard]] reloco::result<void> wait(F &&done) const noexcept {
    for (std::uint32_t i = 0; i < poll_limit; ++i) {
      RELOCO_ASSIGN_OR_RETURN(const bool d, done());
      if (d)
        return {};
    }
    return reloco::unexpected(reloco::error::timed_out);
  }

  [[nodiscard]] reloco::result<void> init_queue(gic::dma_buffer q RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    namespace s = gic::gits;
    namespace r = gic::gicr;
    const std::uint64_t pages = std::uint64_t{q.size()} >> 12;
    if (pages == 0 || pages > 256 || !q.aligned_to(0x1000))
      return reloco::unexpected(reloco::error::invalid_argument);
    const reloco::span<std::uint8_t> queue = q.cpu.first(static_cast<std::size_t>(pages * 0x1000));
    for (std::uint8_t &b : queue)
      b = 0;
    queue_ = reloco::cells_of(queue);
    const std::uint64_t value = s::cbaser_valid | (r::cache_write_back << s::cbaser_inner_cache_shift) |
                                (q.bus.value & r::baser_address_mask) |
                                (r::inner_shareable << r::baser_shareability_shift) | (pages - 1);
    RELOCO_RETURN_IF_ERROR(regs_.write64(s::cbaser, value));
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t back, regs_.read64(s::cbaser));
    if ((back & r::baser_shareability_mask) == 0) {
      noncoherent_ = true;
      const std::uint64_t nc = (value & ~(std::uint64_t{7} << s::cbaser_inner_cache_shift)) |
                               (r::cache_non_cacheable << s::cbaser_inner_cache_shift);
      RELOCO_RETURN_IF_ERROR(regs_.write64(s::cbaser, nc & ~r::baser_shareability_mask));
    }
    if (noncoherent_)
      Sync::clean(queue_.data(), queue_.size());
    write_offset_.set(0);
    return regs_.write64(s::cwriter, 0);
  }

  /** Programs `GITS_BASER<n>` (current value @p b) with @p mem as a flat table of @p entry-byte entries; returns
   * how many entries it holds. */
  [[nodiscard]] reloco::result<std::uint64_t> init_table(std::uint32_t n, std::uint64_t b, gic::dma_buffer mem,
                                                         std::uint32_t entry) noexcept {
    namespace s = gic::gits;
    namespace r = gic::gicr;
    const std::uint32_t reg = s::baser + n * 8;
    // Ask for 4 KiB pages; an ITS with a fixed page size keeps its own.
    const std::uint64_t keep =
        b & ((std::uint64_t{7} << s::baser_type_shift) | (std::uint64_t{0x1F} << s::baser_entry_size_shift));
    RELOCO_RETURN_IF_ERROR(regs_.write64(reg, keep));
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t probe_back, regs_.read64(reg));
    const std::uint64_t page_field = (probe_back >> s::baser_page_size_shift) & 3;
    // No 64-bit division anywhere here: AArch32 has no instruction for it.
    const std::uint32_t page_shift = page_field == 0 ? 12 : page_field == 1 ? 14 : 16;
    const std::uint64_t page = std::uint64_t{1} << page_shift;
    std::uint64_t pages = std::uint64_t{mem.size()} >> page_shift;
    if (pages > 256)
      pages = 256;
    if (pages == 0 || !mem.aligned_to(page) || (mem.bus.value >> 48) != 0)
      return reloco::unexpected(reloco::error::invalid_argument);
    const std::size_t bytes = static_cast<std::size_t>(pages * page);
    for (std::uint8_t &x : mem.cpu.first(bytes))
      x = 0;
    const std::uint64_t value = s::baser_valid | keep | (r::cache_write_back << s::baser_inner_cache_shift) |
                                (mem.bus.value & s::baser_address_mask) | (page_field << s::baser_page_size_shift) |
                                (r::inner_shareable << r::baser_shareability_shift) | (pages - 1);
    RELOCO_RETURN_IF_ERROR(regs_.write64(reg, value));
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t back, regs_.read64(reg));
    if ((back & r::baser_shareability_mask) == 0) {
      noncoherent_ = true;
      const std::uint64_t nc = (value & ~(std::uint64_t{7} << s::baser_inner_cache_shift)) |
                               (r::cache_non_cacheable << s::baser_inner_cache_shift);
      RELOCO_RETURN_IF_ERROR(regs_.write64(reg, nc & ~r::baser_shareability_mask));
    }
    if (noncoherent_)
      Sync::clean(mem.cpu.data(), bytes);
    return static_cast<std::uint32_t>(bytes) / entry; // At most 256 64 KiB pages: fits in 32 bits.
  }

  /** Writes one command at `GITS_CWRITER`, advances it and waits for the ITS to have read it. */
  [[nodiscard]] reloco::result<void> issue(const command_words &cmd) const noexcept {
    namespace s = gic::gits;
    const std::uint64_t size = queue_.size();
    const std::uint64_t at = write_offset_.get();
    const std::uint64_t next = at + s::command_size == size ? 0 : at + s::command_size;
    // A full queue: wait until the ITS has read past the slot about to be written.
    RELOCO_RETURN_IF_ERROR(wait([&]() -> reloco::result<bool> {
      RELOCO_ASSIGN_OR_RETURN(const std::uint64_t rd, read_creadr());
      return rd != next;
    }));
    for (std::size_t w = 0; w < cmd.size(); ++w)
      for (std::size_t byte = 0; byte < 8; ++byte)
        queue_[static_cast<std::size_t>(at) + w * 8 + byte].set(static_cast<std::uint8_t>(cmd[w] >> (byte * 8)));
    if (noncoherent_)
      Sync::clean(&queue_[static_cast<std::size_t>(at)], s::command_size);
    Sync::publish();
    write_offset_.set(next);
    RELOCO_RETURN_IF_ERROR(regs_.write64(s::cwriter, next));
    return wait([&]() -> reloco::result<bool> {
      RELOCO_ASSIGN_OR_RETURN(const std::uint64_t raw, regs_.read64(s::creadr));
      if ((raw & s::creadr_stalled) != 0)
        return reloco::unexpected(reloco::error::io_error);
      return (raw & s::queue_offset_mask) == next;
    });
  }
  [[nodiscard]] reloco::result<std::uint64_t> read_creadr() const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t raw, regs_.read64(gic::gits::creadr));
    if ((raw & gic::gits::creadr_stalled) != 0)
      return reloco::unexpected(reloco::error::io_error);
    return raw & gic::gits::queue_offset_mask;
  }

  gic::detail::intid_regs regs_;
  std::uint64_t gits_base_;
  std::uint64_t bus_base_;
  gicv3_its_info info_{};
  bool enabled_ = false;
  bool noncoherent_ = false;
  std::uint64_t devices_ = 0;
  std::uint64_t collections_ = 0;
  // Written through shared access once the GIC holds the driver: the command queue, its write offset, and the
  // collections' targets (`no_target` for a CPU without one).
  reloco::span<const reloco::cell<std::uint8_t>> queue_{};
  reloco::cell<std::uint64_t> write_offset_{0};
  reloco::span<const reloco::cell<std::uint64_t>> targets_{};
};

} // namespace structo::arch::arm
