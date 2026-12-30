// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file riscv_iommu.hpp
 * @brief `structo::iommu::riscv_iommu<Env>`: the RISC-V IOMMU (specification 1.0), for RV32 and RV64.
 *
 * It is a platform device or a PCI function of its own; the registers are the same (4 KiB, BAR 0 of the PCI function).
 * Devices are known by their `device_id`; for PCI that is the Requester ID, unless the devicetree's `iommu-map` says
 * otherwise. Both stages of translation are supported, one at a time: the first for the kernel's own devices, the
 * second for devices given to a guest. See `iommu.hpp` for how to use it and for `Env`.
 *
 * @code
 * structo::iommu::riscv_iommu<my_env> iommu(regs, dma, env);
 * RELOCO_RETURN_IF_ERROR(iommu.start());
 * @endcode
 *
 * A device's MSIs are translated as well: map the interrupt file they go to (a page of the hart's IMSIC) into its
 * domain, and give the device the address it has there. For a guest, map a guest interrupt file where the guest has
 * its IMSIC.
 *
 * Even on RV32 the page tables are Sv39 or wider; an IOMMU with only Sv32 is not supported. Neither are process IDs,
 * ATS and PRI, MSI page tables, and translation in two stages.
 */

#include "iommu.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <structo/dma_region.hpp>
#include <structo/io_space_ref.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::iommu {

struct riscv_iommu_options {
  std::uint32_t timeout_ms = 1000;
  /// Width of the device IDs in use, up to 24. PCI needs 16 per segment.
  std::uint8_t device_bits = 16;
  /// Raise the wired interrupt of vector 0 when `poll_fault()` has something. An IOMMU that only sends MSIs fails with
  /// `error::unsupported_operation`.
  bool interrupts = false;
};

/** @brief Registers of the RISC-V IOMMU. */
namespace riscv_iommu_reg {
inline constexpr std::uint64_t capabilities = 0x00, fctl = 0x08, ddtp = 0x10, cqb = 0x18, cqh = 0x20, cqt = 0x24,
                               fqb = 0x28, fqh = 0x30, fqt = 0x34, cqcsr = 0x48, fqcsr = 0x4C, pqcsr = 0x50,
                               ipsr = 0x54, icvec = 0x2F8;
} // namespace riscv_iommu_reg

template <typename Env, typename Space = device_io_space> class RELOCO_POINTER riscv_iommu {
public:
  static constexpr std::size_t command_entries = 256;
  static constexpr std::size_t fault_entries = 128;

  /**
   * @brief DMA memory needed, whatever its alignment, with @p directory_pages pages for the device directory. It takes
   * one page for the root, one for each 32768 device IDs and one for each 64, as they are first attached.
   */
  [[nodiscard]] static constexpr std::size_t dma_bytes(std::size_t directory_pages) noexcept {
    return (directory_pages + 4) * detail::page_size;
  }

  /** @param regs The registers (4 KiB). @param dma At least `dma_bytes()`, for as long as it runs. */
  riscv_iommu(io_space_ref<Space> regs RELOCO_LIFETIMEBOUND, dma_region dma RELOCO_LIFETIMEBOUND,
              const Env &env RELOCO_LIFETIMEBOUND, const riscv_iommu_options &opts = {}) noexcept
      : regs_(regs, env), dma_(dma), opts_(opts) {}

  riscv_iommu(const riscv_iommu &) = delete;
  riscv_iommu &operator=(const riscv_iommu &) = delete;

  /**
   * @brief Resets the IOMMU and turns translation on with no device attached, so that all DMA is refused. Also restarts
   * one that failed. `error::unsupported_operation` if it cannot walk Sv39 tables.
   */
  [[nodiscard]] reloco::result<void> start() noexcept {
    namespace reg = riscv_iommu_reg;
    running_ = false;
    RELOCO_ASSIGN_OR_RETURN(capabilities_, regs_.get64(reg::capabilities));
    if ((capabilities_ & (sv39 | sv39x4)) == 0 || opts_.device_bits > 24)
      return reloco::unexpected(reloco::error::unsupported_operation);
    const std::uint32_t signalling = (capabilities_ >> 28) & 3; // 0: MSI, 1: wires, 2: both
    if (opts_.interrupts && signalling == 0)
      return reloco::unexpected(reloco::error::unsupported_operation);

    RELOCO_RETURN_IF_ERROR(set_directory(0, mode_off));
    RELOCO_RETURN_IF_ERROR(stop_queues());
    // Little-endian, 64-bit page tables, interrupts through wires if there are any.
    RELOCO_RETURN_IF_ERROR(regs_.put(reg::fctl, signalling == 0 ? 0 : 2));

    dma_region left = dma_;
    RELOCO_ASSIGN_OR_RETURN(commands_, left.take_front(detail::page_size, detail::page_size));
    RELOCO_ASSIGN_OR_RETURN(faults_, left.take_front(detail::page_size, detail::page_size));
    RELOCO_ASSIGN_OR_RETURN(directory_, left.take_front(detail::page_size, detail::page_size));
    RELOCO_ASSIGN_OR_RETURN(fence_, left.take_front(64, 64));
    unused_ = left;
    produced_ = 0;
    consumed_ = 0;

    RELOCO_RETURN_IF_ERROR(regs_.put64(reg::cqb, (commands_.bus() >> 2) | (log2_of(command_entries) - 1)));
    RELOCO_RETURN_IF_ERROR(regs_.put(reg::cqt, 0));
    RELOCO_RETURN_IF_ERROR(regs_.put64(reg::fqb, (faults_.bus() >> 2) | (log2_of(fault_entries) - 1)));
    RELOCO_RETURN_IF_ERROR(regs_.put(reg::fqh, 0));
    regs_.env().barrier();
    RELOCO_RETURN_IF_ERROR(set_queue(reg::cqcsr, queue_on));
    if (opts_.interrupts)
      RELOCO_RETURN_IF_ERROR(regs_.put64(reg::icvec, 0));
    RELOCO_RETURN_IF_ERROR(set_queue(reg::fqcsr, queue_on | (opts_.interrupts ? 2u : 0u)));

    // The smallest directory that has all IDs: 6 (or 7) bits in the last level, 9 above.
    leaf_bits_ = (capabilities_ & msi_flat) != 0 ? 6 : 7;
    levels_ = opts_.device_bits <= leaf_bits_ ? 1 : opts_.device_bits <= leaf_bits_ + 9u ? 2 : 3;
    RELOCO_RETURN_IF_ERROR(set_directory(directory_.bus(), 1 + levels_));
    RELOCO_RETURN_IF_ERROR(command(cmd_forget_devices, 0));
    RELOCO_RETURN_IF_ERROR(command(cmd_forget_first_stage, 0));
    if (second_stage())
      RELOCO_RETURN_IF_ERROR(command(cmd_forget_second_stage, 0));
    RELOCO_RETURN_IF_ERROR(sync());
    running_ = true;
    return {};
  }

  /** @brief Turns translation off: devices reach all memory again. The IOMMU's DMA memory is free afterwards. */
  [[nodiscard]] reloco::result<void> stop() noexcept {
    running_ = false;
    RELOCO_RETURN_IF_ERROR(set_directory(0, mode_off));
    RELOCO_RETURN_IF_ERROR(stop_queues());
    return set_directory(0, mode_bare);
  }

  /** @brief Whether the IOMMU snoops the CPU's caches: the specification leaves no other choice for ordinary memory. */
  [[nodiscard]] bool coherent() const noexcept { return true; }

  /** @brief The page tables to make for a domain of @p kind, or `error::unsupported_operation`. After `start()`. */
  [[nodiscard]] reloco::result<table_shape> shape(table_kind kind) const noexcept {
    // Physical addresses have up to 56 bits; page_table makes 52 of them.
    const auto width = static_cast<std::uint8_t>((capabilities_ >> 32) & 63);
    const std::uint8_t output = width > 52 ? 52 : width;
    if (kind == table_kind::riscv_first_stage && (capabilities_ & sv48) != 0)
      return table_shape{4, 47, output, 2}; // The upper half of the 48 bits is only reached by sign-extended ones.
    if (kind == table_kind::riscv_first_stage && (capabilities_ & sv39) != 0)
      return table_shape{3, 38, output, 2};
    if (kind == table_kind::riscv_second_stage && (capabilities_ & sv48x4) != 0)
      return table_shape{4, 50, output, 2};
    if (kind == table_kind::riscv_second_stage && (capabilities_ & sv39x4) != 0)
      return table_shape{3, 41, output, 2};
    return reloco::unexpected(reloco::error::unsupported_operation);
  }

  /** @brief Makes @p device use @p d, whose tables must stay until it is detached; replaces what it had before. */
  [[nodiscard]] reloco::result<void> attach(std::uint32_t device, const domain &d) noexcept {
    RELOCO_RETURN_IF_ERROR(usable());
    const bool second = d.kind == table_kind::riscv_second_stage;
    if (!second && d.kind != table_kind::riscv_first_stage)
      return reloco::unexpected(reloco::error::unsupported_operation);
    const std::uint64_t needed = d.levels == 3 ? (second ? sv39x4 : sv39) : (second ? sv48x4 : sv48);
    if ((d.levels != 3 && d.levels != 4) || (capabilities_ & needed) == 0)
      return reloco::unexpected(reloco::error::unsupported_operation);
    if (d.id == 0 || d.root == 0 || d.root % (second ? 4 * detail::page_size : detail::page_size) != 0)
      return reloco::unexpected(reloco::error::invalid_argument);
    const std::uint64_t root = (std::uint64_t{d.levels == 3 ? 8u : 9u} << 60) | (d.root >> 12);
    if (second)
      return install(device, root | (std::uint64_t{d.id} << 44), 0, 0);
    return install(device, 0, std::uint64_t{d.id} << 12, root);
  }

  /** @brief Lets @p device reach all memory, untranslated: for devices that are trusted, not for guests. */
  [[nodiscard]] reloco::result<void> bypass(std::uint32_t device) noexcept {
    RELOCO_RETURN_IF_ERROR(usable());
    return install(device, 0, 0, 0);
  }

  /** @brief Refuses the accesses of @p device from now on; those under way are finished when it returns. */
  [[nodiscard]] reloco::result<void> detach(std::uint32_t device) noexcept {
    RELOCO_RETURN_IF_ERROR(usable());
    RELOCO_ASSIGN_OR_RETURN(const reloco::optional<dma_region> context, find(device, false));
    return context ? retire(device, *context) : reloco::result<void>{};
  }

  /** @brief Makes the IOMMU forget translations of @p d. `iommu::unmap()` calls it. */
  [[nodiscard]] reloco::result<void> flush(const domain &d, std::uint64_t iova, std::uint64_t size) noexcept {
    RELOCO_RETURN_IF_ERROR(usable());
    constexpr std::uint64_t one_address = 1u << 10, one_process = std::uint64_t{1} << 32,
                            one_guest = std::uint64_t{1} << 33;
    const std::uint64_t what = d.kind == table_kind::riscv_second_stage
                                   ? cmd_forget_second_stage | one_guest | (std::uint64_t{d.id} << 44)
                                   : cmd_forget_first_stage | one_process | (std::uint64_t{d.id} << 12);
    const std::uint32_t pages = detail::pages_to_flush(size);
    if (pages == 0)
      RELOCO_RETURN_IF_ERROR(command(what, 0));
    for (std::uint32_t i = 0; i < pages; ++i)
      RELOCO_RETURN_IF_ERROR(command(what | one_address, (iova + i * detail::page_size) >> 2));
    return sync();
  }
  /** @brief Tells the IOMMU of new translations: it may remember that there were none. `iommu::map()` calls it. */
  [[nodiscard]] reloco::result<void> mapped(const domain &d, std::uint64_t iova, std::uint64_t size) noexcept {
    return flush(d, iova, size);
  }

  /** @brief The next access the IOMMU refused, if there is one. Faults beyond 127 that nobody fetched are lost. */
  [[nodiscard]] reloco::result<reloco::optional<fault>> poll_fault() noexcept {
    namespace reg = riscv_iommu_reg;
    RELOCO_RETURN_IF_ERROR(usable());
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t produced, regs_.get(reg::fqt));
    if (produced == consumed_) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t status, regs_.get(reg::fqcsr));
      if ((status & queue_errors) != 0) // Faults were lost; go on recording.
        RELOCO_RETURN_IF_ERROR(regs_.put(reg::fqcsr, status));
      RELOCO_RETURN_IF_ERROR(regs_.put(reg::ipsr, 2));
      // One recorded between reading the tail and clearing the interrupt would raise no new one.
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t again, regs_.get(reg::fqt));
      if (again == consumed_)
        return reloco::optional<fault>{};
    }
    regs_.env().barrier();
    const std::size_t at = (consumed_ % fault_entries) * 32;
    const auto head = faults_.template load_le<std::uint64_t>(at);
    const auto address = faults_.template load_le<std::uint64_t>(at + 16);
    consumed_ = (consumed_ + 1) % fault_entries;
    regs_.env().barrier();
    RELOCO_RETURN_IF_ERROR(regs_.put(reg::fqh, consumed_));

    fault f;
    f.device = static_cast<std::uint32_t>(head >> 40);
    f.code = static_cast<std::uint32_t>(head & 0xFFF);
    const std::uint32_t type = (head >> 34) & 63;
    if (type >= 1 && type <= 7) {
      f.address = address;
      f.attempted = (type & 3) == 3 ? access::write : access::read;
    }
    switch (f.code) {
    case 256: // All inbound transactions disallowed
    case 258: // DDT entry not valid
      f.reason = fault_reason::device_blocked;
      break;
    // Page faults: RISC-V does not tell a missing page from one without the permission.
    case 12:
    case 13:
    case 15:
    case 20:
    case 21:
    case 23:
      f.reason = fault_reason::not_mapped;
      break;
    case 1:
    case 5:
    case 7: // Physical memory protection
      f.reason = fault_reason::no_permission;
      break;
    default:
      break;
    }
    return reloco::optional<fault>(f);
  }

private:
  static_assert(command_entries * 16 == detail::page_size && fault_entries * 32 == detail::page_size);

  static constexpr std::uint64_t sv39 = 1u << 9, sv48 = 1u << 10, sv39x4 = 1u << 17, sv48x4 = 1u << 18,
                                 msi_flat = 1u << 22;
  static constexpr std::uint32_t mode_off = 0, mode_bare = 1;
  static constexpr std::uint32_t queue_on = 1, queue_errors = 3u << 8, queue_active = 1u << 16, busy = 1u << 17;
  static constexpr std::uint64_t cmd_forget_first_stage = 1, cmd_forget_second_stage = 1 | (1u << 7), cmd_fence = 2,
                                 cmd_forget_devices = 3;

  [[nodiscard]] static constexpr std::uint32_t log2_of(std::size_t n) noexcept {
    std::uint32_t bits = 0;
    while ((std::size_t{1} << bits) < n)
      ++bits;
    return bits;
  }

  [[nodiscard]] bool second_stage() const noexcept { return (capabilities_ & (sv39x4 | sv48x4)) != 0; }

  [[nodiscard]] reloco::result<void> usable() const noexcept {
    return running_ ? reloco::result<void>{} : reloco::unexpected(reloco::error::not_initialized);
  }

  [[nodiscard]] reloco::result<void> set_directory(std::uint64_t root, std::uint32_t mode) noexcept {
    namespace reg = riscv_iommu_reg;
    constexpr std::uint32_t changing = 1u << 4;
    RELOCO_RETURN_IF_ERROR(regs_.wait(reg::ddtp, changing, 0, opts_.timeout_ms));
    RELOCO_RETURN_IF_ERROR(regs_.put64(reg::ddtp, (root >> 2) | mode));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t now, regs_.wait(reg::ddtp, changing, 0, opts_.timeout_ms));
    if ((now & 15) != mode)
      return reloco::unexpected(reloco::error::unsupported_operation);
    return {};
  }

  [[nodiscard]] reloco::result<void> set_queue(std::uint64_t csr, std::uint32_t value) noexcept {
    RELOCO_RETURN_IF_ERROR(regs_.wait(csr, busy, 0, opts_.timeout_ms));
    // The errors recorded before are cleared by writing them back.
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t old, regs_.get(csr));
    RELOCO_RETURN_IF_ERROR(regs_.put(csr, value | (old & 0xF00)));
    const std::uint32_t want = value != 0 ? queue_active : 0;
    const auto done = regs_.wait(csr, busy | queue_active, want, opts_.timeout_ms);
    return done ? reloco::result<void>{} : reloco::unexpected(done.error());
  }
  [[nodiscard]] reloco::result<void> stop_queues() noexcept {
    namespace reg = riscv_iommu_reg;
    RELOCO_RETURN_IF_ERROR(set_queue(reg::cqcsr, 0));
    RELOCO_RETURN_IF_ERROR(set_queue(reg::fqcsr, 0));
    return set_queue(reg::pqcsr, 0);
  }

  [[nodiscard]] reloco::result<void> command(std::uint64_t first, std::uint64_t second) noexcept {
    namespace reg = riscv_iommu_reg;
    const std::uint32_t next = (produced_ + 1) % command_entries;
    const std::uint64_t start = regs_.env().now_ms();
    for (;;) {
      const bool late = regs_.env().now_ms() - start > opts_.timeout_ms;
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t consumed, regs_.get(reg::cqh));
      if (consumed != next)
        break;
      RELOCO_RETURN_IF_ERROR(check_queue(late));
    }
    commands_.store_le(std::size_t{produced_} * 16, first);
    commands_.store_le(std::size_t{produced_} * 16 + 8, second);
    produced_ = next;
    regs_.env().barrier();
    return regs_.put(reg::cqt, produced_);
  }

  /** Waits until all queued commands took effect, and accesses made before them are finished. */
  [[nodiscard]] reloco::result<void> sync() noexcept {
    constexpr std::uint64_t to_address = 1u << 10, reads = 1u << 12, writes = 1u << 13;
    ++fences_;
    RELOCO_RETURN_IF_ERROR(
        command(cmd_fence | to_address | reads | writes | (std::uint64_t{fences_} << 32), fence_.bus() >> 2));
    const std::uint64_t start = regs_.env().now_ms();
    for (;;) {
      const bool late = regs_.env().now_ms() - start > opts_.timeout_ms;
      if (fence_.template load_le<std::uint32_t>(0) == fences_)
        break;
      RELOCO_RETURN_IF_ERROR(check_queue(late));
    }
    regs_.env().barrier();
    return {};
  }

  [[nodiscard]] reloco::result<void> check_queue(bool late) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t status, regs_.get(riscv_iommu_reg::cqcsr));
    const bool failed = (status & 0x700) != 0; // memory fault, time-out, illegal command
    if (failed || late) {
      running_ = false; // Translations may be stale: only start() makes the state known again.
      return reloco::unexpected(failed ? reloco::error::io_error : reloco::error::timed_out);
    }
    regs_.env().relax();
    return {};
  }

  /** The device context of @p device; @p make the directory's pages on the way. */
  [[nodiscard]] reloco::result<reloco::optional<dma_region>> find(std::uint32_t device,
                                                                  bool make) noexcept RELOCO_LIFETIMEBOUND {
    if ((device >> opts_.device_bits) != 0)
      return reloco::unexpected(reloco::error::out_of_range);
    dma_region table = directory_;
    for (unsigned level = levels_ - 1; level != 0; --level) {
      const std::size_t at = ((device >> (leaf_bits_ + 9 * (level - 1))) & 511) * 8;
      const auto e = table.template load_le<std::uint64_t>(at);
      if ((e & 1) != 0) {
        const std::uint64_t next = (e & detail::bits<53, 10>) << 2;
        table = dma_.part(static_cast<std::size_t>(next - dma_.bus()), detail::page_size);
        continue;
      }
      if (!make)
        return reloco::optional<dma_region>{};
      const auto page = unused_.take_front(detail::page_size, detail::page_size);
      if (!page)
        return reloco::unexpected(reloco::error::resource_exhausted);
      publish(table, at, (page->bus() >> 2) | 1);
      table = *page;
    }
    const std::size_t bytes = detail::page_size >> leaf_bits_;
    return reloco::optional<dma_region>(table.part((device & ((1u << leaf_bits_) - 1)) * bytes, bytes));
  }

  /** Writes a word whose bit 0 makes it valid, with that half last. */
  void publish(const dma_region &to, std::size_t at, std::uint64_t value) const noexcept {
    to.store_le(at + 4, detail::high_half(value));
    regs_.env().barrier();
    to.store_le(at, detail::low_half(value));
    regs_.env().barrier();
  }

  [[nodiscard]] reloco::result<void> install(std::uint32_t device, std::uint64_t second, std::uint64_t attributes,
                                             std::uint64_t first) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const reloco::optional<dma_region> context, find(device, true));
    RELOCO_RETURN_IF_ERROR(retire(device, *context));
    context->store_le(8, second);
    context->store_le(16, attributes);
    context->store_le(24, first);
    publish(*context, 0, 1);
    RELOCO_RETURN_IF_ERROR(forget(device));
    return sync();
  }

  [[nodiscard]] reloco::result<void> forget(std::uint32_t device) noexcept {
    return command(cmd_forget_devices | (std::uint64_t{1} << 33) | (std::uint64_t{device} << 40), 0);
  }

  /** Makes the context of @p device invalid and waits until the IOMMU does not use it any more. */
  [[nodiscard]] reloco::result<void> retire(std::uint32_t device, const dma_region &context) noexcept {
    if ((context.template load_le<std::uint32_t>(0) & 1) == 0)
      return {};
    context.store_le(0, std::uint32_t{0});
    regs_.env().barrier();
    RELOCO_RETURN_IF_ERROR(forget(device));
    return sync();
  }

  detail::registers<Env, Space> regs_;
  dma_region dma_;
  riscv_iommu_options opts_;
  std::uint64_t capabilities_ = 0;
  dma_region commands_{};
  dma_region faults_{};
  dma_region directory_{};
  dma_region fence_{};
  dma_region unused_{};
  std::uint32_t produced_ = 0;
  std::uint32_t consumed_ = 0;
  std::uint32_t fences_ = 0;
  unsigned leaf_bits_ = 6;
  unsigned levels_ = 1;
  bool running_ = false;
};

} // namespace structo::iommu
