// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file page_table.hpp
 * @brief `structo::iommu::page_table<Format, Memory>`: the page tables of an IOMMU domain, for every IOMMU here.
 *
 * `Format` is one of `arm_stage1`, `arm_stage2`, `riscv_first_stage`, `riscv_second_stage` and `vtd_second_stage`.
 * `Memory` provides the tables as `arch/page_table_memory.hpp` describes; `arch::table_arena` is one. If the IOMMU does
 * not snoop the CPU's caches (`driver.coherent()` is false), it also needs
 * @code
 *   // Writes `count` entries of a table, from entry `first` on, back from the CPU's caches to memory.
 *   void sync_entries(phys_type table, std::size_t first, std::size_t count) noexcept;
 * @endcode
 *
 * Use `iommu::map()` and `iommu::unmap()` to change tables a device may be using: they also tell the IOMMU.
 *
 * Tables that `unmap()` leaves empty are kept for the next mapping there: the IOMMU may still have them cached.
 * `clear()` and the destructor free them.
 */

#include "iommu.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/span.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>

namespace structo::iommu {

/** @brief Arm stage-1 descriptors. There is no write-only memory: `access::write` allows reads as well. */
struct arm_stage1 {
  static constexpr table_kind kind = table_kind::arm_stage1;
  static constexpr unsigned extra_root_bits = 0;
  /// `MAIR` for the attributes used here: 0 is normal write-back memory, 1 is Device-nGnRE.
  static constexpr std::uint64_t memory_attributes = 0x04FF;

  [[nodiscard]] static constexpr bool is_present(std::uint64_t e) noexcept { return (e & 1) != 0; }
  [[nodiscard]] static constexpr bool is_leaf(std::uint64_t e, unsigned level) noexcept {
    return level == 0 || (e & 2) == 0;
  }
  [[nodiscard]] static constexpr std::uint64_t address(std::uint64_t e) noexcept { return e & detail::bits<47, 12>; }
  [[nodiscard]] static constexpr std::uint64_t table(std::uint64_t phys) noexcept { return phys | 3; }
  [[nodiscard]] static constexpr std::uint64_t leaf(std::uint64_t phys, unsigned level, access allow,
                                                    bool device_memory) noexcept {
    constexpr std::uint64_t unprivileged = 1u << 6, read_only = 1u << 7, inner_shareable = 3u << 8, accessed = 1u << 10,
                            not_global = 1u << 11, never_execute = std::uint64_t{3} << 53;
    return phys | (level == 0 ? 3 : 1) | (device_memory ? 1u << 2 : 0) | unprivileged |
           (allows(allow, access::write) ? 0 : read_only) | inner_shareable | accessed | not_global | never_execute;
  }
  [[nodiscard]] static constexpr access allowed(std::uint64_t e) noexcept {
    return (e & (1u << 7)) != 0 ? access::read : access::read_write;
  }
};

/** @brief Arm stage-2 descriptors, which CPUs can use for a guest as well. Pages are not executable. */
struct arm_stage2 {
  static constexpr table_kind kind = table_kind::arm_stage2;
  static constexpr unsigned extra_root_bits = 0;

  [[nodiscard]] static constexpr bool is_present(std::uint64_t e) noexcept { return arm_stage1::is_present(e); }
  [[nodiscard]] static constexpr bool is_leaf(std::uint64_t e, unsigned level) noexcept {
    return arm_stage1::is_leaf(e, level);
  }
  [[nodiscard]] static constexpr std::uint64_t address(std::uint64_t e) noexcept { return arm_stage1::address(e); }
  [[nodiscard]] static constexpr std::uint64_t table(std::uint64_t phys) noexcept { return phys | 3; }
  [[nodiscard]] static constexpr std::uint64_t leaf(std::uint64_t phys, unsigned level, access allow,
                                                    bool device_memory) noexcept {
    constexpr std::uint64_t write_back = 0xFu << 2, device = 0x1u << 2, inner_shareable = 3u << 8, accessed = 1u << 10,
                            never_execute = std::uint64_t{1} << 54;
    return phys | (level == 0 ? 3 : 1) | (device_memory ? device : write_back) |
           (static_cast<std::uint64_t>(allow) << 6) | inner_shareable | accessed | never_execute;
  }
  [[nodiscard]] static constexpr access allowed(std::uint64_t e) noexcept { return static_cast<access>((e >> 6) & 3); }
};

/**
 * @brief RISC-V page table entries (Sv39, Sv48). There is no write-only memory: `access::write` allows reads as well.
 * Whether memory is a device's is up to the platform's attributes, not to the entry.
 */
struct riscv_first_stage {
  static constexpr table_kind kind = table_kind::riscv_first_stage;
  static constexpr unsigned extra_root_bits = 0;

  [[nodiscard]] static constexpr bool is_present(std::uint64_t e) noexcept { return (e & 1) != 0; }
  [[nodiscard]] static constexpr bool is_leaf(std::uint64_t e, unsigned) noexcept { return (e & 0xE) != 0; }
  [[nodiscard]] static constexpr std::uint64_t address(std::uint64_t e) noexcept {
    return (e & detail::bits<53, 10>) << 2;
  }
  [[nodiscard]] static constexpr std::uint64_t table(std::uint64_t phys) noexcept { return (phys >> 2) | 1; }
  [[nodiscard]] static constexpr std::uint64_t leaf(std::uint64_t phys, unsigned, access allow, bool) noexcept {
    // Valid, readable, for user mode (which devices count as), accessed and dirty: the IOMMU need not set those.
    return (phys >> 2) | 0xD3 | (allows(allow, access::write) ? 4 : 0);
  }
  [[nodiscard]] static constexpr access allowed(std::uint64_t e) noexcept {
    return (e & 4) != 0 ? access::read_write : access::read;
  }
};

/** @brief The same entries under a root of 2048 of them (Sv39x4, Sv48x4), which harts can use for a guest as well. */
struct riscv_second_stage : riscv_first_stage {
  static constexpr table_kind kind = table_kind::riscv_second_stage;
  static constexpr unsigned extra_root_bits = 2;
};

/** @brief VT-d second-stage entries. */
struct vtd_second_stage {
  static constexpr table_kind kind = table_kind::vtd_second_stage;
  static constexpr unsigned extra_root_bits = 0;

  [[nodiscard]] static constexpr bool is_present(std::uint64_t e) noexcept { return (e & 3) != 0; }
  [[nodiscard]] static constexpr bool is_leaf(std::uint64_t e, unsigned level) noexcept {
    return level == 0 || (e & (1u << 7)) != 0;
  }
  [[nodiscard]] static constexpr std::uint64_t address(std::uint64_t e) noexcept { return e & detail::bits<51, 12>; }
  [[nodiscard]] static constexpr std::uint64_t table(std::uint64_t phys) noexcept { return phys | 3; }
  [[nodiscard]] static constexpr std::uint64_t leaf(std::uint64_t phys, unsigned level, access allow, bool) noexcept {
    return phys | static_cast<std::uint64_t>(allow) | (level == 0 ? 0 : 1u << 7);
  }
  [[nodiscard]] static constexpr access allowed(std::uint64_t e) noexcept { return static_cast<access>(e & 3); }
};

/** @brief Where an address leads. */
struct translation {
  std::uint64_t phys = 0;
  std::uint64_t left = 0; ///< Bytes from here to the end of the page.
  access allowed = access::none;
};

template <typename Format, typename Memory> class RELOCO_POINTER page_table {
public:
  using phys_type = typename Memory::phys_type;
  static constexpr table_kind kind = Format::kind;

  explicit page_table(Memory &memory RELOCO_LIFETIMEBOUND) noexcept : memory_(memory) {}
  /** @brief Frees the tables. No device may be attached any more. */
  ~page_table() { release(); }

  page_table(const page_table &) = delete;
  page_table &operator=(const page_table &) = delete;

  /**
   * @brief Allocates an empty root table. @p id must differ from that of every other domain of the IOMMU and must not
   * be 0. @p shape is what `driver.shape(kind)` returned.
   */
  [[nodiscard]] reloco::result<void> try_init(const table_shape &shape, std::uint16_t id) noexcept {
    if (domain_.root != 0)
      return reloco::unexpected(reloco::error::invalid_state);
    if (id == 0 || shape.levels < 3 || shape.levels > max_levels || shape.largest_page > 2 || shape.input_bits < 32 ||
        shape.input_bits > 12 + 9 * shape.levels + Format::extra_root_bits || shape.output_bits < 32 ||
        shape.output_bits > 52)
      return reloco::unexpected(reloco::error::invalid_argument);
    shape_ = shape;
    domain_.kind = Format::kind;
    domain_.id = id;
    domain_.levels = shape.levels;
    domain_.input_bits = shape.input_bits;
    RELOCO_ASSIGN_OR_RETURN(domain_.root, allocate(shape.levels - 1u));
    return {};
  }

  /** @brief What to attach devices to. */
  [[nodiscard]] const iommu::domain &domain() const & noexcept RELOCO_LIFETIMEBOUND { return domain_; }
  [[nodiscard]] const iommu::domain &domain() const && = delete;

  /** @brief `iommu::map()` without telling the IOMMU: for tables no device uses yet. On an error nothing is mapped. */
  [[nodiscard]] reloco::result<void> map(std::uint64_t iova, std::uint64_t phys, std::uint64_t size, access allow,
                                         bool device_memory = false) noexcept {
    RELOCO_RETURN_IF_ERROR(check(iova, size));
    if (allow == access::none || phys % detail::page_size != 0 || phys >= detail::power_of_2(shape_.output_bits) ||
        size > detail::power_of_2(shape_.output_bits) - phys)
      return reloco::unexpected(reloco::error::invalid_argument);
    for (std::uint64_t done = 0; done < size;) {
      RELOCO_ASSIGN_OR_RETURN(const place at, find(iova + done));
      if (at.leaf)
        return reloco::unexpected(reloco::error::already_exists);
      done += left_in(at.level, iova + done);
    }
    for (std::uint64_t done = 0; done < size;) {
      unsigned level = shape_.largest_page;
      while (level != 0 &&
             ((((iova + done) | (phys + done)) & (span_of(level) - 1)) != 0 || size - done < span_of(level)))
        --level;
      const auto step = put(iova + done, phys + done, level, allow, device_memory);
      if (!step) {
        clear_range(iova, done);
        return reloco::unexpected(step.error());
      }
      done += *step;
    }
    return {};
  }

  /**
   * @brief `iommu::unmap()` without telling the IOMMU: for tables no device uses. `error::not_found` if part of the
   * range is not mapped, `error::invalid_argument` if it cuts through a page larger than 4 KiB; nothing is unmapped
   * then.
   */
  [[nodiscard]] reloco::result<void> unmap(std::uint64_t iova, std::uint64_t size) noexcept {
    RELOCO_RETURN_IF_ERROR(check(iova, size));
    for (std::uint64_t done = 0; done < size;) {
      RELOCO_ASSIGN_OR_RETURN(const place at, find(iova + done));
      if (!at.leaf)
        return reloco::unexpected(reloco::error::not_found);
      const std::uint64_t page = span_of(at.level);
      if (((iova + done) & (page - 1)) != 0 || size - done < page)
        return reloco::unexpected(reloco::error::invalid_argument);
      done += page;
    }
    clear_range(iova, size);
    return {};
  }

  /** @brief Where a device's access to @p iova goes, or `error::not_found`. */
  [[nodiscard]] reloco::result<translation> translate(std::uint64_t iova) noexcept {
    if (domain_.root == 0 || iova >= detail::power_of_2(shape_.input_bits))
      return reloco::unexpected(reloco::error::not_found);
    RELOCO_ASSIGN_OR_RETURN(const place at, find(iova));
    if (!at.leaf)
      return reloco::unexpected(reloco::error::not_found);
    const std::uint64_t left = left_in(at.level, iova);
    return translation{Format::address(at.entry) + (span_of(at.level) - left), left, Format::allowed(at.entry)};
  }

  /** @brief Unmaps everything and frees all tables but the root. No device may be attached. */
  void clear() noexcept {
    if (domain_.root != 0)
      free_below_root();
  }

private:
  static constexpr unsigned max_levels = 4;

  struct place {
    std::uint64_t entry = 0;
    unsigned level = 0;
    bool leaf = false;
  };

  [[nodiscard]] static constexpr std::uint64_t span_of(unsigned level) noexcept {
    return detail::power_of_2(12 + 9 * level);
  }
  [[nodiscard]] static constexpr std::uint64_t left_in(unsigned level, std::uint64_t iova) noexcept {
    return span_of(level) - (iova & (span_of(level) - 1));
  }
  [[nodiscard]] unsigned top() const noexcept { return shape_.levels - 1u; }
  [[nodiscard]] std::size_t entries(unsigned level) const noexcept {
    return std::size_t{512} << (level == top() ? Format::extra_root_bits : 0);
  }
  [[nodiscard]] std::size_t index(std::uint64_t iova, unsigned level) const noexcept {
    const std::size_t mask = entries(level) - 1;
    iova >>= 12;
    for (; level != 0; --level)
      iova >>= 9;
    return static_cast<std::size_t>(iova) & mask;
  }

  [[nodiscard]] reloco::result<void> check(std::uint64_t iova, std::uint64_t size) const noexcept {
    if (domain_.root == 0)
      return reloco::unexpected(reloco::error::not_initialized);
    const std::uint64_t end = detail::power_of_2(shape_.input_bits);
    if (size == 0 || (iova | size) % detail::page_size != 0)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (iova >= end || size > end - iova)
      return reloco::unexpected(reloco::error::out_of_range);
    return {};
  }

  [[nodiscard]] reloco::result<std::uint64_t> load(std::uint64_t table, unsigned level, std::size_t i) noexcept {
    const reloco::span<std::uint64_t> words = memory_.table(phys_type{table}, entries(level));
    if (words.size() != entries(level))
      return reloco::unexpected(reloco::error::invalid_state);
    return std::uint64_t{words[i]};
  }

  /**
   * Changes one entry the IOMMU may be reading. A 32-bit CPU writes it in two halves; the bits that make it present are
   * in the lower one, so that half is zero while the upper one changes.
   */
  void store(std::uint64_t table, unsigned level, std::size_t i, std::uint64_t value) noexcept {
    const std::size_t count = entries(level);
    {
      const reloco::span<std::uint64_t> words = memory_.table(phys_type{table}, count);
      if (words.size() != count)
        return;
      std::atomic_thread_fence(std::memory_order_release); // What the entry leads to is there before the entry.
      volatile std::uint64_t &slot = words[i];
      if constexpr (sizeof(void *) < 8) {
        slot = (value != 0 ? value : slot) & 0xFFFF'FFFF'0000'0000u;
        std::atomic_thread_fence(std::memory_order_release);
      }
      slot = value;
    }
    sync(table, i, 1);
  }

  /** The entry that decides about @p iova: a page, or a hole at the highest level that has one. */
  [[nodiscard]] reloco::result<place> find(std::uint64_t iova) noexcept {
    std::uint64_t table = domain_.root;
    for (unsigned level = top();; --level) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint64_t e, load(table, level, index(iova, level)));
      if (!Format::is_present(e))
        return place{e, level, false};
      if (Format::is_leaf(e, level))
        return place{e, level, true};
      table = Format::address(e);
    }
  }

  [[nodiscard]] reloco::result<std::uint64_t> allocate(unsigned level) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const phys_type table, memory_.try_allocate_table(entries(level)));
    if (const auto seen = load(table.value, level, 0); !seen) {
      memory_.free_table(table, entries(level));
      return reloco::unexpected(seen.error());
    }
    sync(table.value, 0, entries(level));
    return std::uint64_t{table.value};
  }

  /** Maps one page of at most @p want; returns its size. */
  [[nodiscard]] reloco::result<std::uint64_t> put(std::uint64_t iova, std::uint64_t phys, unsigned want, access allow,
                                                  bool device_memory) noexcept {
    std::uint64_t table = domain_.root;
    for (unsigned level = top();; --level) {
      const std::size_t i = index(iova, level);
      RELOCO_ASSIGN_OR_RETURN(const std::uint64_t e, load(table, level, i));
      if (Format::is_present(e)) {
        table = Format::address(e); // If the page would go here, its smaller parts go into the empty table instead.
      } else if (level <= want) {
        store(table, level, i, Format::leaf(phys, level, allow, device_memory));
        return span_of(level);
      } else {
        RELOCO_ASSIGN_OR_RETURN(const std::uint64_t below, allocate(level - 1));
        store(table, level, i, Format::table(below));
        table = below;
      }
    }
  }

  void clear_range(std::uint64_t iova, std::uint64_t size) noexcept {
    for (std::uint64_t done = 0; done < size;) {
      std::uint64_t table = domain_.root;
      for (unsigned level = top();; --level) {
        const std::size_t i = index(iova + done, level);
        const auto entry = load(table, level, i);
        if (!entry)
          return;
        const std::uint64_t e = *entry;
        if (!Format::is_present(e) || Format::is_leaf(e, level)) {
          if (Format::is_present(e))
            store(table, level, i, 0);
          done += left_in(level, iova + done);
          break;
        }
        table = Format::address(e);
      }
    }
  }

  template <typename M, typename = void> struct needs_sync : std::false_type {};
  template <typename M>
  struct needs_sync<M, std::void_t<decltype(std::declval<M &>().sync_entries(std::declval<phys_type>(), std::size_t{},
                                                                             std::size_t{}))>> : std::true_type {};

  void sync(std::uint64_t table, std::size_t first, std::size_t count) noexcept {
    if constexpr (needs_sync<Memory>::value)
      memory_.sync_entries(phys_type{table}, first, count);
    else
      (void)table, (void)first, (void)count;
  }

  void free_below_root() noexcept {
    struct step {
      std::uint64_t table = 0;
      std::size_t next = 0;
    };
    reloco::array<step, max_levels> path{};
    unsigned level = top();
    path[level].table = domain_.root;
    for (;;) {
      const std::uint64_t table = path[level].table;
      const std::size_t i = path[level].next++;
      if (i == entries(level)) {
        if (level == top())
          return;
        memory_.free_table(phys_type{table}, i);
        ++level;
        continue;
      }
      const std::uint64_t e = load(table, level, i).value_or(0);
      if (!Format::is_present(e))
        continue;
      store(table, level, i, 0);
      if (!Format::is_leaf(e, level)) {
        --level;
        path[level] = step{Format::address(e), 0};
      }
    }
  }

  void release() noexcept {
    if (domain_.root == 0)
      return;
    free_below_root();
    memory_.free_table(phys_type{domain_.root}, entries(top()));
    domain_ = {};
  }

  Memory &memory_;
  table_shape shape_{};
  iommu::domain domain_{};
};

} // namespace structo::iommu
