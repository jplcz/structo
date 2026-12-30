// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file topology.hpp
 * @brief Which CPUs and memory are near each other, from ACPI's `SRAT`, `SLIT` and `PPTT`.
 *
 * @code
 * RELOCO_ASSIGN_OR_RETURN(const auto srat, structo::acpi::srat::from(table));
 * auto entries = srat.entries();
 * while (const auto memory = entries.next<structo::acpi::memory_affinity>())
 *   add_memory(memory->base, memory->size, memory->node);
 * const auto node = srat.node_of(cpu);                       // one of madt.hpp
 * @endcode
 */

#include <structo/acpi/madt.hpp>
#include <structo/acpi/tables.hpp>

#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::acpi {

struct memory_affinity {
  std::uint32_t node = 0; ///< ACPI's "proximity domain": any number.
  std::uint64_t base = 0, size = 0;
  bool hot_pluggable = false; ///< It may be missing, or go away.
  bool persistent = false;

  /** @brief Entries that are not in use are left out. */
  [[nodiscard]] static reloco::optional<memory_affinity> from(const table_entry &e) noexcept {
    const auto &f = e.data;
    const std::uint32_t flags = f.u32(28);
    if (e.type != 1 || (flags & 1) == 0)
      return reloco::nullopt;
    return memory_affinity{f.u32(2), f.u64(8), f.u64(16), (flags & 2) != 0, (flags & 4) != 0};
  }
};

struct cpu_affinity {
  std::uint32_t node = 0;
  std::uint32_t id = 0; ///< x86: the APIC ID. Others: the `uid`.
  bool by_uid = false;

  [[nodiscard]] static reloco::optional<cpu_affinity> from(const table_entry &e) noexcept {
    const auto &f = e.data;
    const auto if_used = [](std::uint32_t flags, const cpu_affinity &a) noexcept {
      return (flags & 1) != 0 ? reloco::optional<cpu_affinity>(a) : reloco::nullopt;
    };
    switch (e.type) {
    case 0:
      return if_used(f.u32(4),
                     {f.u8(2) | static_cast<std::uint32_t>(f.u16(9)) << 8 | static_cast<std::uint32_t>(f.u8(11)) << 24,
                      f.u8(3), false});
    case 2:
      return if_used(f.u32(12), {f.u32(4), f.u32(8), false});
    case 3:
      return if_used(f.u32(10), {f.u32(2), f.u32(6), true});
    case 7:
      return if_used(f.u32(12), {f.u32(4), f.u32(8), true});
    default:
      return reloco::nullopt;
    }
  }
};

/** @brief `SRAT`: the NUMA node of each CPU and range of memory. */
class RELOCO_POINTER srat {
public:
  [[nodiscard]] static reloco::result<srat> from(const table &t RELOCO_LIFETIMEBOUND) noexcept {
    if (!t.is("SRAT") || t.fields().size() < 48)
      return reloco::unexpected(reloco::error::invalid_argument);
    return srat(t);
  }
  [[nodiscard]] entry_cursor entries() const noexcept { return {table_, 48, entry_layout::type8_size8}; }
  [[nodiscard]] reloco::optional<std::uint32_t> node_of(const cpu &c) const noexcept {
    entry_cursor all = entries();
    while (const auto a = all.next<cpu_affinity>())
      if (a->by_uid ? a->id == c.uid : a->id == c.hardware_id)
        return a->node;
    return reloco::nullopt;
  }

private:
  explicit srat(const table &t RELOCO_LIFETIMEBOUND) noexcept : table_(t) {}
  table table_;
};

/** @brief `SLIT`: how far the nodes are from each other. */
class RELOCO_POINTER slit {
public:
  static constexpr std::uint8_t local = 10, unreachable = 255;

  [[nodiscard]] static reloco::result<slit> from(const table &t RELOCO_LIFETIMEBOUND) noexcept {
    const auto &f = t.fields();
    const std::uint64_t n = f.u64(36);
    if (!t.is("SLIT") || f.size() < 44 || n > 0xFFFF || n * n > f.size() - 44)
      return reloco::unexpected(reloco::error::invalid_argument);
    return slit(t, static_cast<std::size_t>(n));
  }
  [[nodiscard]] std::size_t size() const noexcept { return n_; }
  /** @brief 10: the same node. 20: twice as slow. Nodes that the table does not have count as that far. */
  [[nodiscard]] std::uint8_t distance(std::uint32_t from, std::uint32_t to) const noexcept {
    if (from >= n_ || to >= n_)
      return from == to ? local : std::uint8_t{20};
    return table_.fields().u8(44 + from * n_ + to);
  }

private:
  slit(const table &t RELOCO_LIFETIMEBOUND, std::size_t n) noexcept : table_(t), n_(n) {}
  table table_;
  std::size_t n_;
};

/** @brief `PPTT`: threads, cores, clusters, packages and caches. x86 CPUs say that themselves, with CPUID. */
class RELOCO_POINTER pptt {
public:
  [[nodiscard]] static reloco::result<pptt> from(const table &t RELOCO_LIFETIMEBOUND) noexcept {
    if (!t.is("PPTT"))
      return reloco::unexpected(reloco::error::invalid_argument);
    return pptt(t);
  }

  /** @brief Numbers that CPUs of the same core, cluster or package share. They have no other meaning. */
  struct place {
    std::uint32_t core = 0;    ///< The same for the threads of a core.
    std::uint32_t cluster = 0; ///< What is above the core: the package, if there is nothing between.
    std::uint32_t package = 0;
  };
  /** @brief By the CPU's `uid`. */
  [[nodiscard]] reloco::result<place> find(std::uint32_t uid) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(std::uint32_t at, leaf(uid));
    if (is_thread(at) && parent(at) != 0)
      at = parent(at);
    place p{at, at, at};
    for (unsigned depth = 0; !is_package(at) && parent(at) != 0; ++depth) {
      if (depth == max_depth)
        return reloco::unexpected(reloco::error::io_error);
      at = parent(at);
      if (depth == 0)
        p.cluster = at;
      p.package = at;
    }
    return p;
  }

  struct cache {
    std::uint32_t id = 0; ///< The same for all CPUs that share it.
    std::uint32_t size = 0, sets = 0;
    std::uint16_t line_size = 0;
    std::uint8_t ways = 0;
    bool data = false, instructions = false;
  };
  /** @brief A CPU's cache of @p level (1, 2, ...): the one for data, or for @p instructions. */
  [[nodiscard]] reloco::result<cache> find_cache(std::uint32_t uid, unsigned level,
                                                 bool instructions = false) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(std::uint32_t at, leaf(uid));
    const auto &f = table_.fields();
    unsigned below = 0;
    for (unsigned depth = 0; at != 0 && depth <= max_depth; ++depth, at = parent(at)) {
      // Each step up may have caches of its own, each followed by those behind it.
      unsigned longest = 0;
      const std::size_t room = f.u8(std::size_t{at} + 1) > 20 ? (f.u8(std::size_t{at} + 1) - 20u) / 4 : 0;
      for (std::size_t i = 0; i < f.u32(std::size_t{at} + 16) && i < room; ++i) {
        unsigned n = 0;
        for (std::size_t c = f.u32(std::size_t{at} + 20 + i * 4); c != 0 && f.u8(c) == 1 && n < max_depth;
             c = f.u32(c + 8)) {
          ++n;
          const std::uint32_t valid = f.u32(c + 4);
          const unsigned kind = f.u8(c + 21) >> 2 & 3;
          const bool code = kind == 1 || kind == 2 || kind == 3, for_data = kind != 1;
          if (below + n == level && (instructions ? code : for_data))
            return cache{static_cast<std::uint32_t>(c),
                         (valid & 1) != 0 ? f.u32(c + 12) : 0,
                         (valid & 2) != 0 ? f.u32(c + 16) : 0,
                         f.u16(c + 22),
                         f.u8(c + 20),
                         for_data,
                         code};
        }
        longest = n > longest ? n : longest;
      }
      below += longest;
    }
    return reloco::unexpected(reloco::error::not_found);
  }

private:
  static constexpr unsigned max_depth = 16;
  explicit pptt(const table &t RELOCO_LIFETIMEBOUND) noexcept : table_(t) {}

  [[nodiscard]] reloco::result<std::uint32_t> leaf(std::uint32_t uid) const noexcept {
    entry_cursor c(table_, table::header_size, entry_layout::type8_size8);
    reloco::optional<std::uint32_t> found;
    while (const auto e = c.next()) {
      const std::uint32_t flags = e->data.u32(4);
      if (e->type != 0 || (flags & 2) == 0 || e->data.u32(12) != uid)
        continue;
      // Packages and clusters may have a uid too, which CPUs also have: a leaf is one that says so.
      if ((flags & 8) != 0)
        return static_cast<std::uint32_t>(e->offset);
      if (!found)
        found = static_cast<std::uint32_t>(e->offset);
    }
    if (!found)
      return reloco::unexpected(reloco::error::not_found);
    return *found;
  }
  /** 0 where there is none, or no node. */
  [[nodiscard]] std::uint32_t parent(std::uint32_t at) const noexcept {
    const std::uint32_t p = table_.fields().u32(std::size_t{at} + 8);
    return p >= table::header_size && p < table_.fields().size() && table_.fields().u8(p) == 0 ? p : 0;
  }
  [[nodiscard]] bool is_package(std::uint32_t at) const noexcept {
    return (table_.fields().u32(std::size_t{at} + 4) & 1) != 0;
  }
  [[nodiscard]] bool is_thread(std::uint32_t at) const noexcept {
    return (table_.fields().u32(std::size_t{at} + 4) & 4) != 0;
  }

  table table_;
};

} // namespace structo::acpi
