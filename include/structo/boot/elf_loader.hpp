// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file elf_loader.hpp
 * @brief Validating ELF loader for bootloaders and kernels: parse an ELF32/ELF64 executable of either byte order,
 * check it, copy its `PT_LOAD` segments into place (zero-filling `.bss`), and apply the `RELATIVE` relocations of a
 * position-independent image.
 *
 * The file is untrusted, so `elf_image::try_parse` checks everything the loader later relies on before returning:
 * the program header table and every segment lie inside the file; `p_filesz <= p_memsz`; alignments are powers of
 * two and consistent with the file offsets; loadable segments ascend and do not overlap, and address arithmetic
 * cannot overflow. By default (`load_policy`) it also refuses segments that are both writable and executable, an
 * entry point outside the executable segments, and `PT_INTERP` (an image needing a dynamic loader).
 *
 * @code
 * #include <structo/boot/elf_loader.hpp>
 * namespace elf = structo::boot::elf;
 *
 * elf::load_policy policy;
 * policy.machine = elf::em_aarch64;
 * auto image = elf::elf_image::try_parse(file, policy);   // file: span<const std::byte>
 * if (!image)
 *   return;
 *
 * // A fixed-address kernel: let the callback hand out the memory for each segment's physical address range.
 * auto entry = image->try_load(
 *     [](std::uint64_t address, std::uint64_t size, std::uint32_t flags) -> reloco::result<reloco::span<std::byte>> {
 *       return map_physical(address, size, flags);       // exactly `size` writable bytes, or an error
 *     },
 *     elf::load_address::physical);
 *
 * // A position-independent payload: load it into one buffer anywhere, then relocate for where it will run.
 * auto loaded = image->try_load_contiguous(buffer);         // buffer.size() >= image->memory_size()
 * auto relocs = image->try_relocate(buffer, run_address);   // run_address: where buffer[0] will execute
 * jump_to(run_address + (image->entry() - image->lowest_address()));
 * @endcode
 *
 * Relocation covers what self-contained position-independent images contain: `RELATIVE` relocations in `REL`,
 * `RELA` and `RELR` form for x86-64, AArch64, RISC-V, 32-bit Arm and i386. Anything needing symbol lookup is refused
 * with `unsupported_operation`.
 */

#include <cstddef>
#include <cstdint>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/span.hpp>
#include <structo/detail/boot_bytes.hpp>
#include <type_traits>

namespace structo::boot::elf {

/** @name ELF constants used by the loader */
///@{
inline constexpr std::uint16_t et_exec = 2;
inline constexpr std::uint16_t et_dyn = 3;
inline constexpr std::uint16_t em_386 = 3;
inline constexpr std::uint16_t em_arm = 40;
inline constexpr std::uint16_t em_x86_64 = 62;
inline constexpr std::uint16_t em_aarch64 = 183;
inline constexpr std::uint16_t em_riscv = 243;
inline constexpr std::uint32_t pt_load = 1;
inline constexpr std::uint32_t pt_dynamic = 2;
inline constexpr std::uint32_t pt_interp = 3;
inline constexpr std::uint32_t pf_x = 1;
inline constexpr std::uint32_t pf_w = 2;
inline constexpr std::uint32_t pf_r = 4;
///@}

/** @brief Which program header address places a segment. */
enum class load_address : std::uint8_t {
  virtual_address, ///< `p_vaddr` (+ bias): where the code runs.
  physical,        ///< `p_paddr` (+ bias): where a kernel expects to be loaded before enabling its MMU.
};

/** @brief What `try_parse` accepts beyond a well-formed file. */
struct load_policy {
  std::uint16_t machine{0};                         ///< Required `e_machine`; 0 accepts any.
  bool allow_writable_executable{false};            ///< Accept `PF_W|PF_X` segments.
  bool allow_entry_outside_text{false};             ///< Accept an entry point outside every executable segment.
  bool allow_interpreter{false};                    ///< Accept `PT_INTERP` (the caller provides the dynamic loader).
  std::uint64_t max_memory_size{~std::uint64_t{0}}; ///< Upper bound on `memory_size()`.
};

/** @brief One program header, widened to 64 bits. */
struct segment {
  std::uint32_t type{0};
  std::uint32_t flags{0};
  std::uint64_t offset{0};
  std::uint64_t vaddr{0};
  std::uint64_t paddr{0};
  std::uint64_t file_size{0};
  std::uint64_t mem_size{0};
  std::uint64_t align{0};

  [[nodiscard]] constexpr bool readable() const noexcept { return (flags & pf_r) != 0; }
  [[nodiscard]] constexpr bool writable() const noexcept { return (flags & pf_w) != 0; }
  [[nodiscard]] constexpr bool executable() const noexcept { return (flags & pf_x) != 0; }
};

/** @brief What `try_relocate` did. */
struct relocation_stats {
  std::size_t applied{0};
  std::size_t skipped_none{0}; ///< `R_*_NONE` entries.
};

namespace detail {

/** @brief Bounds-checked field reads in the file's byte order. */
struct elf_reader {
  reloco::span<const std::byte> bytes;
  bool big_endian{false};

  template <typename T> [[nodiscard]] reloco::result<T> read(std::uint64_t offset) const noexcept {
    if (offset > bytes.size()) {
      return reloco::unexpected(reloco::error::out_of_bounds);
    }
    return big_endian ? structo::boot::detail::read_be_at<T>(bytes, static_cast<std::size_t>(offset))
                      : structo::boot::detail::read_le_at<T>(bytes, static_cast<std::size_t>(offset));
  }
};

[[nodiscard]] constexpr bool add_overflows(std::uint64_t a, std::uint64_t b) noexcept { return a + b < a; }
[[nodiscard]] constexpr bool is_power_of_two(std::uint64_t v) noexcept { return v != 0 && (v & (v - 1)) == 0; }

/** @brief Reads (and in `write_word`, writes) a word of the image's size and byte order inside @p memory. */
template <typename T>
[[nodiscard]] reloco::result<T> read_word(reloco::span<const std::byte> memory, std::uint64_t offset,
                                          bool big_endian) noexcept {
  if (offset > memory.size()) {
    return reloco::unexpected(reloco::error::out_of_bounds);
  }
  return big_endian ? structo::boot::detail::read_be_at<T>(memory, static_cast<std::size_t>(offset))
                    : structo::boot::detail::read_le_at<T>(memory, static_cast<std::size_t>(offset));
}

template <typename T>
[[nodiscard]] reloco::result<void> write_word(reloco::span<std::byte> memory, std::uint64_t offset, T value,
                                              bool big_endian) noexcept {
  if (offset > memory.size()) {
    return reloco::unexpected(reloco::error::out_of_bounds);
  }
  return big_endian ? structo::boot::detail::write_be_at<T>(memory, static_cast<std::size_t>(offset), value)
                    : structo::boot::detail::write_le_at<T>(memory, static_cast<std::size_t>(offset), value);
}

} // namespace detail

/** @brief A parsed, validated ELF executable over caller-owned bytes (which must outlive it). */
class elf_image {
public:
  /** @brief Parses and validates @p file. Errors: `out_of_bounds` (truncated or out-of-file ranges),
   * `invalid_argument` (not ELF, inconsistent or policy-violating), `unsupported_operation` (not an executable or
   * shared object, wrong machine, ELF version), `integer_overflow` (address arithmetic). */
  [[nodiscard]] static reloco::result<elf_image> try_parse(reloco::span<const std::byte> file RELOCO_LIFETIMEBOUND,
                                                           const load_policy &policy = {}) noexcept {
    elf_image img;
    img.file_ = file;
    if (file.size() < 16) {
      return reloco::unexpected(reloco::error::out_of_bounds);
    }
    if (file[0] != std::byte{0x7F} || file[1] != std::byte{'E'} || file[2] != std::byte{'L'} ||
        file[3] != std::byte{'F'}) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    const auto cls = std::to_integer<unsigned>(file[4]);
    const auto data = std::to_integer<unsigned>(file[5]);
    if ((cls != 1 && cls != 2) || (data != 1 && data != 2)) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    if (std::to_integer<unsigned>(file[6]) != 1) {
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
    img.is64_ = cls == 2;
    img.reader_ = detail::elf_reader{file, data == 2};

    auto type = img.reader_.read<std::uint16_t>(16);
    auto machine = img.reader_.read<std::uint16_t>(18);
    auto version = img.reader_.read<std::uint32_t>(20);
    if (!type || !machine || !version) {
      return reloco::unexpected(reloco::error::out_of_bounds);
    }
    if ((*type != et_exec && *type != et_dyn) || *version != 1) {
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
    if (policy.machine != 0 && *machine != policy.machine) {
      return reloco::unexpected(reloco::error::unsupported_operation);
    }
    img.type_ = *type;
    img.machine_ = *machine;

    std::uint64_t entry = 0;
    std::uint64_t phoff = 0;
    std::uint16_t phentsize = 0;
    std::uint16_t phnum = 0;
    if (img.is64_) {
      auto e = img.reader_.read<std::uint64_t>(24);
      auto o = img.reader_.read<std::uint64_t>(32);
      auto es = img.reader_.read<std::uint16_t>(54);
      auto n = img.reader_.read<std::uint16_t>(56);
      if (!e || !o || !es || !n) {
        return reloco::unexpected(reloco::error::out_of_bounds);
      }
      entry = *e;
      phoff = *o;
      phentsize = *es;
      phnum = *n;
      if (phentsize != 56) {
        return reloco::unexpected(reloco::error::invalid_argument);
      }
    } else {
      auto e = img.reader_.read<std::uint32_t>(24);
      auto o = img.reader_.read<std::uint32_t>(28);
      auto es = img.reader_.read<std::uint16_t>(42);
      auto n = img.reader_.read<std::uint16_t>(44);
      if (!e || !o || !es || !n) {
        return reloco::unexpected(reloco::error::out_of_bounds);
      }
      entry = *e;
      phoff = *o;
      phentsize = *es;
      phnum = *n;
      if (phentsize != 32) {
        return reloco::unexpected(reloco::error::invalid_argument);
      }
    }
    if (phnum == 0 || phnum == 0xFFFF) { // 0xFFFF (PN_XNUM) means the count lives in section 0: not supported
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    const std::uint64_t table_size = std::uint64_t{phnum} * phentsize;
    if (detail::add_overflows(phoff, table_size) || phoff + table_size > file.size()) {
      return reloco::unexpected(reloco::error::out_of_bounds);
    }
    img.entry_ = entry;
    img.phoff_ = phoff;
    img.phnum_ = phnum;

    // Validate every segment and the loadable layout.
    const std::uint64_t address_limit = img.is64_ ? ~std::uint64_t{0} : 0xFFFFFFFFULL;
    bool any_load = false;
    bool entry_in_text = false;
    std::uint64_t previous_end = 0;
    for (std::size_t i = 0; i < phnum; ++i) {
      auto seg = img.program_header(i);
      if (!seg) {
        return reloco::unexpected(seg.error());
      }
      if (seg->type == pt_interp) {
        if (!policy.allow_interpreter) {
          return reloco::unexpected(reloco::error::unsupported_operation);
        }
        img.has_interpreter_ = true;
      }
      if (seg->type == pt_dynamic) {
        img.dynamic_ = *seg;
        img.has_dynamic_ = true;
      }
      if (seg->type != pt_load) {
        continue;
      }
      if (seg->file_size > seg->mem_size || detail::add_overflows(seg->offset, seg->file_size) ||
          seg->offset + seg->file_size > file.size()) {
        return reloco::unexpected(reloco::error::out_of_bounds);
      }
      if (detail::add_overflows(seg->vaddr, seg->mem_size) || seg->vaddr + seg->mem_size > address_limit ||
          detail::add_overflows(seg->paddr, seg->mem_size) || seg->paddr + seg->mem_size > address_limit) {
        return reloco::unexpected(reloco::error::integer_overflow);
      }
      if (seg->align > 1 &&
          (!detail::is_power_of_two(seg->align) || (seg->vaddr % seg->align) != (seg->offset % seg->align))) {
        return reloco::unexpected(reloco::error::invalid_argument);
      }
      if (seg->writable() && seg->executable() && !policy.allow_writable_executable) {
        return reloco::unexpected(reloco::error::invalid_argument);
      }
      if (any_load && seg->vaddr < previous_end) { // ELF requires ascending p_vaddr; overlap would clobber data
        return reloco::unexpected(reloco::error::invalid_argument);
      }
      if (!any_load) {
        img.lowest_ = seg->vaddr;
      }
      any_load = true;
      previous_end = seg->vaddr + seg->mem_size;
      img.highest_ = previous_end;
      if (seg->executable() && entry >= seg->vaddr && entry < seg->vaddr + seg->mem_size) {
        entry_in_text = true;
      }
    }
    if (!any_load) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    if (!entry_in_text && !policy.allow_entry_outside_text) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    if (img.memory_size() > policy.max_memory_size) {
      return reloco::unexpected(reloco::error::capacity_exceeded);
    }
    return img;
  }

  [[nodiscard]] bool is_64bit() const noexcept { return is64_; }
  [[nodiscard]] bool big_endian() const noexcept { return reader_.big_endian; }
  [[nodiscard]] std::uint16_t type() const noexcept { return type_; }
  [[nodiscard]] std::uint16_t machine() const noexcept { return machine_; }
  [[nodiscard]] bool position_independent() const noexcept { return type_ == et_dyn; }
  [[nodiscard]] bool has_interpreter() const noexcept { return has_interpreter_; }
  /** @brief `e_entry`, unrelocated. */
  [[nodiscard]] std::uint64_t entry() const noexcept { return entry_; }
  /** @brief Lowest `p_vaddr` of the loadable segments. */
  [[nodiscard]] std::uint64_t lowest_address() const noexcept { return lowest_; }
  /** @brief Bytes from the lowest loadable address to the end of the highest segment. */
  [[nodiscard]] std::uint64_t memory_size() const noexcept { return highest_ - lowest_; }
  [[nodiscard]] std::size_t segment_count() const noexcept { return phnum_; }

  /** @brief Program header @p index (any type). */
  [[nodiscard]] reloco::result<segment> program_header(std::size_t index) const noexcept {
    if (index >= phnum_) {
      return reloco::unexpected(reloco::error::out_of_bounds);
    }
    segment s;
    if (is64_) {
      const std::uint64_t at = phoff_ + std::uint64_t{index} * 56;
      auto type = reader_.read<std::uint32_t>(at);
      auto flags = reader_.read<std::uint32_t>(at + 4);
      auto offset = reader_.read<std::uint64_t>(at + 8);
      auto vaddr = reader_.read<std::uint64_t>(at + 16);
      auto paddr = reader_.read<std::uint64_t>(at + 24);
      auto filesz = reader_.read<std::uint64_t>(at + 32);
      auto memsz = reader_.read<std::uint64_t>(at + 40);
      auto align = reader_.read<std::uint64_t>(at + 48);
      if (!type || !flags || !offset || !vaddr || !paddr || !filesz || !memsz || !align) {
        return reloco::unexpected(reloco::error::out_of_bounds);
      }
      s = segment{*type, *flags, *offset, *vaddr, *paddr, *filesz, *memsz, *align};
    } else {
      const std::uint64_t at = phoff_ + std::uint64_t{index} * 32;
      auto type = reader_.read<std::uint32_t>(at);
      auto offset = reader_.read<std::uint32_t>(at + 4);
      auto vaddr = reader_.read<std::uint32_t>(at + 8);
      auto paddr = reader_.read<std::uint32_t>(at + 12);
      auto filesz = reader_.read<std::uint32_t>(at + 16);
      auto memsz = reader_.read<std::uint32_t>(at + 20);
      auto flags = reader_.read<std::uint32_t>(at + 24);
      auto align = reader_.read<std::uint32_t>(at + 28);
      if (!type || !flags || !offset || !vaddr || !paddr || !filesz || !memsz || !align) {
        return reloco::unexpected(reloco::error::out_of_bounds);
      }
      s = segment{*type, *flags, *offset, *vaddr, *paddr, *filesz, *memsz, *align};
    }
    return s;
  }

  /** @brief The file bytes of @p s (`p_filesz` bytes; validated for `PT_LOAD` segments by `try_parse`). */
  [[nodiscard]] reloco::result<reloco::span<const std::byte>> segment_bytes(const segment &s) const noexcept {
    return file_.try_subspan(static_cast<std::size_t>(s.offset), static_cast<std::size_t>(s.file_size));
  }

  /**
   * @brief Loads each `PT_LOAD` segment through @p map and returns the entry point plus @p bias.
   *
   * `map(address, size, flags)` returns `reloco::result<reloco::span<std::byte>>`: exactly `size` writable bytes
   * standing for `[address, address + size)`, where address is the segment's `p_vaddr` or `p_paddr` (per @p where)
   * plus @p bias. The loader copies `p_filesz` bytes and zero-fills the rest up to `p_memsz`.
   */
  template <typename Map>
  [[nodiscard]] reloco::result<std::uint64_t> try_load(Map &&map, load_address where = load_address::virtual_address,
                                                       std::uint64_t bias = 0) const noexcept {
    for (std::size_t i = 0; i < phnum_; ++i) {
      auto seg = program_header(i);
      if (!seg) {
        return reloco::unexpected(seg.error());
      }
      if (seg->type != pt_load || seg->mem_size == 0) {
        continue;
      }
      const std::uint64_t base = (where == load_address::physical ? seg->paddr : seg->vaddr) + bias;
      reloco::result<reloco::span<std::byte>> dest = map(base, seg->mem_size, seg->flags);
      if (!dest) {
        return reloco::unexpected(dest.error());
      }
      if (dest->size() != seg->mem_size) {
        return reloco::unexpected(reloco::error::invalid_argument);
      }
      auto copied = copy_segment(*seg, *dest);
      if (!copied) {
        return reloco::unexpected(copied.error());
      }
    }
    return entry_ + bias;
  }

  /**
   * @brief Loads all segments into @p memory, which stands for `[lowest_address(), lowest_address() +
   * memory_size())`; gaps between segments are zeroed. Returns the entry point's offset into @p memory.
   */
  [[nodiscard]] reloco::result<std::uint64_t> try_load_contiguous(reloco::span<std::byte> memory) const noexcept {
    if (memory.size() < memory_size()) {
      return reloco::unexpected(reloco::error::out_of_bounds);
    }
    for (std::byte &b : memory.first(static_cast<std::size_t>(memory_size()))) {
      b = std::byte{0};
    }
    auto entry = try_load([this, memory](std::uint64_t address, std::uint64_t size,
                                         std::uint32_t) noexcept -> reloco::result<reloco::span<std::byte>> {
      return memory.try_subspan(static_cast<std::size_t>(address - lowest_), static_cast<std::size_t>(size));
    });
    if (!entry) {
      return reloco::unexpected(entry.error());
    }
    return *entry - lowest_;
  }

  /**
   * @brief Applies the image's `RELATIVE` relocations to an image loaded with `try_load_contiguous` into @p memory,
   * for running with @p memory's first byte at address @p run_address. Refuses (`unsupported_operation`) any other
   * relocation type; `out_of_bounds` for a relocation or table outside the image.
   */
  [[nodiscard]] reloco::result<relocation_stats> try_relocate(reloco::span<std::byte> memory,
                                                              std::uint64_t run_address) const noexcept {
    relocation_stats stats;
    if (!has_dynamic_) {
      return stats;
    }
    const std::uint64_t bias = run_address - lowest_;
    const std::size_t word = is64_ ? 8 : 4;
    const std::size_t dyn_entry = is64_ ? 16 : 8;
    std::uint64_t rela = 0, relasz = 0, relaent = 0, rel = 0, relsz = 0, relent = 0, relr = 0, relrsz = 0, relrent = 0;
    bool have_rela = false, have_rel = false, have_relr = false;
    if (dynamic_.vaddr < lowest_ || dynamic_.vaddr - lowest_ > memory.size()) {
      return reloco::unexpected(reloco::error::out_of_bounds);
    }
    const std::uint64_t dyn_base = dynamic_.vaddr - lowest_;
    for (std::uint64_t at = 0; at + dyn_entry <= dynamic_.mem_size; at += dyn_entry) {
      auto tag = read_word_at(memory, dyn_base + at);
      auto value = read_word_at(memory, dyn_base + at + word);
      if (!tag || !value) {
        return reloco::unexpected(reloco::error::out_of_bounds);
      }
      switch (*tag) {
      case 0: // DT_NULL
        at = dynamic_.mem_size;
        break;
      case 7: // DT_RELA
        rela = *value;
        have_rela = true;
        break;
      case 8: // DT_RELASZ
        relasz = *value;
        break;
      case 9: // DT_RELAENT
        relaent = *value;
        break;
      case 17: // DT_REL
        rel = *value;
        have_rel = true;
        break;
      case 18: // DT_RELSZ
        relsz = *value;
        break;
      case 19: // DT_RELENT
        relent = *value;
        break;
      case 35: // DT_RELRSZ
        relrsz = *value;
        break;
      case 36: // DT_RELR
        relr = *value;
        have_relr = true;
        break;
      case 37: // DT_RELRENT
        relrent = *value;
        break;
      case 23: // DT_JMPREL: PLT relocations need symbols
        if (*value != 0) {
          auto pltrelsz = find_dynamic(memory, dyn_base, 2); // DT_PLTRELSZ
          if (!pltrelsz || *pltrelsz != 0) {
            return reloco::unexpected(reloco::error::unsupported_operation);
          }
        }
        break;
      default:
        break;
      }
    }
    if (have_rela && relasz != 0) {
      const std::uint64_t entsize = is64_ ? 24 : 12;
      if (relaent != 0 && relaent != entsize) {
        return reloco::unexpected(reloco::error::invalid_argument);
      }
      auto r = apply_rel_table(memory, rela, relasz, entsize, true, bias, stats);
      if (!r) {
        return reloco::unexpected(r.error());
      }
    }
    if (have_rel && relsz != 0) {
      const std::uint64_t entsize = is64_ ? 16 : 8;
      if (relent != 0 && relent != entsize) {
        return reloco::unexpected(reloco::error::invalid_argument);
      }
      auto r = apply_rel_table(memory, rel, relsz, entsize, false, bias, stats);
      if (!r) {
        return reloco::unexpected(r.error());
      }
    }
    if (have_relr && relrsz != 0) {
      if (relrent != 0 && relrent != word) {
        return reloco::unexpected(reloco::error::invalid_argument);
      }
      auto r = apply_relr(memory, relr, relrsz, bias, stats);
      if (!r) {
        return reloco::unexpected(r.error());
      }
    }
    return stats;
  }

private:
  elf_image() noexcept = default;

  [[nodiscard]] reloco::result<void> copy_segment(const segment &seg, reloco::span<std::byte> dest) const noexcept {
    auto src = segment_bytes(seg);
    if (!src) {
      return reloco::unexpected(src.error());
    }
    for (std::size_t i = 0; i < src->size(); ++i) {
      dest[i] = (*src)[i];
    }
    for (std::size_t i = src->size(); i < dest.size(); ++i) {
      dest[i] = std::byte{0};
    }
    return {};
  }

  [[nodiscard]] reloco::result<std::uint64_t> read_word_at(reloco::span<const std::byte> memory,
                                                           std::uint64_t offset) const noexcept {
    if (is64_) {
      return detail::read_word<std::uint64_t>(memory, offset, reader_.big_endian);
    }
    auto v = detail::read_word<std::uint32_t>(memory, offset, reader_.big_endian);
    if (!v) {
      return reloco::unexpected(v.error());
    }
    return std::uint64_t{*v};
  }

  [[nodiscard]] reloco::result<void> write_word_at(reloco::span<std::byte> memory, std::uint64_t offset,
                                                   std::uint64_t value) const noexcept {
    if (is64_) {
      return detail::write_word<std::uint64_t>(memory, offset, value, reader_.big_endian);
    }
    return detail::write_word<std::uint32_t>(memory, offset, static_cast<std::uint32_t>(value), reader_.big_endian);
  }

  [[nodiscard]] reloco::result<std::uint64_t> find_dynamic(reloco::span<const std::byte> memory, std::uint64_t dyn_base,
                                                           std::uint64_t wanted) const noexcept {
    const std::size_t word = is64_ ? 8 : 4;
    for (std::uint64_t at = 0; at + 2 * word <= dynamic_.mem_size; at += 2 * word) {
      auto tag = read_word_at(memory, dyn_base + at);
      if (!tag || *tag == 0) {
        break;
      }
      if (*tag == wanted) {
        return read_word_at(memory, dyn_base + at + word);
      }
    }
    return reloco::unexpected(reloco::error::not_found);
  }

  /** @brief The relocation type of an `r_info` and whether it is NONE or RELATIVE on this machine. */
  enum class reloc_kind : std::uint8_t { none, relative, other };

  [[nodiscard]] reloc_kind classify(std::uint64_t info) const noexcept {
    const std::uint32_t type =
        is64_ ? static_cast<std::uint32_t>(info & 0xFFFFFFFFU) : static_cast<std::uint32_t>(info & 0xFFU);
    switch (machine_) {
    case em_x86_64:
      return type == 0 ? reloc_kind::none : type == 8 ? reloc_kind::relative : reloc_kind::other;
    case em_aarch64:
      return type == 0 || type == 256 ? reloc_kind::none : type == 1027 ? reloc_kind::relative : reloc_kind::other;
    case em_riscv:
      return type == 0 ? reloc_kind::none : type == 3 ? reloc_kind::relative : reloc_kind::other;
    case em_arm:
      return type == 0 ? reloc_kind::none : type == 23 ? reloc_kind::relative : reloc_kind::other;
    case em_386:
      return type == 0 ? reloc_kind::none : type == 8 ? reloc_kind::relative : reloc_kind::other;
    default:
      return reloc_kind::other;
    }
  }

  /** @brief Offset into the contiguous image of run-time-independent address @p vaddr. */
  [[nodiscard]] reloco::result<std::uint64_t> image_offset(std::uint64_t vaddr, std::uint64_t size,
                                                           std::size_t memory_size) const noexcept {
    if (vaddr < lowest_ || vaddr - lowest_ > memory_size || size > memory_size - (vaddr - lowest_)) {
      return reloco::unexpected(reloco::error::out_of_bounds);
    }
    return vaddr - lowest_;
  }

  [[nodiscard]] reloco::result<void> apply_rel_table(reloco::span<std::byte> memory, std::uint64_t table,
                                                     std::uint64_t table_size, std::uint64_t entsize, bool with_addend,
                                                     std::uint64_t bias, relocation_stats &stats) const noexcept {
    const std::size_t word = is64_ ? 8 : 4;
    auto base = image_offset(table, table_size, memory.size());
    if (!base) {
      return reloco::unexpected(base.error());
    }
    for (std::uint64_t at = 0; at + entsize <= table_size; at += entsize) {
      auto r_offset = read_word_at(memory, *base + at);
      auto r_info = read_word_at(memory, *base + at + word);
      if (!r_offset || !r_info) {
        return reloco::unexpected(reloco::error::out_of_bounds);
      }
      const reloc_kind kind = classify(*r_info);
      if (kind == reloc_kind::none) {
        ++stats.skipped_none;
        continue;
      }
      if (kind != reloc_kind::relative) {
        return reloco::unexpected(reloco::error::unsupported_operation);
      }
      auto target = image_offset(*r_offset, word, memory.size());
      if (!target) {
        return reloco::unexpected(target.error());
      }
      std::uint64_t value = 0;
      if (with_addend) {
        auto addend = read_word_at(memory, *base + at + 2 * word);
        if (!addend) {
          return reloco::unexpected(addend.error());
        }
        value = bias + *addend;
      } else {
        auto implicit = read_word_at(memory, *target);
        if (!implicit) {
          return reloco::unexpected(implicit.error());
        }
        value = bias + *implicit;
      }
      auto w = write_word_at(memory, *target, value);
      if (!w) {
        return reloco::unexpected(w.error());
      }
      ++stats.applied;
    }
    return {};
  }

  /** @brief `DT_RELR`: even words are addresses to relocate, odd words bitmaps of the next 31/63 words. */
  [[nodiscard]] reloco::result<void> apply_relr(reloco::span<std::byte> memory, std::uint64_t table,
                                                std::uint64_t table_size, std::uint64_t bias,
                                                relocation_stats &stats) const noexcept {
    const std::size_t word = is64_ ? 8 : 4;
    const unsigned bits = is64_ ? 64U : 32U;
    auto base = image_offset(table, table_size, memory.size());
    if (!base) {
      return reloco::unexpected(base.error());
    }
    const auto relocate_at = [&](std::uint64_t vaddr) noexcept -> reloco::result<void> {
      auto target = image_offset(vaddr, word, memory.size());
      if (!target) {
        return reloco::unexpected(target.error());
      }
      auto v = read_word_at(memory, *target);
      if (!v) {
        return reloco::unexpected(v.error());
      }
      ++stats.applied;
      return write_word_at(memory, *target, *v + bias);
    };
    std::uint64_t next = 0;
    bool have_next = false;
    for (std::uint64_t at = 0; at + word <= table_size; at += word) {
      auto entry = read_word_at(memory, *base + at);
      if (!entry) {
        return reloco::unexpected(entry.error());
      }
      if ((*entry & 1U) == 0) {
        auto r = relocate_at(*entry);
        if (!r) {
          return r;
        }
        next = *entry + word;
        have_next = true;
        continue;
      }
      if (!have_next) {
        return reloco::unexpected(reloco::error::invalid_argument); // a bitmap needs a preceding address
      }
      std::uint64_t bitmap = *entry >> 1;
      for (unsigned i = 0; bitmap != 0; ++i, bitmap >>= 1) {
        if ((bitmap & 1U) != 0) {
          auto r = relocate_at(next + std::uint64_t{i} * word);
          if (!r) {
            return r;
          }
        }
      }
      next += std::uint64_t{bits - 1} * word;
    }
    return {};
  }

  reloco::span<const std::byte> file_{};
  detail::elf_reader reader_{};
  bool is64_{false};
  bool has_dynamic_{false};
  bool has_interpreter_{false};
  std::uint16_t type_{0};
  std::uint16_t machine_{0};
  std::uint64_t entry_{0};
  std::uint64_t phoff_{0};
  std::size_t phnum_{0};
  std::uint64_t lowest_{0};
  std::uint64_t highest_{0};
  segment dynamic_{};
};

} // namespace structo::boot::elf
