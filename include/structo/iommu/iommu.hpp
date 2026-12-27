// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file iommu.hpp
 * @brief What the IOMMU drivers have in common: `structo::iommu::domain`, `fault`, `map()` and `unmap()`.
 *
 * An IOMMU translates the addresses devices use, so that a device reaches only the memory it was given. A *domain* is
 * one such address space: a set of page tables and the number the IOMMU's translation cache knows it by. Devices are
 * *attached* to domains; until then their accesses are refused.
 *
 * | Driver | Hardware | Page tables |
 * |---|---|---|
 * | `iommu::smmuv3` | Arm SMMUv3, for 32- and 64-bit CPUs | `arm_stage1`, `arm_stage2` |
 * | `iommu::riscv_iommu` | RISC-V IOMMU, RV32 and RV64 | `riscv_first_stage`, `riscv_second_stage` |
 * | `iommu::vtd` | Intel VT-d, i386 and x86-64 | `vtd_second_stage` |
 *
 * All have the same calls:
 *
 * @code
 * RELOCO_RETURN_IF_ERROR(iommu.start());                     // From here on, no device reaches any memory.
 * structo::iommu::page_table<structo::iommu::arm_stage1, my_memory> table(memory);
 * RELOCO_ASSIGN_OR_RETURN(const auto shape, iommu.shape(structo::iommu::arm_stage1::kind));
 * RELOCO_RETURN_IF_ERROR(table.try_init(shape, 1));          // Domain 1; the driver's user hands out the numbers.
 * RELOCO_RETURN_IF_ERROR(structo::iommu::map(iommu, table, 0x1000'0000, buffer_phys, 65536, access::read_write));
 * RELOCO_RETURN_IF_ERROR(iommu.attach(device.where.requester_id(), table.domain()));
 * ...
 * RELOCO_RETURN_IF_ERROR(structo::iommu::unmap(iommu, table, 0x1000'0000, 65536)); // Now the buffer can be reused.
 * @endcode
 *
 * Drivers and page tables have no locks: put each in a `guarded_spin_mutex` if several CPUs use it.
 *
 * ### Env
 * What the drivers need of the kernel:
 * @code
 * struct my_env {
 *   std::uint64_t now_ms() const noexcept; // any monotonic millisecond clock
 *   // Between memory the IOMMU also uses and its registers, both ways (Arm: dsb sy; RISC-V: fence iorw, iorw;
 *   // x86: mfence).
 *   void barrier() const noexcept;
 *   void relax() const noexcept; // while polling
 * };
 * @endcode
 */

#include <structo/io_address.hpp>
#include <structo/io_space_ref.hpp>

#include <reloco/error.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>

#include <cstdint>

namespace structo::iommu {

/** @brief What a device may do with memory. */
enum class access : std::uint8_t { none = 0, read = 1, write = 2, read_write = 3 };

[[nodiscard]] constexpr bool allows(access have, access want) noexcept {
  return (static_cast<unsigned>(have) & static_cast<unsigned>(want)) == static_cast<unsigned>(want);
}

/** @brief The format of a domain's page tables, and the register they go into. */
enum class table_kind : std::uint8_t {
  arm_stage1,         ///< Like a process's.
  arm_stage2,         ///< Like a guest's; a CPU can use the same tables through `VTTBR_EL2`.
  riscv_first_stage,  ///< Like a process's (`satp`).
  riscv_second_stage, ///< Like a guest's (`hgatp`), with a 16 KiB root.
  vtd_second_stage,
};

/** @brief The shape of page tables an IOMMU can walk; `driver.shape(kind)` tells. */
struct table_shape {
  std::uint8_t levels = 0;       ///< 3 or 4.
  std::uint8_t input_bits = 0;   ///< Width of the addresses devices use.
  std::uint8_t output_bits = 0;  ///< Width of the addresses they are translated to.
  std::uint8_t largest_page = 0; ///< Level of the largest page: 0 is 4 KiB, 1 is 2 MiB, 2 is 1 GiB.
};

/**
 * @brief An address space for devices. `page_table::domain()` makes one; fill one in by hand to let devices walk
 * tables made elsewhere, such as those a hypervisor's CPUs use for a guest.
 */
struct domain {
  std::uint64_t root = 0; ///< Physical address of the root table.
  std::uint16_t id = 0;   ///< Tags the cached translations, so domains must have different ones. Not 0.
  table_kind kind{};
  std::uint8_t levels = 0;
  std::uint8_t input_bits = 0;
};

enum class fault_reason : std::uint8_t {
  device_blocked, ///< The device is attached to no domain.
  not_mapped,     ///< Nothing is mapped there. The RISC-V IOMMU says so for missing permissions, too.
  no_permission,  ///< The mapping does not allow this access. VT-d says so for unmapped addresses, too.
  other,          ///< See `fault::code`.
};

/** @brief A device's access that the IOMMU refused. */
struct fault {
  std::uint32_t device = 0;
  fault_reason reason = fault_reason::other;
  access attempted = access::none;         ///< `none` if the IOMMU does not say.
  reloco::optional<std::uint64_t> address; ///< The address the device used, if the IOMMU says.
  std::uint32_t code = 0;                  ///< The hardware's number for the reason.
};

/**
 * @brief Maps @p size bytes at @p iova, the address devices will use, to @p phys, and tells @p driver. All three must
 * be multiples of 4 KiB; larger pages are used where they fit. `error::already_exists` if part of the range is mapped.
 */
template <typename Driver, typename Table>
[[nodiscard]] reloco::result<void> map(Driver &driver, Table &table, std::uint64_t iova, std::uint64_t phys,
                                       std::uint64_t size, access allow, bool device_memory = false) noexcept {
  RELOCO_RETURN_IF_ERROR(table.map(iova, phys, size, allow, device_memory));
  return driver.mapped(table.domain(), iova, size);
}

/**
 * @brief Unmaps the @p size bytes at @p iova. Once it returns, no device reaches the memory any more, and accesses that
 * were under way are finished. If it fails with an error of the driver, assume that devices still have access.
 */
template <typename Driver, typename Table>
[[nodiscard]] reloco::result<void> unmap(Driver &driver, Table &table, std::uint64_t iova,
                                         std::uint64_t size) noexcept {
  RELOCO_RETURN_IF_ERROR(table.unmap(iova, size));
  return driver.flush(table.domain(), iova, size);
}

namespace detail {

inline constexpr std::uint64_t page_size = 4096;

/** @brief The bits `High` to `Low`. */
template <unsigned High, unsigned Low>
inline constexpr std::uint64_t bits = (~std::uint64_t{0} >> (63 - High + Low)) << Low;
/**
 * @brief `1 << n`. This and the other code here shift 64-bit words by constants only: on some 32-bit CPUs anything else
 * is a call into the compiler's library, which a freestanding kernel may not have.
 */
[[nodiscard]] constexpr std::uint64_t power_of_2(unsigned n) noexcept {
  return n < 32 ? std::uint64_t{std::uint32_t{1} << n} : std::uint64_t{std::uint32_t{1} << (n - 32)} << 32;
}
[[nodiscard]] constexpr std::uint32_t low_half(std::uint64_t v) noexcept { return static_cast<std::uint32_t>(v); }
[[nodiscard]] constexpr std::uint32_t high_half(std::uint64_t v) noexcept {
  return static_cast<std::uint32_t>(v >> 32);
}

/** @brief The pages from @p iova on, one invalidation each, or 0 if invalidating the whole domain is cheaper. */
[[nodiscard]] constexpr std::uint32_t pages_to_flush(std::uint64_t size) noexcept {
  return size > 64 * page_size ? 0 : static_cast<std::uint32_t>((size + page_size - 1) / page_size);
}

/** @brief 32-bit register accesses, which every host can make. 64-bit registers are written upper half first. */
template <typename Env, typename Space> class RELOCO_POINTER registers {
public:
  registers(io_space_ref<Space> regs RELOCO_LIFETIMEBOUND, const Env &env RELOCO_LIFETIMEBOUND) noexcept
      : regs_(regs), env_(env) {}

  [[nodiscard]] const Env &env() const noexcept { return env_; }

  [[nodiscard]] reloco::result<std::uint32_t> get(std::uint64_t reg) const noexcept {
    return regs_.read(io_address<std::uint32_t, Space>{reg});
  }
  [[nodiscard]] reloco::result<void> put(std::uint64_t reg, std::uint32_t v) const noexcept {
    return regs_.write(io_address<std::uint32_t, Space>{reg}, v);
  }
  [[nodiscard]] reloco::result<std::uint64_t> get64(std::uint64_t reg) const noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t low, get(reg));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t high, get(reg + 4));
    return (std::uint64_t{high} << 32) | low;
  }
  [[nodiscard]] reloco::result<void> put64(std::uint64_t reg, std::uint64_t v) const noexcept {
    RELOCO_RETURN_IF_ERROR(put(reg + 4, high_half(v)));
    return put(reg, low_half(v));
  }

  /** @brief Waits until the @p mask bits of @p reg are @p want; returns the register. */
  [[nodiscard]] reloco::result<std::uint32_t> wait(std::uint64_t reg, std::uint32_t mask, std::uint32_t want,
                                                   std::uint32_t timeout_ms) const noexcept {
    const std::uint64_t start = env_.now_ms();
    for (;;) {
      const bool late = env_.now_ms() - start > timeout_ms;
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t v, get(reg));
      if ((v & mask) == want)
        return v;
      if (late)
        return reloco::unexpected(reloco::error::timed_out);
      env_.relax();
    }
  }

private:
  io_space_ref<Space> regs_;
  const Env &env_;
};

} // namespace detail

} // namespace structo::iommu
