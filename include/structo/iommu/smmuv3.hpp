// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file smmuv3.hpp
 * @brief `structo::iommu::smmuv3<Env>`: Arm's System MMU, version 3, for 32- and 64-bit Arm CPUs.
 *
 * Devices are known by their StreamID; for PCI that is the Requester ID, unless the devicetree's `iommu-map` or ACPI's
 * IORT say otherwise. Both stages of translation are supported, one at a time: stage 1 for the kernel's own devices,
 * stage 2 for devices given to a guest. See `iommu.hpp` for how to use it and for `Env`.
 *
 * @code
 * structo::iommu::smmuv3<my_env> smmu(regs, dma, env); // 128 KiB of registers
 * RELOCO_RETURN_IF_ERROR(smmu.start());
 * @endcode
 *
 * A device's MSIs are translated as well: map the doorbell (the page of `GITS_TRANSLATER`) into its domain, as device
 * memory, and give the device the address it has there.
 *
 * Stream tables are allocated from the `dma_region` for 256 StreamIDs at a time, when a device with one of them is
 * first attached. If `coherent()` is false, the region must be mapped uncached.
 *
 * Not supported: PASIDs (SubstreamIDs), ATS and PRI, stalling faults, nested translation, the Secure and Realm
 * programming interfaces.
 */

#include "iommu.hpp"
#include "page_table.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <structo/dma_region.hpp>
#include <structo/io_space_ref.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::iommu {

struct smmuv3_options {
  std::uint32_t timeout_ms = 1000;
  /// Width of the StreamIDs in use, if smaller than the SMMU's. PCI needs 16 per segment.
  std::uint8_t stream_bits = 16;
  /// Raise the event queue's wired interrupt when `poll_fault()` has something, and the one for global errors.
  bool interrupts = false;
};

/** @brief Registers, commands and events of the SMMUv3 (Arm IHI 0070). */
namespace smmu {
inline constexpr std::uint64_t idr0 = 0x00, idr1 = 0x04, idr5 = 0x14, cr0 = 0x20, cr0ack = 0x24, cr1 = 0x28, cr2 = 0x2C,
                               gbpa = 0x44, irq_ctrl = 0x50, irq_ctrlack = 0x54, gerror = 0x60, gerrorn = 0x64,
                               gerror_irq_cfg0 = 0x68, strtab_base = 0x80, strtab_base_cfg = 0x88, cmdq_base = 0x90,
                               cmdq_prod = 0x98, cmdq_cons = 0x9C, eventq_base = 0xA0, eventq_irq_cfg0 = 0xB0,
                               eventq_prod = 0x1'00A8, eventq_cons = 0x1'00AC;

inline constexpr std::uint32_t cr0_enable = 1u << 0, cr0_eventq = 1u << 2, cr0_cmdq = 1u << 3;
inline constexpr std::uint32_t gbpa_abort = 1u << 20, gbpa_update = 1u << 31;

inline constexpr std::uint64_t cmd_cfgi_ste = 0x03, cmd_cfgi_all = 0x04, cmd_tlbi_nh_asid = 0x11, cmd_tlbi_nh_va = 0x12,
                               cmd_tlbi_el2_all = 0x20, cmd_tlbi_s12_vmall = 0x28, cmd_tlbi_s2_ipa = 0x2A,
                               cmd_tlbi_nsnh_all = 0x30, cmd_sync = 0x46;
} // namespace smmu

template <typename Env, typename Space = device_io_space> class RELOCO_POINTER smmuv3 {
public:
  static constexpr std::size_t command_entries = 256;
  static constexpr std::size_t event_entries = 128;
  static constexpr std::size_t streams_per_table = 256;

  /**
   * @brief DMA memory needed, whatever its alignment, for devices in @p stream_tables groups of 256 StreamIDs (for PCI:
   * on so many buses). An SMMU with one-level stream tables needs all `2^stream_bits / 256` groups, and the region must
   * start at a multiple of `64 << stream_bits`.
   */
  [[nodiscard]] static constexpr std::size_t dma_bytes(std::size_t stream_tables) noexcept {
    return 2 * queue_bytes + directory_bytes + stream_tables * (2 * table_bytes) + 2 * table_bytes;
  }

  /** @param regs The SMMU's two register pages (128 KiB). @param dma At least `dma_bytes()`, for as long as it runs. */
  smmuv3(io_space_ref<Space> regs RELOCO_LIFETIMEBOUND, dma_region dma RELOCO_LIFETIMEBOUND,
         const Env &env RELOCO_LIFETIMEBOUND, const smmuv3_options &opts = {}) noexcept
      : regs_(regs, env), dma_(dma), opts_(opts) {}

  smmuv3(const smmuv3 &) = delete;
  smmuv3 &operator=(const smmuv3 &) = delete;

  /**
   * @brief Resets the SMMU and turns translation on with no device attached, so that all DMA is refused. Also restarts
   * one that failed. `error::unsupported_operation` if it lacks what this driver needs (AArch64 tables of 4 KiB pages).
   */
  [[nodiscard]] reloco::result<void> start() noexcept {
    running_ = false;
    RELOCO_RETURN_IF_ERROR(identify());
    // Refuse all accesses while translation is off, not let them through.
    RELOCO_RETURN_IF_ERROR(set_bypass(false));
    RELOCO_RETURN_IF_ERROR(enable(0));
    RELOCO_RETURN_IF_ERROR(regs_.put(smmu::irq_ctrl, 0));
    RELOCO_RETURN_IF_ERROR(regs_.wait(smmu::irq_ctrlack, 7, 0, opts_.timeout_ms));

    dma_region left = dma_;
    if (two_level_) {
      RELOCO_ASSIGN_OR_RETURN(streams_, left.take_front(directory_bytes, directory_bytes));
    } else {
      const std::size_t bytes = std::size_t{64} << stream_bits_;
      RELOCO_ASSIGN_OR_RETURN(streams_, left.take_front(bytes, bytes));
      RELOCO_ASSIGN_OR_RETURN(contexts_, left.take_front(bytes, 64));
    }
    RELOCO_ASSIGN_OR_RETURN(commands_, left.take_front(queue_bytes, queue_bytes));
    RELOCO_ASSIGN_OR_RETURN(events_, left.take_front(queue_bytes, queue_bytes));
    unused_ = left;

    // Inner Shareable write-back for tables and queues if the SMMU snoops; Non-cacheable otherwise.
    RELOCO_RETURN_IF_ERROR(regs_.put(smmu::cr1, coherent_ ? 0xD75 : 0));
    // Record unknown StreamIDs, and ignore the CPUs' TLB maintenance: this driver sends commands.
    RELOCO_RETURN_IF_ERROR(regs_.put(smmu::cr2, 6));
    RELOCO_RETURN_IF_ERROR(regs_.put64(smmu::strtab_base, streams_.bus() | (std::uint64_t{1} << 62)));
    RELOCO_RETURN_IF_ERROR(regs_.put(smmu::strtab_base_cfg, stream_bits_ | (two_level_ ? (1u << 16) | (8u << 6) : 0u)));

    constexpr std::uint64_t allocate = std::uint64_t{1} << 62;
    produced_ = 0;
    RELOCO_RETURN_IF_ERROR(regs_.put64(smmu::cmdq_base, commands_.bus() | allocate | log2_of(command_entries)));
    RELOCO_RETURN_IF_ERROR(regs_.put(smmu::cmdq_prod, 0));
    RELOCO_RETURN_IF_ERROR(regs_.put(smmu::cmdq_cons, 0));
    // Errors from before are not ours.
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t errors, regs_.get(smmu::gerror));
    RELOCO_RETURN_IF_ERROR(regs_.put(smmu::gerrorn, errors));
    regs_.env().barrier();
    RELOCO_RETURN_IF_ERROR(enable(smmu::cr0_cmdq));

    RELOCO_RETURN_IF_ERROR(command(smmu::cmd_cfgi_all, 31));
    if (hypervisor_)
      RELOCO_RETURN_IF_ERROR(command(smmu::cmd_tlbi_el2_all, 0));
    RELOCO_RETURN_IF_ERROR(command(smmu::cmd_tlbi_nsnh_all, 0));
    RELOCO_RETURN_IF_ERROR(sync());

    consumed_ = 0;
    RELOCO_RETURN_IF_ERROR(regs_.put64(smmu::eventq_base, events_.bus() | allocate | log2_of(event_entries)));
    RELOCO_RETURN_IF_ERROR(regs_.put(smmu::eventq_prod, 0));
    RELOCO_RETURN_IF_ERROR(regs_.put(smmu::eventq_cons, 0));
    RELOCO_RETURN_IF_ERROR(enable(smmu::cr0_cmdq | smmu::cr0_eventq));
    if (opts_.interrupts) {
      if (sends_msi_) { // The wired interrupts are used if no MSI is configured.
        RELOCO_RETURN_IF_ERROR(regs_.put64(smmu::gerror_irq_cfg0, 0));
        RELOCO_RETURN_IF_ERROR(regs_.put64(smmu::eventq_irq_cfg0, 0));
      }
      RELOCO_RETURN_IF_ERROR(regs_.put(smmu::irq_ctrl, 5));
      RELOCO_RETURN_IF_ERROR(regs_.wait(smmu::irq_ctrlack, 7, 5, opts_.timeout_ms));
    }
    const auto on = enable(smmu::cr0_cmdq | smmu::cr0_eventq | smmu::cr0_enable);
    running_ = on.has_value();
    return on;
  }

  /** @brief Turns the SMMU off: devices reach all memory again, untranslated. Its DMA memory is free afterwards. */
  [[nodiscard]] reloco::result<void> stop() noexcept {
    running_ = false;
    RELOCO_RETURN_IF_ERROR(regs_.put(smmu::irq_ctrl, 0));
    RELOCO_RETURN_IF_ERROR(enable(0));
    return set_bypass(true);
  }

  /** @brief Whether the SMMU snoops the CPU's caches when it reads tables and queues. Valid after `start()`. */
  [[nodiscard]] bool coherent() const noexcept { return coherent_; }

  /** @brief The page tables to make for a domain of @p kind, or `error::unsupported_operation`. After `start()`. */
  [[nodiscard]] reloco::result<table_shape> shape(table_kind kind) const noexcept {
    if ((kind == table_kind::arm_stage1 && stage1_) || (kind == table_kind::arm_stage2 && stage2_)) {
      // An address of stage 2 is at most as wide as a physical one; fewer than 43 bits start a level lower.
      if (kind == table_kind::arm_stage2 && output_bits_ < 44)
        return table_shape{3, static_cast<std::uint8_t>(output_bits_ < 39 ? output_bits_ : 39), output_bits_, 2};
      return table_shape{4, kind == table_kind::arm_stage2 ? output_bits_ : std::uint8_t{48}, output_bits_, 2};
    }
    return reloco::unexpected(reloco::error::unsupported_operation);
  }

  /** @brief Makes @p device use @p d, whose tables must stay until it is detached; replaces what it had before. */
  [[nodiscard]] reloco::result<void> attach(std::uint32_t device, const domain &d) noexcept {
    RELOCO_RETURN_IF_ERROR(usable());
    RELOCO_ASSIGN_OR_RETURN(const table_shape supported, shape(d.kind));
    if (d.id == 0 || (d.id >> id_bits(d.kind)) != 0 || d.root == 0 || d.root % detail::page_size != 0 ||
        d.input_bits < 32 || d.input_bits > supported.input_bits || d.levels != (d.input_bits > 39 ? 4 : 3))
      return reloco::unexpected(reloco::error::invalid_argument);
    RELOCO_ASSIGN_OR_RETURN(const slot s, find_or_make(device));
    RELOCO_RETURN_IF_ERROR(retire(device, s));

    const std::uint64_t size_offset = 64u - d.input_bits;
    // Table walks: write-back and Inner Shareable, or Non-cacheable; the output size as in IDR5.
    const std::uint64_t walks = coherent_ ? 0x35 : 0;
    entry e{};
    if (d.kind == table_kind::arm_stage1) {
      constexpr std::uint64_t valid = std::uint64_t{1} << 31, aarch64 = std::uint64_t{1} << 41,
                              record = std::uint64_t{1} << 45, abort = std::uint64_t{1} << 46,
                              own_asids = std::uint64_t{1} << 47, no_ttb1 = 1u << 30;
      entry c{};
      c[0] = size_offset | (walks << 8) | no_ttb1 | (std::uint64_t{output_size_} << 32) | aarch64 | record | abort |
             own_asids | (std::uint64_t{d.id} << 48);
      c[1] = d.root;
      c[3] = arm_stage1::memory_attributes;
      write(s.context, c, valid);
      e[0] = (std::uint64_t{5} << 1) | s.context.bus();
      // Do not stall the device on a fault, if it could be.
      e[1] = (coherent_ ? 0xD4 : 0) | (may_stall_ ? 1u << 27 : 0);
    } else {
      constexpr std::uint64_t aarch64 = std::uint64_t{1} << 51, record = std::uint64_t{1} << 58;
      e[0] = std::uint64_t{6} << 1;
      e[1] = incoming_shareability;
      e[2] = d.id | (size_offset << 32) | (std::uint64_t{d.levels == 4 ? 2u : 1u} << 38) | (walks << 40) |
             (std::uint64_t{output_size_} << 48) | aarch64 | record;
      e[3] = d.root;
    }
    write(s.stream, e, 1);
    RELOCO_RETURN_IF_ERROR(invalidate(device));
    return sync();
  }

  /** @brief Lets @p device reach all memory, untranslated: for devices that are trusted, not for guests. */
  [[nodiscard]] reloco::result<void> bypass(std::uint32_t device) noexcept {
    RELOCO_RETURN_IF_ERROR(usable());
    RELOCO_ASSIGN_OR_RETURN(const slot s, find_or_make(device));
    RELOCO_RETURN_IF_ERROR(retire(device, s));
    entry e{};
    e[0] = std::uint64_t{4} << 1;
    e[1] = incoming_shareability;
    write(s.stream, e, 1);
    RELOCO_RETURN_IF_ERROR(invalidate(device));
    return sync();
  }

  /** @brief Refuses the accesses of @p device from now on; those under way are finished when it returns. */
  [[nodiscard]] reloco::result<void> detach(std::uint32_t device) noexcept {
    RELOCO_RETURN_IF_ERROR(usable());
    RELOCO_ASSIGN_OR_RETURN(const reloco::optional<slot> s, find(device));
    if (!s)
      return {};
    return retire(device, *s);
  }

  /** @brief Makes the SMMU forget translations of @p d. `iommu::unmap()` calls it. */
  [[nodiscard]] reloco::result<void> flush(const domain &d, std::uint64_t iova, std::uint64_t size) noexcept {
    RELOCO_RETURN_IF_ERROR(usable());
    const bool stage1 = d.kind == table_kind::arm_stage1;
    const std::uint64_t tag = std::uint64_t{d.id} << (stage1 ? 48 : 32);
    const std::uint32_t pages = detail::pages_to_flush(size);
    if (pages == 0)
      RELOCO_RETURN_IF_ERROR(command((stage1 ? smmu::cmd_tlbi_nh_asid : smmu::cmd_tlbi_s12_vmall) | tag, 0));
    for (std::uint32_t i = 0; i < pages; ++i)
      RELOCO_RETURN_IF_ERROR(
          command((stage1 ? smmu::cmd_tlbi_nh_va : smmu::cmd_tlbi_s2_ipa) | tag, iova + i * detail::page_size));
    return sync();
  }
  /** @brief Tells the SMMU of new translations, which it notices by itself. `iommu::map()` calls it. */
  [[nodiscard]] reloco::result<void> mapped(const domain &, std::uint64_t, std::uint64_t) noexcept {
    regs_.env().barrier();
    return {};
  }

  /** @brief The next access the SMMU refused, if there is one. Faults beyond 128 that nobody fetched are lost. */
  [[nodiscard]] reloco::result<reloco::optional<fault>> poll_fault() noexcept {
    RELOCO_RETURN_IF_ERROR(usable());
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t produced, regs_.get(smmu::eventq_prod));
    constexpr std::uint32_t index_and_wrap = 2 * event_entries - 1, overflow = 1u << 31;
    if (((produced ^ consumed_) & index_and_wrap) == 0) {
      if (((produced ^ consumed_) & overflow) != 0) { // Acknowledge that events were lost.
        consumed_ ^= overflow;
        RELOCO_RETURN_IF_ERROR(regs_.put(smmu::eventq_cons, consumed_));
      }
      return reloco::optional<fault>{};
    }
    regs_.env().barrier();
    const std::size_t at = (consumed_ & (event_entries - 1)) * 32;
    const auto head = events_.template load_le<std::uint64_t>(at);
    const auto flags = events_.template load_le<std::uint64_t>(at + 8);
    const auto address = events_.template load_le<std::uint64_t>(at + 16);
    consumed_ = (consumed_ & overflow) | ((consumed_ + 1) & index_and_wrap);
    regs_.env().barrier();
    RELOCO_RETURN_IF_ERROR(regs_.put(smmu::eventq_cons, consumed_));

    fault f;
    f.device = detail::high_half(head);
    f.code = static_cast<std::uint32_t>(head & 0xFF);
    switch (f.code) {
    case 0x02: // C_BAD_STREAMID
    case 0x04: // C_BAD_STE
    case 0x06: // F_STREAM_DISABLED
      f.reason = fault_reason::device_blocked;
      break;
    case 0x10: // F_TRANSLATION
    case 0x11: // F_ADDR_SIZE
      f.reason = fault_reason::not_mapped;
      break;
    case 0x12: // F_ACCESS
    case 0x13: // F_PERMISSION
      f.reason = fault_reason::no_permission;
      break;
    default:
      break;
    }
    if (f.code >= 0x10 && f.code <= 0x13) {
      f.address = address;
      f.attempted = (flags & (std::uint64_t{1} << 35)) != 0 ? access::read : access::write;
    }
    return reloco::optional<fault>(f);
  }

private:
  static constexpr std::size_t queue_bytes = 4096;
  static constexpr std::size_t directory_bytes = 2048;
  static constexpr std::size_t table_bytes = streams_per_table * 64;
  static_assert(command_entries * 16 == queue_bytes && event_entries * 32 == queue_bytes);

  static constexpr std::uint64_t incoming_shareability = std::uint64_t{1} << 44; ///< As the device says.

  /** The first half of a stream table entry or context descriptor; the rest is zero here. */
  using entry = reloco::array<std::uint64_t, 4>;
  /** A StreamID's entry and the context descriptor that goes with it. */
  struct RELOCO_POINTER slot {
    dma_region stream{};
    dma_region context{};
  };

  [[nodiscard]] static constexpr std::uint32_t log2_of(std::size_t n) noexcept {
    std::uint32_t bits = 0;
    while ((std::size_t{1} << bits) < n)
      ++bits;
    return bits;
  }

  [[nodiscard]] unsigned id_bits(table_kind kind) const noexcept {
    return (kind == table_kind::arm_stage1 ? asid16_ : vmid16_) ? 16 : 8;
  }

  [[nodiscard]] reloco::result<void> usable() const noexcept {
    return running_ ? reloco::result<void>{} : reloco::unexpected(reloco::error::not_initialized);
  }

  [[nodiscard]] reloco::result<void> identify() noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t id0, regs_.get(smmu::idr0));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t id1, regs_.get(smmu::idr1));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t id5, regs_.get(smmu::idr5));
    const std::uint32_t endian = (id0 >> 21) & 3, output = id5 & 7;
    constexpr std::uint32_t preset = 3u << 29; // Queues or tables at addresses that cannot be chosen.
    if ((id0 & (2u << 2)) == 0 || endian == 3 || (id5 & (1u << 4)) == 0 || (id1 & preset) != 0 ||
        ((id1 >> 21) & 31) < log2_of(command_entries) || ((id1 >> 16) & 31) < log2_of(event_entries))
      return reloco::unexpected(reloco::error::unsupported_operation);
    stage2_ = (id0 & 1) != 0;
    stage1_ = (id0 & 2) != 0;
    coherent_ = (id0 & (1u << 4)) != 0;
    hypervisor_ = (id0 & (1u << 9)) != 0;
    asid16_ = (id0 & (1u << 12)) != 0;
    sends_msi_ = (id0 & (1u << 13)) != 0;
    vmid16_ = (id0 & (1u << 18)) != 0;
    may_stall_ = ((id0 >> 24) & 3) == 0;
    const std::uint32_t streams = id1 & 63;
    stream_bits_ = streams < opts_.stream_bits ? streams : opts_.stream_bits;
    two_level_ = ((id0 >> 27) & 3) == 1 && stream_bits_ > 8;
    if (stream_bits_ > 16)
      return reloco::unexpected(reloco::error::invalid_argument);
    constexpr reloco::array<std::uint8_t, 6> widths{32, 36, 40, 42, 44, 48};
    // Wider ones need pages of 64 KiB or other descriptors.
    output_size_ = output < 5 ? output : 5;
    output_bits_ = widths[output_size_];
    return {};
  }

  /** What happens to accesses while translation is off. */
  [[nodiscard]] reloco::result<void> set_bypass(bool on) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, regs_.wait(smmu::gbpa, smmu::gbpa_update, 0, opts_.timeout_ms));
    RELOCO_RETURN_IF_ERROR(
        regs_.put(smmu::gbpa, (on ? v & ~smmu::gbpa_abort : v | smmu::gbpa_abort) | smmu::gbpa_update));
    const auto done = regs_.wait(smmu::gbpa, smmu::gbpa_update, 0, opts_.timeout_ms);
    return done ? reloco::result<void>{} : reloco::unexpected(done.error());
  }

  [[nodiscard]] reloco::result<void> enable(std::uint32_t what) noexcept {
    RELOCO_RETURN_IF_ERROR(regs_.put(smmu::cr0, what));
    const auto done =
        regs_.wait(smmu::cr0ack, smmu::cr0_enable | smmu::cr0_eventq | smmu::cr0_cmdq, what, opts_.timeout_ms);
    return done ? reloco::result<void>{} : reloco::unexpected(done.error());
  }

  /** Queues one command, waiting for room. */
  [[nodiscard]] reloco::result<void> command(std::uint64_t first, std::uint64_t second) noexcept {
    constexpr std::uint32_t index_and_wrap = 2 * command_entries - 1;
    RELOCO_RETURN_IF_ERROR(wait_consumed(command_entries - 1));
    const std::size_t at = (produced_ & (command_entries - 1)) * 16;
    commands_.store_le(at, first);
    commands_.store_le(at + 8, second);
    produced_ = (produced_ + 1) & index_and_wrap;
    regs_.env().barrier();
    return regs_.put(smmu::cmdq_prod, produced_);
  }

  /** Waits until all queued commands took effect. */
  [[nodiscard]] reloco::result<void> sync() noexcept {
    RELOCO_RETURN_IF_ERROR(command(smmu::cmd_sync, 0));
    // A CMD_SYNC is consumed when it is complete.
    return wait_consumed(0);
  }

  /** Waits until at most @p left commands are still in the queue. */
  [[nodiscard]] reloco::result<void> wait_consumed(std::uint32_t left) noexcept {
    const std::uint64_t start = regs_.env().now_ms();
    for (;;) {
      const bool late = regs_.env().now_ms() - start > opts_.timeout_ms;
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t consumed, regs_.get(smmu::cmdq_cons));
      if (((produced_ - consumed) & (2 * command_entries - 1)) <= left)
        return {};
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t raised, regs_.get(smmu::gerror));
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t seen, regs_.get(smmu::gerrorn));
      const bool failed = ((raised ^ seen) & 1) != 0; // CMDQ_ERR
      if (failed || late) {
        running_ = false; // Translations may be stale: only start() makes the state known again.
        return reloco::unexpected(failed ? reloco::error::io_error : reloco::error::timed_out);
      }
      regs_.env().relax();
    }
  }

  [[nodiscard]] reloco::result<void> invalidate(std::uint32_t device) noexcept {
    return command(smmu::cmd_cfgi_ste | (std::uint64_t{device} << 32), 0); // The first level's entry as well.
  }

  [[nodiscard]] reloco::result<reloco::optional<slot>> find(std::uint32_t device) const noexcept RELOCO_LIFETIMEBOUND {
    if ((device >> stream_bits_) != 0)
      return reloco::unexpected(reloco::error::out_of_range);
    if (!two_level_)
      return reloco::optional<slot>(
          slot{streams_.part(std::size_t{device} * 64, 64), contexts_.part(std::size_t{device} * 64, 64)});
    const auto head = streams_.template load_le<std::uint64_t>((device >> 8) * 8);
    if (head == 0)
      return reloco::optional<slot>{};
    const auto at = static_cast<std::size_t>((head & detail::bits<51, 6>)-dma_.bus()) + (device & 255) * 64;
    return reloco::optional<slot>(slot{dma_.part(at, 64), dma_.part(at + table_bytes, 64)});
  }

  [[nodiscard]] reloco::result<slot> find_or_make(std::uint32_t device) noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_ASSIGN_OR_RETURN(const reloco::optional<slot> known, find(device));
    if (known)
      return *known;
    const auto table = unused_.take_front(2 * table_bytes, table_bytes); // Its stream entries and their contexts.
    if (!table)
      return reloco::unexpected(reloco::error::resource_exhausted);
    regs_.env().barrier();
    const std::size_t head = (device >> 8) * 8;
    streams_.store_le(head + 4, detail::high_half(table->bus()));
    regs_.env().barrier();
    streams_.store_le(head, detail::low_half(table->bus()) | 9); // 2^8 entries
    const std::size_t at = (device & 255) * 64;
    return slot{table->part(at, 64), table->part(at + table_bytes, 64)};
  }

  /** Writes a descriptor that is not valid, the word with the @p valid bit last. */
  void write(const dma_region &to, const entry &e, std::uint64_t valid) const noexcept {
    for (std::size_t i = 1; i < 8; ++i)
      to.store_le(i * 8, i < e.size() ? e[i] : 0);
    regs_.env().barrier();
    to.store_le(0, e[0]);
    regs_.env().barrier();
    to.store_le(0, static_cast<std::uint32_t>(e[0] | valid)); // One access, on 32-bit CPUs as well.
    regs_.env().barrier();
  }

  /** Makes the entries of @p device invalid and waits until the SMMU does not use them any more. */
  [[nodiscard]] reloco::result<void> retire(std::uint32_t device, const slot &s) noexcept {
    const auto old = s.stream.template load_le<std::uint64_t>(0);
    if ((old & 1) == 0)
      return {};
    s.stream.store_le(0, std::uint32_t{0});
    regs_.env().barrier();
    RELOCO_RETURN_IF_ERROR(invalidate(device));
    return sync();
  }

  detail::registers<Env, Space> regs_;
  dma_region dma_;
  smmuv3_options opts_;
  dma_region commands_{};
  dma_region events_{};
  dma_region streams_{};  ///< The stream table, or its first level.
  dma_region contexts_{}; ///< One context descriptor per stream, if the table has one level.
  dma_region unused_{};
  std::uint32_t produced_ = 0;
  std::uint32_t consumed_ = 0;
  std::uint32_t stream_bits_ = 0;
  std::uint32_t output_size_ = 0;
  std::uint8_t output_bits_ = 0;
  bool running_ = false;
  bool two_level_ = false;
  bool stage1_ = false;
  bool stage2_ = false;
  bool coherent_ = false;
  bool hypervisor_ = false;
  bool asid16_ = false;
  bool vmid16_ = false;
  bool sends_msi_ = false;
  bool may_stall_ = false;
};

} // namespace structo::iommu
