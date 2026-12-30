// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file vtd.hpp
 * @brief `structo::iommu::vtd<Env>`: Intel's VT-d, DMA and interrupt remapping, for i386 and x86-64.
 *
 * A machine has one or more of these units; ACPI's `DMAR` table (`acpi/iommu.hpp`) lists them, the devices of each and
 * memory that firmware's devices keep using (`RMRR`: map it, at the same address, into their domains). Devices are
 * known by their PCI Requester ID. See `iommu.hpp` for how to use it and for `Env`.
 *
 * @code
 * structo::iommu::vtd<my_env> unit(regs, dma, env);
 * RELOCO_RETURN_IF_ERROR(unit.start());
 * @endcode
 *
 * ### Interrupts
 * An MSI is a write to `0xFEEx'xxxx`, and VT-d never translates those: without interrupt remapping, a device can raise
 * any vector on any CPU by a DMA write. So before a device is given to a guest, or if it is not trusted, turn
 * `vtd_options::remap_interrupts` on. Then only interrupts allowed by `remap_interrupts()` arrive, and only from the
 * device they were made for. That includes those of the I/O APICs: see `io_apic_entry()`.
 *
 * Not supported: scalable mode and PASIDs, ATS and PRI, posted interrupts, and the first generation of VT-d, which has
 * no invalidation queue. AMD's IOMMU is another device.
 */

#include "iommu.hpp"

#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <structo/dma_region.hpp>
#include <structo/io_space_ref.hpp>
#include <structo/pci/function.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::iommu {

struct vtd_options {
  std::uint32_t timeout_ms = 1000;
  /// Width of physical addresses: ACPI's `DMAR` table has it.
  std::uint8_t host_address_bits = 39;
  /// Refuse all interrupts of devices and I/O APICs that `remap_interrupts()` did not allow.
  bool remap_interrupts = false;
  /// CPUs are addressed by 32-bit x2APIC IDs rather than 8-bit ones.
  bool x2apic = false;
};

/** @brief Registers of VT-d. */
namespace vtd_reg {
inline constexpr std::uint64_t cap = 0x08, ecap = 0x10, gcmd = 0x18, gsts = 0x1C, rtaddr = 0x20, fsts = 0x34,
                               fectl = 0x38, fedata = 0x3C, feaddr = 0x40, feuaddr = 0x44, pmen = 0x64, iqh = 0x80,
                               iqt = 0x88, iqa = 0x90, irta = 0xB8;
} // namespace vtd_reg

/** @brief A device's interrupts, as remapped by `vtd::remap_interrupts()`. */
struct remapped_interrupts {
  pci::msi_message message{}; ///< What to program into the device. Vector n of MSI-X adds n to the data.
  std::uint16_t first = 0;    ///< Of the table entries.
  std::uint16_t count = 0;
};

template <typename Env, typename Space = device_io_space> class RELOCO_POINTER vtd {
public:
  static constexpr std::size_t command_entries = 256;
  static constexpr std::size_t interrupt_entries = 256;

  /** @brief DMA memory needed, whatever its alignment, for devices on @p buses PCI buses. */
  [[nodiscard]] static constexpr std::size_t dma_bytes(std::size_t buses) noexcept {
    return (buses + 5) * detail::page_size;
  }

  /** @param regs The unit's registers (usually 4 KiB). @param dma At least `dma_bytes()`, for as long as it runs. */
  vtd(io_space_ref<Space> regs RELOCO_LIFETIMEBOUND, dma_region dma RELOCO_LIFETIMEBOUND,
      const Env &env RELOCO_LIFETIMEBOUND, const vtd_options &opts = {}) noexcept
      : regs_(regs, env), dma_(dma), opts_(opts) {}

  vtd(const vtd &) = delete;
  vtd &operator=(const vtd &) = delete;

  /**
   * @brief Resets the unit and turns translation on with no device attached, so that all DMA is refused. Also restarts
   * one that failed. While it runs, DMA is not translated: VT-d has no way to refuse it. `error::unsupported_operation`
   * if the unit lacks what the options or this driver need.
   */
  [[nodiscard]] reloco::result<void> start() noexcept {
    running_ = false;
    RELOCO_ASSIGN_OR_RETURN(cap_, regs_.get64(vtd_reg::cap));
    RELOCO_ASSIGN_OR_RETURN(ecap_, regs_.get64(vtd_reg::ecap));
    constexpr std::uint64_t queued = 1u << 1, remapping = 1u << 3, x2apic = 1u << 4;
    const std::uint64_t needed =
        queued | (opts_.remap_interrupts ? remapping | (opts_.x2apic ? x2apic : 0) : std::uint64_t{0});
    if ((ecap_ & needed) != needed || (cap_ & (levels3 | levels4)) == 0)
      return reloco::unexpected(reloco::error::unsupported_operation);
    if (opts_.host_address_bits < 32 || opts_.host_address_bits > 52)
      return reloco::unexpected(reloco::error::invalid_argument);

    // Whatever firmware left on, in the reverse order of turning it on.
    RELOCO_RETURN_IF_ERROR(turn(translation, false));
    RELOCO_RETURN_IF_ERROR(turn(interrupt_remapping, false));
    RELOCO_RETURN_IF_ERROR(turn(queued_invalidation, false));

    dma_region left = dma_;
    RELOCO_ASSIGN_OR_RETURN(roots_, left.take_front(detail::page_size, detail::page_size));
    RELOCO_ASSIGN_OR_RETURN(commands_, left.take_front(detail::page_size, detail::page_size));
    RELOCO_ASSIGN_OR_RETURN(interrupts_, left.take_front(detail::page_size, detail::page_size));
    RELOCO_ASSIGN_OR_RETURN(done_, left.take_front(64, 64));
    unused_ = left;
    produced_ = 0;
    regs_.env().barrier();

    RELOCO_RETURN_IF_ERROR(regs_.put64(vtd_reg::iqt, 0));
    RELOCO_RETURN_IF_ERROR(regs_.put64(vtd_reg::iqa, commands_.bus()));
    RELOCO_RETURN_IF_ERROR(regs_.put(vtd_reg::fsts, 0x73)); // Errors from before are not ours.
    RELOCO_RETURN_IF_ERROR(turn(queued_invalidation, true));
    RELOCO_RETURN_IF_ERROR(write_back());
    RELOCO_RETURN_IF_ERROR(regs_.put64(vtd_reg::rtaddr, roots_.bus()));
    RELOCO_RETURN_IF_ERROR(turn(set_root, true));
    RELOCO_RETURN_IF_ERROR(command(1 | (1u << 4), 0)); // all contexts
    RELOCO_RETURN_IF_ERROR(command(2 | (1u << 4) | drain(), 0));
    if (opts_.remap_interrupts) {
      constexpr std::uint64_t entries = 7; // 2^(7 + 1)
      static_assert(interrupt_entries == 256);
      RELOCO_RETURN_IF_ERROR(regs_.put64(vtd_reg::irta, interrupts_.bus() | (opts_.x2apic ? 1u << 11 : 0) | entries));
      RELOCO_RETURN_IF_ERROR(turn(set_interrupt_table, true));
      RELOCO_RETURN_IF_ERROR(command(4, 0)); // all interrupt entries
    }
    RELOCO_RETURN_IF_ERROR(sync());
    if (opts_.remap_interrupts) {
      RELOCO_RETURN_IF_ERROR(turn(old_interrupts, false));
      RELOCO_RETURN_IF_ERROR(turn(interrupt_remapping, true));
    }
    RELOCO_RETURN_IF_ERROR(turn(translation, true));
    if ((cap_ & (3u << 5)) != 0) { // Firmware may have blocked DMA to memory of its own choice.
      RELOCO_RETURN_IF_ERROR(regs_.put(vtd_reg::pmen, 0));
      RELOCO_RETURN_IF_ERROR(regs_.wait(vtd_reg::pmen, 1, 0, opts_.timeout_ms));
    }
    running_ = true;
    return {};
  }

  /**
   * @brief Turns the unit off: devices reach all memory again and raise any interrupt. Its DMA memory is free
   * afterwards.
   */
  [[nodiscard]] reloco::result<void> stop() noexcept {
    running_ = false;
    RELOCO_RETURN_IF_ERROR(turn(translation, false));
    RELOCO_RETURN_IF_ERROR(turn(interrupt_remapping, false));
    return turn(queued_invalidation, false);
  }

  /** @brief Whether the unit snoops the CPU's caches when it reads tables. Valid after `start()`. */
  [[nodiscard]] bool coherent() const noexcept { return (ecap_ & 1) != 0; }

  /** @brief The page tables to make for a domain of @p kind, or `error::unsupported_operation`. After `start()`. */
  [[nodiscard]] reloco::result<table_shape> shape(table_kind kind) const noexcept {
    if (kind != table_kind::vtd_second_stage || (cap_ & (levels3 | levels4)) == 0)
      return reloco::unexpected(reloco::error::unsupported_operation);
    const std::uint8_t levels = (cap_ & levels4) != 0 ? 4 : 3;
    const unsigned widest = static_cast<unsigned>((cap_ >> 16) & 63) + 1; // MGAW
    const unsigned walked = 12 + 9u * levels;
    const std::uint8_t largest = (cap_ & (std::uint64_t{1} << 34)) == 0   ? 0
                                 : (cap_ & (std::uint64_t{1} << 35)) == 0 ? 1
                                                                          : 2;
    return table_shape{levels, static_cast<std::uint8_t>(widest < walked ? widest : walked), opts_.host_address_bits,
                       largest};
  }

  /** @brief Makes @p device use @p d, whose tables must stay until it is detached; replaces what it had before. */
  [[nodiscard]] reloco::result<void> attach(std::uint32_t device, const domain &d) noexcept {
    RELOCO_RETURN_IF_ERROR(usable());
    if (d.kind != table_kind::vtd_second_stage || (d.levels != 3 && d.levels != 4) ||
        (cap_ & (d.levels == 3 ? levels3 : levels4)) == 0)
      return reloco::unexpected(reloco::error::unsupported_operation);
    if (d.id == 0 || d.id >= bypass_id() || d.root == 0 || d.root % detail::page_size != 0)
      return reloco::unexpected(reloco::error::invalid_argument);
    return install(device, d.root, d.id, d.levels - 2u);
  }

  /**
   * @brief Lets @p device reach all memory, untranslated: for devices that are trusted, not for guests. It uses up the
   * highest domain ID. `error::unsupported_operation` if the unit cannot; attach a domain that maps memory 1:1 then.
   */
  [[nodiscard]] reloco::result<void> bypass(std::uint32_t device) noexcept {
    RELOCO_RETURN_IF_ERROR(usable());
    if ((ecap_ & (1u << 6)) == 0)
      return reloco::unexpected(reloco::error::unsupported_operation);
    constexpr std::uint64_t pass_through = 2u << 2;
    return install(device, pass_through, bypass_id(), (cap_ & levels4) != 0 ? 2 : 1);
  }

  /** @brief Refuses the accesses of @p device from now on; those under way are finished when it returns. */
  [[nodiscard]] reloco::result<void> detach(std::uint32_t device) noexcept {
    RELOCO_RETURN_IF_ERROR(usable());
    RELOCO_ASSIGN_OR_RETURN(const reloco::optional<dma_region> context, find(device, false));
    return context ? retire(device, *context) : reloco::result<void>{};
  }

  /** @brief Makes the unit forget translations of @p d. `iommu::unmap()` calls it. */
  [[nodiscard]] reloco::result<void> flush(const domain &d, std::uint64_t iova, std::uint64_t size) noexcept {
    RELOCO_RETURN_IF_ERROR(usable());
    RELOCO_RETURN_IF_ERROR(write_back());
    const std::uint32_t pages = (cap_ & (std::uint64_t{1} << 39)) != 0 ? detail::pages_to_flush(size) : 0;
    if (pages == 0)
      RELOCO_RETURN_IF_ERROR(flush_domain(d.id));
    for (std::uint32_t i = 0; i < pages; ++i)
      RELOCO_RETURN_IF_ERROR(
          command(2 | (3u << 4) | drain() | (std::uint64_t{d.id} << 16), iova + i * detail::page_size));
    return sync();
  }
  /** @brief Tells the unit of new translations, if it remembers that there were none. `iommu::map()` calls it. */
  [[nodiscard]] reloco::result<void> mapped(const domain &d, std::uint64_t iova, std::uint64_t size) noexcept {
    if ((cap_ & caches_absence) != 0)
      return flush(d, iova, size);
    return write_back();
  }

  /** @brief The next access the unit refused, if there is one. Few are kept; the rest is lost. */
  [[nodiscard]] reloco::result<reloco::optional<fault>> poll_fault() noexcept {
    RELOCO_RETURN_IF_ERROR(usable());
    const std::uint64_t records = ((cap_ >> 24) & 0x3FF) * 16;
    const std::uint32_t count = static_cast<std::uint32_t>((cap_ >> 40) & 0xFF) + 1;
    if (next_record_ >= count)
      next_record_ = 0;
    const std::uint64_t at = records + std::uint64_t{next_record_} * 16;
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t top, regs_.get(at + 12));
    constexpr std::uint32_t recorded = 1u << 31;
    if ((top & recorded) == 0) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t status, regs_.get(vtd_reg::fsts));
      if ((status & 1) != 0) // Faults were lost; go on recording.
        RELOCO_RETURN_IF_ERROR(regs_.put(vtd_reg::fsts, 1));
      if ((status & 2) == 0)
        return reloco::optional<fault>{};
      // There is one, but not where it was expected.
      next_record_ = (status >> 8) & 0xFF;
      if (next_record_ >= count)
        return reloco::unexpected(reloco::error::io_error);
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t there, regs_.get(records + std::uint64_t{next_record_} * 16 + 12));
      return (there & recorded) != 0 ? read_fault(records, there) : reloco::optional<fault>{};
    }
    return read_fault(records, top);
  }

  /** @brief Sends the unit's own interrupt when `poll_fault()` has something to @p message. */
  [[nodiscard]] reloco::result<void> enable_fault_interrupt(const pci::msi_message &message) noexcept {
    RELOCO_RETURN_IF_ERROR(regs_.put(vtd_reg::fedata, message.data));
    RELOCO_RETURN_IF_ERROR(regs_.put(vtd_reg::feaddr, detail::low_half(message.address)));
    if (opts_.x2apic)
      RELOCO_RETURN_IF_ERROR(regs_.put(vtd_reg::feuaddr, detail::high_half(message.address)));
    return regs_.put(vtd_reg::fectl, 0);
  }

  /**
   * @brief Allows @p device to raise the vectors @p vector to `vector + count - 1` on the CPU with the APIC ID @p cpu,
   * and nothing else. @p count is a power of two up to 32; for MSI-X, one call per vector is as good.
   * `error::not_initialized` without `vtd_options::remap_interrupts`, `error::resource_exhausted` if the table is full.
   */
  [[nodiscard]] reloco::result<remapped_interrupts>
  remap_interrupts(std::uint32_t device, std::uint8_t vector, std::uint32_t cpu, std::uint16_t count = 1) noexcept {
    RELOCO_RETURN_IF_ERROR(usable());
    if (!opts_.remap_interrupts)
      return reloco::unexpected(reloco::error::not_initialized);
    if (count == 0 || count > 32 || (count & (count - 1)) != 0 || vector < 32 || vector + count > 256 ||
        device > 0xFFFF || (!opts_.x2apic && cpu > 0xFF))
      return reloco::unexpected(reloco::error::invalid_argument);
    for (std::uint16_t first = 0; first < interrupt_entries; first = static_cast<std::uint16_t>(first + count)) {
      bool free = true;
      for (std::uint16_t i = 0; i < count; ++i)
        free = free && (interrupts_.template load_le<std::uint32_t>((first + i) * 16u) & 1) == 0;
      if (!free)
        continue;
      const std::uint32_t destination = opts_.x2apic ? cpu : cpu << 8;
      for (std::uint16_t i = 0; i < count; ++i) {
        const std::size_t at = (first + i) * 16u;
        interrupts_.store_le(at + 8, std::uint64_t{device} | (1u << 18)); // Only from this device.
        interrupts_.store_le(at + 4, destination);
        regs_.env().barrier();
        interrupts_.store_le(at, 1u | (std::uint32_t{vector} + i) << 16); // edge-triggered, fixed, physical
      }
      RELOCO_RETURN_IF_ERROR(forget_interrupts(first, count));
      remapped_interrupts r;
      r.first = first;
      r.count = count;
      // Remappable format; the low bits of the data are added to the index.
      r.message.address = 0xFEE0'0018u | (std::uint32_t{first} << 5);
      return r;
    }
    return reloco::unexpected(reloco::error::resource_exhausted);
  }
  /** @brief Takes back what `remap_interrupts()` allowed. */
  [[nodiscard]] reloco::result<void> release_interrupts(const remapped_interrupts &r) noexcept {
    RELOCO_RETURN_IF_ERROR(usable());
    if (r.first + r.count > interrupt_entries)
      return reloco::unexpected(reloco::error::out_of_range);
    for (std::uint16_t i = 0; i < r.count; ++i)
      interrupts_.store_le((r.first + i) * 16u, std::uint32_t{0});
    return forget_interrupts(r.first, r.count);
  }

  /**
   * @brief The redirection entry that makes an I/O APIC's pin raise the interrupt @p r, which was made for the I/O
   * APIC's source ID (in ACPI's `DMAR` table) and for the same @p vector. Edge-triggered and unmasked; add bit 13 for
   * active low and bit 16 to mask it. Level-triggered pins need bit 4 of the table entry set too, and are not
   * supported.
   */
  [[nodiscard]] static constexpr std::uint64_t io_apic_entry(const remapped_interrupts &r,
                                                             std::uint8_t vector) noexcept {
    return vector | (std::uint64_t{1} << 48) | (std::uint64_t{r.first} << 49);
  }

private:
  static constexpr std::uint64_t levels3 = 1u << 9, levels4 = 1u << 10, caches_absence = 1u << 7;
  // Bits of the command and status registers.
  static constexpr std::uint32_t translation = 1u << 31, set_root = 1u << 30, flush_writes = 1u << 27,
                                 queued_invalidation = 1u << 26, interrupt_remapping = 1u << 25,
                                 set_interrupt_table = 1u << 24, old_interrupts = 1u << 23;

  [[nodiscard]] reloco::result<void> usable() const noexcept {
    return running_ ? reloco::result<void>{} : reloco::unexpected(reloco::error::not_initialized);
  }

  /** The highest domain ID, kept for devices that are not translated: ID 0 has a meaning of its own on some units. */
  [[nodiscard]] std::uint16_t bypass_id() const noexcept {
    const unsigned width = 4 + 2 * static_cast<unsigned>(cap_ & 7);
    return static_cast<std::uint16_t>((1u << (width > 16 ? 16 : width)) - 1);
  }
  /** Bits of an IOTLB invalidation that make it wait for reads and writes under way. */
  [[nodiscard]] std::uint64_t drain() const noexcept {
    return ((cap_ & (std::uint64_t{1} << 54)) != 0 ? 1u << 6 : 0u) |
           ((cap_ & (std::uint64_t{1} << 55)) != 0 ? 1u << 7 : 0u);
  }

  /** Writes one command bit, keeping what is on, and waits until the status says so. */
  [[nodiscard]] reloco::result<void> turn(std::uint32_t what, bool on) noexcept {
    constexpr std::uint32_t lasting = translation | queued_invalidation | interrupt_remapping | old_interrupts;
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t now, regs_.get(vtd_reg::gsts));
    if (!on && (now & what) == 0)
      return {};
    RELOCO_RETURN_IF_ERROR(regs_.put(vtd_reg::gcmd, on ? (now & lasting) | what : now & lasting & ~what));
    // Flushing is finished when its bit is clear again.
    const std::uint32_t want = on && what != flush_writes ? what : 0;
    const auto done = regs_.wait(vtd_reg::gsts, what, want, opts_.timeout_ms);
    return done ? reloco::result<void>{} : reloco::unexpected(done.error());
  }

  /** Old units need to be told to write table changes from the chipset's buffers to memory. */
  [[nodiscard]] reloco::result<void> write_back() noexcept {
    regs_.env().barrier();
    return (cap_ & (1u << 4)) != 0 ? turn(flush_writes, true) : reloco::result<void>{};
  }

  [[nodiscard]] reloco::result<void> command(std::uint64_t low, std::uint64_t high) noexcept {
    const std::uint32_t next = (produced_ + 1) % command_entries;
    const std::uint64_t start = regs_.env().now_ms();
    for (;;) {
      const bool late = regs_.env().now_ms() - start > opts_.timeout_ms;
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t head, regs_.get(vtd_reg::iqh));
      if (head / 16 != next)
        break;
      RELOCO_RETURN_IF_ERROR(check_queue(late));
    }
    commands_.store_le(std::size_t{produced_} * 16, low);
    commands_.store_le(std::size_t{produced_} * 16 + 8, high);
    produced_ = next;
    regs_.env().barrier();
    return regs_.put(vtd_reg::iqt, produced_ * 16);
  }

  /** Waits until all queued commands took effect. */
  [[nodiscard]] reloco::result<void> sync() noexcept {
    constexpr std::uint64_t write_status = 1u << 5, fence = 1u << 6;
    ++waits_;
    RELOCO_RETURN_IF_ERROR(command(5 | write_status | fence | (std::uint64_t{waits_} << 32), done_.bus()));
    const std::uint64_t start = regs_.env().now_ms();
    for (;;) {
      const bool late = regs_.env().now_ms() - start > opts_.timeout_ms;
      if (done_.template load_le<std::uint32_t>(0) == waits_)
        break;
      RELOCO_RETURN_IF_ERROR(check_queue(late));
    }
    regs_.env().barrier();
    return {};
  }

  [[nodiscard]] reloco::result<void> check_queue(bool late) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t status, regs_.get(vtd_reg::fsts));
    const bool failed = (status & 0x70) != 0; // bad command, or a device did not answer
    if (failed || late) {
      running_ = false; // Translations may be stale: only start() makes the state known again.
      return reloco::unexpected(failed ? reloco::error::io_error : reloco::error::timed_out);
    }
    regs_.env().relax();
    return {};
  }

  [[nodiscard]] reloco::result<void> flush_domain(std::uint16_t id) noexcept {
    return command(2 | (2u << 4) | drain() | (std::uint64_t{id} << 16), 0);
  }
  [[nodiscard]] reloco::result<void> forget_device(std::uint32_t device, std::uint16_t id) noexcept {
    return command(1 | (3u << 4) | (std::uint64_t{id} << 16) | (std::uint64_t{device} << 32), 0);
  }
  [[nodiscard]] reloco::result<void> forget_interrupts(std::uint16_t first, std::uint16_t count) noexcept {
    RELOCO_RETURN_IF_ERROR(write_back());
    for (std::uint16_t i = 0; i < count; ++i)
      RELOCO_RETURN_IF_ERROR(command(4 | (1u << 4) | (std::uint64_t{first} + i) << 32, 0));
    return sync();
  }

  /** The context entry of @p device; @p make its bus's table if there is none. */
  [[nodiscard]] reloco::result<reloco::optional<dma_region>> find(std::uint32_t device,
                                                                  bool make) noexcept RELOCO_LIFETIMEBOUND {
    if (device > 0xFFFF)
      return reloco::unexpected(reloco::error::out_of_range);
    const std::size_t root = (device >> 8) * 16;
    const auto e = roots_.template load_le<std::uint64_t>(root);
    const std::size_t entry = (device & 255) * 16;
    if ((e & 1) != 0)
      return reloco::optional<dma_region>(
          dma_.part(static_cast<std::size_t>((e & ~std::uint64_t{1}) - dma_.bus()) + entry, 16));
    if (!make)
      return reloco::optional<dma_region>{};
    const auto table = unused_.take_front(detail::page_size, detail::page_size);
    if (!table)
      return reloco::unexpected(reloco::error::resource_exhausted);
    publish(roots_, root, table->bus() | 1);
    return reloco::optional<dma_region>(table->part(entry, 16));
  }

  /** Writes a word whose bit 0 makes it valid, with that half last. */
  void publish(const dma_region &to, std::size_t at, std::uint64_t value) const noexcept {
    to.store_le(at + 4, detail::high_half(value));
    regs_.env().barrier();
    to.store_le(at, detail::low_half(value));
    regs_.env().barrier();
  }

  [[nodiscard]] reloco::result<void> install(std::uint32_t device, std::uint64_t what, std::uint16_t id,
                                             std::uint32_t width) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const reloco::optional<dma_region> context, find(device, true));
    RELOCO_RETURN_IF_ERROR(retire(device, *context));
    context->store_le(8, width | (std::uint64_t{id} << 8));
    publish(*context, 0, what | 1);
    RELOCO_RETURN_IF_ERROR(write_back());
    if ((cap_ & caches_absence) != 0) { // It remembers that the device had no context, under ID 0.
      RELOCO_RETURN_IF_ERROR(forget_device(device, 0));
      RELOCO_RETURN_IF_ERROR(flush_domain(id));
      return sync();
    }
    return {};
  }

  /** Makes the context of @p device invalid and waits until the unit does not use it any more. */
  [[nodiscard]] reloco::result<void> retire(std::uint32_t device, const dma_region &context) noexcept {
    if ((context.template load_le<std::uint32_t>(0) & 1) == 0)
      return {};
    const auto id = static_cast<std::uint16_t>(context.template load_le<std::uint32_t>(8) >> 8);
    context.store_le(0, std::uint32_t{0});
    RELOCO_RETURN_IF_ERROR(write_back());
    RELOCO_RETURN_IF_ERROR(forget_device(device, id));
    RELOCO_RETURN_IF_ERROR(sync()); // Or a walk under way could fill the translation cache again.
    RELOCO_RETURN_IF_ERROR(flush_domain(id));
    return sync();
  }

  /** Reads and frees the fault record `next_record_`, whose highest word is @p top. */
  [[nodiscard]] reloco::result<reloco::optional<fault>> read_fault(std::uint64_t records, std::uint32_t top) noexcept {
    const std::uint64_t at = records + std::uint64_t{next_record_} * 16;
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t address, regs_.get64(at));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t source, regs_.get(at + 8));
    RELOCO_RETURN_IF_ERROR(regs_.put(at + 12, 1u << 31));
    ++next_record_;
    fault f;
    f.device = source & 0xFFFF;
    f.code = top & 0xFF;
    switch (f.code) {
    case 1: // no root entry
    case 2: // no context entry
      f.reason = fault_reason::device_blocked;
      break;
    case 4: // beyond the width of the domain
      f.reason = fault_reason::not_mapped;
      break;
    case 5: // write
    case 6: // read
      f.reason = fault_reason::no_permission;
      break;
    default:
      break;
    }
    if (f.code < 0x20) { // Not an interrupt.
      f.address = address & ~std::uint64_t{0xFFF};
      f.attempted = (top & (1u << 30)) != 0 ? access::read : access::write;
    }
    return reloco::optional<fault>(f);
  }

  detail::registers<Env, Space> regs_;
  dma_region dma_;
  vtd_options opts_;
  std::uint64_t cap_ = 0;
  std::uint64_t ecap_ = 0;
  dma_region roots_{};
  dma_region commands_{};
  dma_region interrupts_{};
  dma_region done_{};
  dma_region unused_{};
  std::uint32_t produced_ = 0;
  std::uint32_t waits_ = 0;
  std::uint32_t next_record_ = 0;
  bool running_ = false;
};

} // namespace structo::iommu
