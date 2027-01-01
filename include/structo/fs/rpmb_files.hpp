// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file rpmb_files.hpp
 * @brief `structo::fs::rpmb_files`: encrypted files in the replay-protected memory of an eMMC or a UFS device.
 *
 * @code
 * structo::hw::rpmb<Port, my_keys> rpmb(port, keys);                // hw/rpmb.hpp
 * structo::fs::rpmb_aead_cipher<reloco::aes_256_gcm> cipher(secret); // fs/rpmb_file_cipher.hpp, or your own
 * static structo::fs::rpmb_files_memory<16384, 256> memory;         // for 4 MiB and 256 files
 *
 * const structo::fs::rpmb_volume<decltype(rpmb)> volume(rpmb, {0, 16384}); // blocks of 256 bytes
 * structo::fs::rpmb_files files(volume, cipher, memory.space());
 * auto ok = files.mount();                                          // not_found: nothing was ever there
 * if (!ok && ok.error() == reloco::error::not_found)
 *   ok = files.format(random_id, 256);                              // 16 random bytes, and room for 256 files
 *
 * RELOCO_RETURN_IF_ERROR(files.put("wifi.key", key));               // all of it, or what was there before
 * RELOCO_ASSIGN_OR_RETURN(const std::size_t size, files.get("wifi.key", out));
 * RELOCO_RETURN_IF_ERROR(files.write("log", 1000, line));
 * RELOCO_RETURN_IF_ERROR(files.rename("new", "old"));
 *
 * RELOCO_ASSIGN_OR_RETURN(auto both, files.begin());                // several files: all of it, or nothing
 * RELOCO_RETURN_IF_ERROR(both.put("user", user));
 * RELOCO_RETURN_IF_ERROR(both.put("password", password));
 * RELOCO_RETURN_IF_ERROR(both.commit());
 * @endcode
 *
 * Who has the device in their hands cannot read the files, change them, or bring back an older state. They can only
 * destroy them, and see how many there are, about how large they are, and when they change. Names have 1 to 64 bytes;
 * there are no directories.
 *
 * - **Every change is done or not done**, also when the power goes in the middle, and it is done when the call returns
 *   without an error. After an error of the device, either may be true: the next call finds out, for which it mounts
 *   again.
 * - **A file that fits into a record together with its name (228 bytes) costs one write**; others one for each piece
 *   of their data, and one more. A piece is what the device writes at once, mostly 256 bytes or 8 KiB.
 * - **Mounting writes once**, or an attacker could bring in a write that was kept from before.
 * - The device takes 2^32 writes (`writes_left`). After that, files can still be read.
 *
 * **Keys**: that of the RPMB says who may write; that of the cipher, who may read. The cipher is given the volume's
 * random `id`, for a key that no other volume has. It needs these two functions:
 *
 * @code
 * struct my_cipher {
 *   reloco::result<void> begin(reloco::span<const std::byte> id) noexcept; // 16 bytes: derive the key from a secret
 *   // Encrypts or decrypts, which is the same: a stream cipher, such as AES-256-CTR or ChaCha20. At most 256 bytes.
 *   reloco::result<void> crypt(const reloco::array<std::byte, 12> &nonce, reloco::span<std::byte> data) noexcept;
 * };
 * @endcode
 *
 * **Several regions** of a UFS device, up to 4, make one volume: `volume.add(other, {0, 65536})`. Each must have its
 * own key, as a request does not say which region it is for.
 *
 * `fs/rpmb_filesystem.hpp` has the files behind a `filesystem_ref`, as those of other filesystems.
 *
 * Other things in the same RPMB, such as `boot::rpmb_rollback_counter`, keep their own blocks outside of the volume.
 * One thread at a time. Everything is in the memory that you give; the format is in `docs/design/rpmb_files.md`.
 *
 * Errors, besides those of the device: `security_violation` from `mount` if the cipher has another key; `bad_message`
 * if what is there makes no sense, and then nothing is changed; `no_space`; `capacity_exceeded` if the memory or the
 * buffer is too small; `busy` while a `transaction` is open.
 */

#include <reloco/array.hpp>
#include <reloco/detail/compat.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace structo::fs {

/** @brief The blocks of an RPMB region that belong to a volume. */
struct rpmb_range {
  std::uint32_t first = 0;
  std::uint32_t count = 0;
};

/** @brief Where a volume is: one region of the RPMB, or up to four of a UFS device. */
template <typename Rpmb> class RELOCO_POINTER rpmb_volume {
public:
  static constexpr std::size_t max_regions = 4;

  rpmb_volume(Rpmb &rpmb RELOCO_LIFETIMEBOUND, rpmb_range range) noexcept {
    regions_[0] = reloco::optional<Rpmb &>(rpmb);
    at_[0] = range;
  }
  /** @brief One more region. `capacity_exceeded` after the fourth. */
  [[nodiscard]] reloco::result<void> add(Rpmb &rpmb RELOCO_LIFETIME_CAPTURE_BY_THIS, rpmb_range range) noexcept {
    if (count_ == max_regions)
      return reloco::unexpected(reloco::error::capacity_exceeded);
    regions_[count_] = reloco::optional<Rpmb &>(rpmb);
    at_[count_] = range;
    ++count_;
    return {};
  }

  [[nodiscard]] std::size_t regions() const noexcept { return count_; }
  [[nodiscard]] rpmb_range range(std::size_t region) const noexcept { return at_[region]; }
  [[nodiscard]] Rpmb &device(std::size_t region) noexcept RELOCO_LIFETIMEBOUND { return *regions_[region]; }

private:
  reloco::array<reloco::optional<Rpmb &>, max_regions> regions_{};
  reloco::array<rpmb_range, max_regions> at_{};
  std::size_t count_ = 1;
};

/** @brief What is known about a record while the volume is mounted. */
struct rpmb_file_entry {
  /** @brief What a record is. */
  enum class state_type : std::uint8_t {
    free,
    live,
    stale,        ///< A newer record counts instead.
    removal,      ///< Says that a file is gone.
    torn,         ///< Of a change that is not complete.
    torn_removal, ///< The same, for a file that will be gone.
  };
  std::uint32_t file = 0;
  std::uint32_t epoch = 0;
  std::uint32_t link = 0; ///< A hash of the name. Of a stale one: the file that it has ended.
  std::uint32_t number : 24;
  std::uint32_t state_bits : 8;

  rpmb_file_entry() noexcept : number(0), state_bits(0) {}
  [[nodiscard]] state_type state() const noexcept { return static_cast<state_type>(state_bits); }
  void become(state_type s) noexcept { state_bits = static_cast<std::uint8_t>(s); }
  /** @brief Later records have a greater one. */
  [[nodiscard]] std::uint64_t order() const noexcept { return std::uint64_t{epoch} << 24 | number; }
};

/** @brief The memory for a volume. `rpmb_files_memory` has all of it; give your own if the sizes are not constant. */
struct RELOCO_POINTER rpmb_files_space {
  reloco::span<std::byte> bits;          ///< One for each block.
  reloco::span<rpmb_file_entry> entries; ///< One for each record, so for each file.
  reloco::span<std::byte> piece;         ///< 256 bytes for each block that is read or written at once; at least one.
  reloco::span<std::byte> frames;        ///< 512 bytes for each of them.
  reloco::span<std::byte> list;          ///< 256 bytes for each 21 parts that a file may be in; at most 32 times.
  reloco::span<std::byte> work;          ///< 1024 bytes.
};

/** @brief Memory for a volume of up to @p Blocks blocks of 256 bytes and @p Records files, which moves up to @p AtOnce
 * blocks in one request, and whose files can be in 21 * @p Lists parts. */
template <std::size_t Blocks, std::size_t Records, std::size_t AtOnce = 32, std::size_t Lists = 8>
class rpmb_files_memory {
  static_assert(Blocks != 0 && Records != 0 && AtOnce != 0 && Lists != 0 && Lists <= 32);

public:
  [[nodiscard]] rpmb_files_space space() noexcept RELOCO_LIFETIMEBOUND {
    return {bits_, entries_, piece_, frames_, list_, work_};
  }

private:
  reloco::array<std::byte, (Blocks + 7) / 8> bits_{};
  reloco::array<rpmb_file_entry, Records> entries_{};
  reloco::array<std::byte, AtOnce * 256> piece_{};
  reloco::array<std::byte, AtOnce * 512> frames_{};
  reloco::array<std::byte, Lists * 256> list_{};
  reloco::array<std::byte, 1024> work_{};
};

/** @brief A file's name and size. */
struct rpmb_file_info {
  reloco::array<char, 64> name{};
  std::uint8_t name_size = 0;
  std::uint32_t size = 0;

  [[nodiscard]] reloco::string_view name_view() const & noexcept RELOCO_LIFETIMEBOUND {
    return reloco::string_view(reloco::span<const char>(name).first(name_size));
  }
  [[nodiscard]] reloco::string_view name_view() const && = delete;
};

namespace detail {

/** @brief Where things are in the blocks of a volume. Numbers have their lowest byte first. */
struct rpmb_format {
  static constexpr std::size_t block = 256;
  static constexpr std::size_t max_name = 64;
  static constexpr std::size_t max_records = 4096;
  static constexpr std::size_t max_lists = 32;
  static constexpr std::size_t per_list = 21; // parts in a block of a list
  static constexpr std::uint32_t numbers = std::uint32_t{1} << 24;
  static constexpr std::uint32_t version = 1;

  // The volume block.
  static constexpr std::size_t at_version = 8, at_region = 10, at_regions = 11, at_records = 12, at_epoch = 16,
                               at_completed = 20, at_ranges = 24, at_id = 56, at_check = 72;
  static constexpr std::size_t id_size = 16, check_size = 8;
  static constexpr char magic[] = "STRPMBF1";

  // A record. The first 8 bytes are in the clear.
  static constexpr std::size_t at_number = 4, at_kind = 7, at_file = 8, at_size = 12, at_change = 16, at_ends = 20,
                               at_name_size = 24, at_parts = 25, at_form = 26, at_name = 28;
  static constexpr std::size_t shared = block - at_name; // for the name and what follows it
  static constexpr std::size_t part_size = 12;
  static constexpr unsigned kind_free = 0, kind_file = 1, kind_removal = 2;
  static constexpr unsigned form_content = 0, form_parts = 1, form_list = 2;

  [[nodiscard]] static std::uint32_t load(reloco::span<const std::byte> from, std::size_t at,
                                          std::size_t size) noexcept {
    std::uint32_t v = 0;
    for (std::size_t i = size; i-- != 0;)
      v = v << 8 | std::to_integer<std::uint32_t>(from[at + i]);
    return v;
  }
  static void store(reloco::span<std::byte> to, std::size_t at, std::size_t size, std::uint32_t v) noexcept {
    for (std::size_t i = 0; i < size; ++i, v >>= 8)
      to[at + i] = static_cast<std::byte>(v & 0xFF);
  }
  [[nodiscard]] static unsigned byte(reloco::span<const std::byte> from, std::size_t at) noexcept {
    return std::to_integer<unsigned>(from[at]);
  }

  /** How many blocks @p size bytes need. */
  [[nodiscard]] static constexpr std::uint32_t blocks_for(std::uint32_t size) noexcept {
    return static_cast<std::uint32_t>(size / block + (size % block != 0 ? 1 : 0));
  }
  [[nodiscard]] static std::uint32_t hash(reloco::span<const std::byte> name) noexcept {
    std::uint32_t h = 2166136261U;
    for (const std::byte c : name)
      h = (h ^ std::to_integer<std::uint32_t>(c)) * 16777619U;
    return h;
  }
};

/** @brief Blocks that follow each other, and that were written one after the other. */
struct rpmb_part {
  std::uint32_t block = 0; ///< The region, and the 16 bits of the block in it.
  std::uint32_t number = 0;
  std::uint32_t epoch = 0;
  std::uint32_t count = 0;

  [[nodiscard]] static rpmb_part load(reloco::span<const std::byte> from) noexcept {
    rpmb_part p;
    p.block = rpmb_format::load(from, 0, 3);
    p.number = rpmb_format::load(from, 3, 3);
    p.count = rpmb_format::load(from, 6, 2) + 1;
    p.epoch = rpmb_format::load(from, 8, 4);
    return p;
  }
  void store(reloco::span<std::byte> to) const noexcept {
    rpmb_format::store(to, 0, 3, block);
    rpmb_format::store(to, 3, 3, number);
    rpmb_format::store(to, 6, 2, count - 1);
    rpmb_format::store(to, 8, 4, epoch);
  }
  /** What is left of it without its first @p n blocks. */
  [[nodiscard]] rpmb_part after(std::uint32_t n) const noexcept { return {block + n, number + n, epoch, count - n}; }
  /** Whether @p next could be one with it. */
  [[nodiscard]] bool goes_on_with(const rpmb_part &next) const noexcept {
    return epoch == next.epoch && block + count == next.block && number + count == next.number &&
           next.count <= 0x10000U - count;
  }
  [[nodiscard]] bool is(const rpmb_part &o) const noexcept {
    return block == o.block && number == o.number && epoch == o.epoch;
  }
};

/** @brief The record that names @p bytes, decrypted. */
class RELOCO_POINTER rpmb_record : rpmb_format {
public:
  explicit rpmb_record(reloco::span<const std::byte> bytes RELOCO_LIFETIMEBOUND) noexcept : bytes_(bytes) {}

  [[nodiscard]] unsigned kind() const noexcept { return byte(bytes_, at_kind); }
  [[nodiscard]] std::uint32_t epoch() const noexcept { return load(bytes_, 0, 4); }
  [[nodiscard]] std::uint32_t number() const noexcept { return load(bytes_, at_number, 3); }
  [[nodiscard]] std::uint32_t file() const noexcept { return load(bytes_, at_file, 4); }
  [[nodiscard]] std::uint32_t size() const noexcept { return load(bytes_, at_size, 4); }
  [[nodiscard]] std::uint32_t change() const noexcept { return load(bytes_, at_change, 4); }
  [[nodiscard]] std::uint32_t ends() const noexcept { return load(bytes_, at_ends, 4); }
  [[nodiscard]] unsigned form() const noexcept { return byte(bytes_, at_form); }
  [[nodiscard]] std::size_t parts() const noexcept { return byte(bytes_, at_parts); }
  [[nodiscard]] reloco::span<const std::byte> name() const noexcept RELOCO_LIFETIMEBOUND {
    return bytes_.subspan(at_name, byte(bytes_, at_name_size));
  }
  [[nodiscard]] bool is_named(reloco::string_view other) const noexcept {
    return name().size() == other.size() && name().compare(other.as_bytes()) == 0;
  }
  /** What is in the record itself. */
  [[nodiscard]] reloco::span<const std::byte> content() const noexcept RELOCO_LIFETIMEBOUND {
    return form() == form_content ? bytes_.subspan(at_name + name().size(), size()) : bytes_.first(0);
  }
  /** How many blocks of data it has elsewhere. */
  [[nodiscard]] std::uint32_t blocks() const noexcept { return form() == form_content ? 0 : blocks_for(size()); }
  /** A part, or where the list of them is. */
  [[nodiscard]] rpmb_part part(std::size_t i) const noexcept {
    return rpmb_part::load(bytes_.subspan(at_name + name().size() + i * part_size, part_size));
  }

  /** Whether all numbers keep to their limits. */
  [[nodiscard]] bool is_valid() const noexcept {
    const std::size_t name_size = byte(bytes_, at_name_size);
    if (file() == 0 || name_size > max_name)
      return false;
    if (kind() == kind_removal)
      return name_size == 0;
    if (kind() != kind_file || name_size == 0)
      return false;
    switch (form()) {
    case form_content:
      return parts() == 0 && size() <= shared - name_size;
    case form_parts:
      return parts() != 0 && size() != 0 && parts() * part_size <= shared - name_size;
    case form_list:
      return parts() == 1 && size() != 0 && part_size <= shared - name_size && part(0).count <= max_lists;
    default:
      return false;
    }
  }

private:
  reloco::span<const std::byte> bytes_;
};

} // namespace detail

/** @brief The files of a volume; see the top of this file. @p Numbers: how many blocks are written before the volume
 * block is written again, for new numbers for the cipher. Less than the format allows is for tests. */
template <typename Rpmb, typename Cipher, std::uint32_t Numbers = std::uint32_t{1} << 24>
class RELOCO_POINTER rpmb_files : detail::rpmb_format {
  static_assert(Numbers > 32 && Numbers <= numbers);
  using state_type = rpmb_file_entry::state_type;
  using part = detail::rpmb_part;
  using record = detail::rpmb_record;
  using bytes = reloco::span<std::byte>;
  using const_bytes = reloco::span<const std::byte>;

public:
  using block_id = reloco::array<std::byte, id_size>;
  class transaction;

  /** @brief Nothing is read or written yet: call `mount` or `format`. */
  rpmb_files(rpmb_volume<Rpmb> volume, Cipher &cipher RELOCO_LIFETIMEBOUND, rpmb_files_space space) noexcept
      : volume_(volume), cipher_(cipher), space_(space) {}
  rpmb_files(const rpmb_files &) = delete;
  rpmb_files &operator=(const rpmb_files &) = delete;
  ~rpmb_files() = default;

  /** @brief Finds the files. `not_found` if there is no volume. To call it again is allowed. */
  [[nodiscard]] reloco::result<void> mount() noexcept {
    if (is_open_)
      return reloco::unexpected(reloco::error::busy);
    is_known_ = false;
    RELOCO_RETURN_IF_ERROR(check_space());
    RELOCO_RETURN_IF_ERROR(read_volume());
    is_known_ = true;
    return remount();
  }

  /**
   * @brief Makes an empty volume, and mounts it. All that was there is lost.
   * @param id 16 random bytes, never the same again.
   * @param records How many files there can be, up to 4096: one block for each. A change of several files needs one
   *                more for each of them while it is made.
   */
  [[nodiscard]] reloco::result<void> format(const_bytes id, std::size_t records) noexcept {
    if (is_open_)
      return reloco::unexpected(reloco::error::busy);
    is_known_ = false;
    RELOCO_RETURN_IF_ERROR(check_space());
    const rpmb_range range = volume_.range(0);
    if (id.size() != id_size || records == 0 || records > max_records || records >= range.count)
      return reloco::unexpected(reloco::error::invalid_argument);
    if (records > space_.entries.size())
      return reloco::unexpected(reloco::error::capacity_exceeded);
    id_.as_span().copy_from(id);
    records_ = records;
    if (bits_needed() > space_.bits.size())
      return reloco::unexpected(reloco::error::capacity_exceeded);
    RELOCO_RETURN_IF_ERROR(compute_check(check_));
    RELOCO_RETURN_IF_ERROR(clear_table());
    completed_ = 0;
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t counter, volume_.device(0).write_counter());
    epoch_ = counter;
    for (std::size_t r = volume_.regions(); r-- != 0;)
      RELOCO_RETURN_IF_ERROR(write_volume(r, completed_));
    is_known_ = true;
    return remount();
  }

  /** @brief The size of a file. `not_found` if there is none. */
  [[nodiscard]] reloco::result<std::uint32_t> size(reloco::string_view name) noexcept {
    RELOCO_RETURN_IF_ERROR(need(name));
    return record(old()).size();
  }

  /** @brief Reads a whole file into @p out, and returns its size. `capacity_exceeded` if it is larger. */
  [[nodiscard]] reloco::result<std::size_t> get(reloco::string_view name, bytes out) noexcept {
    RELOCO_RETURN_IF_ERROR(need(name));
    return record(old()).size() <= out.size() ? read_old(0, out) : reloco::unexpected(reloco::error::capacity_exceeded);
  }
  /** @brief Reads from @p offset on, as much as there is and as @p out has room for; returns how much. */
  [[nodiscard]] reloco::result<std::size_t> read(reloco::string_view name, std::uint32_t offset, bytes out) noexcept {
    RELOCO_RETURN_IF_ERROR(need(name));
    return read_old(offset, out);
  }

  /** @brief Makes @p name a file with @p data, and nothing else, whether there was one or not. */
  [[nodiscard]] reloco::result<void> put(reloco::string_view name, const_bytes data) noexcept {
    RELOCO_RETURN_IF_ERROR(start_change(name));
    RELOCO_ASSIGN_OR_RETURN(const auto slot, find(name));
    request q;
    q.name = name;
    q.data = data;
    return store_alone(q, slot, data.size());
  }
  /** @brief Writes @p data at @p offset, as one change. The file is made, or becomes larger, if it needs to. */
  [[nodiscard]] reloco::result<void> write(reloco::string_view name, std::uint32_t offset, const_bytes data) noexcept {
    RELOCO_RETURN_IF_ERROR(start_change(name));
    RELOCO_ASSIGN_OR_RETURN(const auto slot, find(name));
    const std::size_t size = slot ? record(old()).size() : 0;
    if (slot && data.empty())
      return {};
    request q;
    q.name = name;
    q.data = data;
    q.offset = offset;
    q.keeps = slot.has_value();
    return store_alone(q, slot,
                       std::max(size, data.empty() ? 0 : reloco::saturating_add(std::size_t{offset}, data.size())));
  }
  /** @brief Cuts a file, or makes it larger with zeros. */
  [[nodiscard]] reloco::result<void> resize(reloco::string_view name, std::uint32_t size) noexcept {
    RELOCO_RETURN_IF_ERROR(start_change(name));
    RELOCO_ASSIGN_OR_RETURN(const auto slot, find(name));
    if (!slot)
      return reloco::unexpected(reloco::error::not_found);
    if (record(old()).size() == size)
      return {};
    request q;
    q.name = name;
    q.keeps = true;
    return store_alone(q, slot, size);
  }

  /** @brief Gives a file another name. A file that has it already is gone, at the same moment. */
  [[nodiscard]] reloco::result<void> rename(reloco::string_view from, reloco::string_view to) noexcept {
    RELOCO_RETURN_IF_ERROR(start_change(from));
    RELOCO_RETURN_IF_ERROR(check_name(to));
    RELOCO_ASSIGN_OR_RETURN(const auto other, find(to));
    const std::uint32_t other_ends = other ? record(old()).ends() : 0;
    RELOCO_ASSIGN_OR_RETURN(const auto slot, find(from));
    if (!slot)
      return reloco::unexpected(reloco::error::not_found);
    if (other && *other == *slot)
      return {};
    request q;
    q.name = to;
    q.keeps = true;
    if (other) {
      q.ends = entry(*other).file;
      RELOCO_RETURN_IF_ERROR(clear_for(q.ends, other_ends));
    }
    RELOCO_RETURN_IF_ERROR(store_alone(q, slot, record(old()).size()));
    if (other)
      retire(*other);
    return {};
  }

  /** @brief `not_found` if there is no such file. */
  [[nodiscard]] reloco::result<void> remove(reloco::string_view name) noexcept {
    RELOCO_RETURN_IF_ERROR(start_change(name));
    RELOCO_ASSIGN_OR_RETURN(const auto slot, find(name));
    if (!slot)
      return reloco::unexpected(reloco::error::not_found);
    RELOCO_RETURN_IF_ERROR(clear_for(record(old()).file(), record(old()).ends()));
    RELOCO_RETURN_IF_ERROR(clear_record(*slot));
    release_old(0, 0, 0);
    return {};
  }

  /**
   * @brief Starts a change of several files. Until it ends, other changes are `busy`; files can be read, and are as
   * before.
   */
  [[nodiscard]] reloco::result<transaction> begin() noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_RETURN_IF_ERROR(start_change());
    RELOCO_RETURN_IF_ERROR(clear_leftovers());
    return transaction(*this);
  }

  /**
   * @brief Tells about one file after the other, in no order: start with a @p cursor of 0. False after the last one.
   * Files that are changed in between may be missed, or come twice.
   */
  [[nodiscard]] reloco::result<bool> next(std::size_t &cursor, rpmb_file_info &out) noexcept {
    RELOCO_RETURN_IF_ERROR(ensure());
    while (cursor < records_) {
      const std::size_t slot = cursor++;
      if (entry(slot).state() != state_type::live)
        continue;
      RELOCO_RETURN_IF_ERROR(read_record(slot, old()));
      const record r(old());
      out.name.fill('\0');
      for (std::size_t i = 0; i < r.name().size(); ++i)
        out.name[i] = static_cast<char>(r.name()[i]);
      out.name_size = static_cast<std::uint8_t>(r.name().size());
      out.size = r.size();
      return true;
    }
    return false;
  }

  /** @brief The bytes of blocks that no file uses. */
  [[nodiscard]] reloco::result<std::uint64_t> free_bytes() noexcept {
    RELOCO_RETURN_IF_ERROR(ensure());
    return std::uint64_t{free_blocks_} * block;
  }
  /** @brief The bytes of all blocks for data. */
  [[nodiscard]] std::uint64_t total_bytes() const noexcept { return std::uint64_t{data_blocks()} * block; }
  /** @brief How many writes the first region still takes. */
  [[nodiscard]] reloco::result<std::uint32_t> writes_left() noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t count, volume_.device(0).write_counter());
    return 0xFFFF'FFFFU - count;
  }
  /** @brief Whether the device takes no more writes. */
  [[nodiscard]] bool is_read_only() const noexcept { return read_only_; }

private:
  /** One file as it is to be. */
  struct RELOCO_POINTER request {
    reloco::string_view name{};
    const_bytes data{}; // goes to `offset`
    std::uint32_t offset = 0;
    std::uint32_t size = 0;   // of all of it
    std::uint32_t ends = 0;   // the file that is gone with this
    std::uint32_t change = 0; // 0: alone
    std::uint32_t file = 0;
    bool keeps = false;    // what the record in old() has, where `data` is not
    bool rewrites = false; // all of it, to make it less parts
  };
  /** The blocks that are written, [low, high); those around them stay. */
  struct extent_range {
    std::uint32_t low = 0;
    std::uint32_t high = 0;
  };
  /** A position among the parts of a file. */
  struct walk {
    std::size_t index = 0;
    std::uint32_t start = 0; // the block of the file that part `index` begins with
  };

  // --- Memory

  [[nodiscard]] bytes fresh() noexcept { return space_.work.first(block); }               // the record that is made
  [[nodiscard]] bytes old() noexcept { return space_.work.subspan(block, block); }        // the one that `find` found
  [[nodiscard]] bytes window() noexcept { return space_.work.subspan(2 * block, block); } // of a list of parts
  [[nodiscard]] bytes other() noexcept { return space_.work.subspan(3 * block, block); }  // the volume block, zeros
  [[nodiscard]] rpmb_file_entry &entry(std::size_t slot) noexcept { return space_.entries[slot]; }

  [[nodiscard]] reloco::result<void> check_space() const noexcept {
    for (std::size_t r = 0; r < volume_.regions(); ++r) {
      const rpmb_range range = volume_.range(r);
      if (range.count < 2 || range.first >= 0x10000U || range.count > 0x10000U - range.first)
        return reloco::unexpected(reloco::error::invalid_argument);
    }
    if (space_.piece.size() < block || space_.frames.size() < 512 || space_.list.size() < block ||
        space_.work.size() < 4 * block)
      return reloco::unexpected(reloco::error::capacity_exceeded);
    return {};
  }
  /** How many blocks are read or written at once. */
  [[nodiscard]] std::size_t at_once() const noexcept {
    return std::min(space_.piece.size() / block, space_.frames.size() / 512);
  }

  // --- Which blocks are used. A bit for each block for data, all regions one after the other.

  /** The first block for data, and how many there are. */
  [[nodiscard]] rpmb_range data_range(std::size_t region) const noexcept {
    const rpmb_range all = volume_.range(region);
    const auto before = static_cast<std::uint32_t>(region == 0 ? records_ + 1 : 1);
    return {all.first + before, all.count - before};
  }
  [[nodiscard]] std::uint32_t data_blocks() const noexcept {
    std::uint32_t n = 0;
    for (std::size_t r = 0; r < volume_.regions(); ++r)
      n += data_range(r).count;
    return n;
  }
  [[nodiscard]] std::size_t bits_needed() const noexcept { return (std::size_t{data_blocks()} + 7) / 8; }
  [[nodiscard]] bool is_used(std::size_t bit) const noexcept {
    return (byte(space_.bits, bit / 8) >> (bit % 8) & 1) != 0;
  }
  void set_used(std::size_t bit, bool used) noexcept {
    const auto mask = static_cast<std::byte>(1U << (bit % 8));
    std::byte &b = space_.bits[bit / 8];
    b = used ? b | mask : b & ~mask;
  }
  /** The bit of the first of some blocks, if all of them are for data. */
  [[nodiscard]] reloco::optional<std::size_t> bit_of(std::uint32_t at, std::uint32_t count) const noexcept {
    std::size_t before = 0;
    for (std::size_t r = 0; r < volume_.regions(); ++r) {
      const rpmb_range range = data_range(r);
      const std::uint32_t b = at & 0xFFFFU;
      if (at >> 16 == r)
        return b >= range.first && b - range.first < range.count && count <= range.count - (b - range.first)
                   ? reloco::optional<std::size_t>(before + (b - range.first))
                   : reloco::nullopt;
      before += range.count;
    }
    return reloco::nullopt;
  }
  /** False if they are not for data, or used already. */
  [[nodiscard]] bool take(const part &p) noexcept {
    const auto bit = bit_of(p.block, p.count);
    if (!bit)
      return false;
    for (std::uint32_t i = 0; i < p.count; ++i) {
      if (is_used(*bit + i))
        return false;
      set_used(*bit + i, true);
    }
    free_blocks_ -= p.count;
    return true;
  }
  void release(const part &p) noexcept {
    const auto bit = bit_of(p.block, p.count);
    for (std::uint32_t i = 0; bit && i < p.count; ++i) {
      if (is_used(*bit + i))
        ++free_blocks_;
      set_used(*bit + i, false);
    }
  }
  /** The first @p wanted free blocks that follow each other, or the most there are; and takes them. */
  [[nodiscard]] part take_run(std::uint32_t wanted) noexcept {
    part best;
    std::size_t before = 0;
    for (std::size_t r = 0; r < volume_.regions() && best.count < wanted; ++r) {
      const rpmb_range range = data_range(r);
      std::uint32_t run = 0;
      for (std::uint32_t i = 0; i < range.count && best.count < wanted; ++i) {
        const std::size_t bit = before + i;
        if (run == 0 && bit % 8 == 0 && range.count - i >= 8 && space_.bits[bit / 8] == std::byte{0xFF}) {
          i += 7;
          continue;
        }
        run = is_used(bit) ? 0 : run + 1;
        if (run > best.count) {
          best.count = run;
          best.block = static_cast<std::uint32_t>(r << 16) | (range.first + i + 1 - run);
        }
      }
      before += range.count;
    }
    if (best.count != 0)
      (void)take(best);
    return best;
  }

  // --- Blocks

  [[nodiscard]] reloco::result<void> crypt(std::uint32_t epoch, std::uint32_t number, bytes data) noexcept {
    reloco::array<std::byte, 12> nonce{};
    store(nonce, 0, 4, epoch);
    store(nonce, 4, 4, number);
    return cipher_.crypt(nonce, data);
  }
  /** Numbers for @p count blocks, which nothing else ever gets. */
  [[nodiscard]] reloco::result<std::uint32_t> take_numbers(std::uint32_t count) noexcept {
    if (count > Numbers - number_)
      RELOCO_RETURN_IF_ERROR(renew());
    const std::uint32_t first = number_;
    number_ += count;
    return first;
  }
  /** Begins a new epoch: the counter of the first region, which is another one after that. */
  [[nodiscard]] reloco::result<void> renew() noexcept {
    is_sure_ = false;
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t counter, volume_.device(0).write_counter());
    epoch_ = counter;
    RELOCO_RETURN_IF_ERROR(write_volume(0, completed_));
    number_ = 1;
    is_sure_ = true;
    return {};
  }

  /** Reads blocks that belong to one part, from its first one on. */
  [[nodiscard]] reloco::result<void> read_blocks(const part &p, bytes out) noexcept {
    const auto first = static_cast<std::uint16_t>(p.block & 0xFFFFU);
    RELOCO_RETURN_IF_ERROR(volume_.device(p.block >> 16).read(first, out, space_.frames));
    for (std::uint32_t i = 0; i < out.size() / block; ++i)
      RELOCO_RETURN_IF_ERROR(crypt(p.epoch, p.number + i, out.subspan(i * block, block)));
    return {};
  }
  /** Encrypts and writes the blocks of @p p, at most `at_once()`. */
  [[nodiscard]] reloco::result<void> write_blocks(const part &p, bytes data) noexcept {
    for (std::uint32_t i = 0; i < p.count; ++i)
      RELOCO_RETURN_IF_ERROR(crypt(p.epoch, p.number + i, data.subspan(i * block, block)));
    return write_raw(p.block >> 16, p.block & 0xFFFFU, data.first(p.count * block));
  }
  /** Writes blocks as they are, in the largest pieces that work. */
  [[nodiscard]] reloco::result<void> write_raw(std::size_t region, std::size_t first, const_bytes data) noexcept {
    Rpmb &device = volume_.device(region);
    for (std::size_t done = 0; done < data.size();) {
      const std::size_t n = std::min({device.most_written(), at_once(), (data.size() - done) / block});
      const auto r =
          device.write(static_cast<std::uint16_t>(first + done / block), data.subspan(done, n * block), space_.frames);
      if (r)
        done += n * block;
      else if (device.most_written() >= n)
        return r; // else some controllers fail with more than one block
    }
    return {};
  }

  // --- The volume block

  /** What the cipher makes of zeros with a number that no block has: tells another key. */
  [[nodiscard]] reloco::result<void> compute_check(bytes out) noexcept {
    RELOCO_RETURN_IF_ERROR(cipher_.begin(id_));
    out.fill(std::byte{0});
    return crypt(0, 0xFFFF'FFFFU, out);
  }
  [[nodiscard]] reloco::result<void> write_volume(std::size_t region, std::uint32_t completed) noexcept {
    const bytes b = other();
    b.fill(std::byte{0});
    b.first(8).copy_from(reloco::string_view(magic).as_bytes());
    store(b, at_version, 2, version);
    store(b, at_region, 1, static_cast<std::uint32_t>(region));
    store(b, at_regions, 1, static_cast<std::uint32_t>(volume_.regions()));
    store(b, at_records, 2, static_cast<std::uint32_t>(records_));
    store(b, at_epoch, 4, epoch_);
    store(b, at_completed, 4, completed);
    for (std::size_t r = 0; r < volume_.regions(); ++r) {
      store(b, at_ranges + 8 * r, 4, volume_.range(r).first);
      store(b, at_ranges + 8 * r + 4, 4, volume_.range(r).count);
    }
    b.subspan(at_id, id_size).copy_from(id_);
    b.subspan(at_check, check_size).copy_from(check_);
    return write_raw(region, volume_.range(region).first, b);
  }
  /** Reads and checks the volume block of each region. */
  [[nodiscard]] reloco::result<void> read_volume() noexcept {
    for (std::size_t r = 0; r < volume_.regions(); ++r) {
      const bytes b = other();
      const auto first = static_cast<std::uint16_t>(volume_.range(r).first);
      RELOCO_RETURN_IF_ERROR(volume_.device(r).read(first, b, space_.frames));
      if (b.first(8).compare(reloco::string_view(magic).as_bytes()) != 0)
        return reloco::unexpected(r == 0 ? reloco::error::not_found : reloco::error::bad_message);
      if (load(b, at_version, 2) != version)
        return reloco::unexpected(reloco::error::unsupported_operation);
      if (r == 0) {
        records_ = load(b, at_records, 2);
        id_.as_span().copy_from(b.subspan(at_id, id_size));
        check_.as_span().copy_from(b.subspan(at_check, check_size));
        completed_ = load(b, at_completed, 4);
      }
      bool same = byte(b, at_region) == r && byte(b, at_regions) == volume_.regions() &&
                  load(b, at_records, 2) == records_ && b.subspan(at_id, id_size).compare(id_) == 0;
      for (std::size_t i = 0; i < volume_.regions(); ++i)
        same = same && load(b, at_ranges + 8 * i, 4) == volume_.range(i).first &&
               load(b, at_ranges + 8 * i + 4, 4) == volume_.range(i).count;
      if (!same || records_ == 0 || records_ > max_records || records_ >= volume_.range(0).count)
        return reloco::unexpected(reloco::error::bad_message);
    }
    if (records_ > space_.entries.size() || bits_needed() > space_.bits.size())
      return reloco::unexpected(reloco::error::capacity_exceeded);
    reloco::array<std::byte, check_size> found{};
    RELOCO_RETURN_IF_ERROR(compute_check(found));
    return found == check_ ? reloco::result<void>() : reloco::unexpected(reloco::error::security_violation);
  }

  // --- Records

  [[nodiscard]] std::size_t slot_block(std::size_t slot) const noexcept { return volume_.range(0).first + 1 + slot; }

  [[nodiscard]] reloco::result<void> decrypt_record(bytes b) noexcept {
    if (record(b).kind() == kind_free)
      return {};
    RELOCO_RETURN_IF_ERROR(crypt(record(b).epoch(), record(b).number(), b.subspan(at_file, block - at_file)));
    return record(b).is_valid() ? reloco::result<void>() : reloco::unexpected(reloco::error::bad_message);
  }
  [[nodiscard]] reloco::result<void> read_record(std::size_t slot, bytes out) noexcept {
    RELOCO_RETURN_IF_ERROR(volume_.device(0).read(static_cast<std::uint16_t>(slot_block(slot)), out, space_.frames));
    RELOCO_RETURN_IF_ERROR(decrypt_record(out));
    const record r(out);
    return r.kind() != kind_free && r.epoch() == entry(slot).epoch && r.number() == entry(slot).number
               ? reloco::result<void>()
               : reloco::unexpected(reloco::error::bad_message);
  }
  /** Writes the record in `fresh()`. With this the change is done, or it is not known whether it is. */
  [[nodiscard]] reloco::result<void> write_record(std::size_t slot, state_type state, std::uint32_t link) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t number, take_numbers(1));
    is_sure_ = false;
    const bytes b = fresh();
    store(b, 0, 4, epoch_);
    store(b, at_number, 3, number);
    const std::uint32_t file = record(b).file();
    RELOCO_RETURN_IF_ERROR(crypt(epoch_, number, b.subspan(at_file, block - at_file)));
    RELOCO_RETURN_IF_ERROR(write_raw(0, slot_block(slot), b));
    rpmb_file_entry &e = entry(slot);
    e.file = file;
    e.epoch = epoch_;
    e.number = number & (numbers - 1);
    e.link = link;
    e.become(state);
    is_sure_ = true;
    return {};
  }
  [[nodiscard]] reloco::result<void> clear_record(std::size_t slot) noexcept {
    is_sure_ = false;
    other().fill(std::byte{0});
    RELOCO_RETURN_IF_ERROR(write_raw(0, slot_block(slot), other()));
    entry(slot) = rpmb_file_entry();
    is_sure_ = true;
    return {};
  }
  [[nodiscard]] reloco::result<void> clear_table() noexcept {
    space_.piece.fill(std::byte{0});
    for (std::size_t s = 0; s < records_;) {
      const std::size_t n = std::min(at_once(), records_ - s);
      RELOCO_RETURN_IF_ERROR(write_raw(0, slot_block(s), space_.piece.first(n * block)));
      s += n;
    }
    return {};
  }

  /** Overwrites the records that do not count because of one of @p file that has ended @p ends: that one is about to
   * change, and they would count again. None of them is the reason that yet another one does not count: that one was
   * overwritten before they changed. */
  [[nodiscard]] reloco::result<void> clear_for(std::uint32_t file, std::uint32_t ends) noexcept {
    for (std::size_t s = 0; s < records_; ++s)
      if (entry(s).state() == state_type::stale && (entry(s).file == file || entry(s).file == ends))
        RELOCO_RETURN_IF_ERROR(clear_record(s));
    return {};
  }
  [[nodiscard]] reloco::optional<std::size_t> first_in(state_type state) noexcept {
    for (std::size_t s = 0; s < records_; ++s)
      if (entry(s).state() == state)
        return s;
    return reloco::nullopt;
  }
  /** Overwrites all records that do not count. */
  [[nodiscard]] reloco::result<void> clear_leftovers() noexcept {
    // Those of files that are gone last: they say so about the stale ones.
    for (const state_type state : {state_type::stale, state_type::removal, state_type::torn})
      for (std::size_t s = 0; s < records_; ++s)
        if (entry(s).state() == state)
          RELOCO_RETURN_IF_ERROR(clear_record(s));
    return {};
  }
  /** A record that can be used. */
  [[nodiscard]] reloco::result<std::size_t> free_slot() noexcept {
    auto s = first_in(state_type::free);
    if (!s) {
      RELOCO_RETURN_IF_ERROR(clear_leftovers());
      s = first_in(state_type::free);
    }
    return s ? reloco::result<std::size_t>(*s) : reloco::unexpected(reloco::error::no_space);
  }

  // --- Finding files

  [[nodiscard]] static reloco::result<void> check_name(reloco::string_view name) noexcept {
    if (name.empty())
      return reloco::unexpected(reloco::error::invalid_argument);
    return name.size() <= max_name ? reloco::result<void>() : reloco::unexpected(reloco::error::name_too_long);
  }
  /** What is in memory is what the device has; mounts again if that is not sure. */
  [[nodiscard]] reloco::result<void> ensure() noexcept {
    if (!is_known_)
      return reloco::unexpected(reloco::error::invalid_state);
    return is_sure_ ? reloco::result<void>() : remount();
  }
  [[nodiscard]] reloco::result<void> start_change() noexcept {
    if (is_open_)
      return reloco::unexpected(reloco::error::busy);
    RELOCO_RETURN_IF_ERROR(ensure());
    return read_only_ ? reloco::unexpected(reloco::error::read_only_filesystem) : reloco::result<void>();
  }
  [[nodiscard]] reloco::result<void> start_change(reloco::string_view name) noexcept {
    RELOCO_RETURN_IF_ERROR(check_name(name));
    return start_change();
  }
  /** The file's record, which is then in `old()`. */
  [[nodiscard]] reloco::result<reloco::optional<std::size_t>> find(reloco::string_view name) noexcept {
    return find(name, state_type::live);
  }
  [[nodiscard]] reloco::result<reloco::optional<std::size_t>> find(reloco::string_view name,
                                                                   state_type state) noexcept {
    const std::uint32_t h = hash(name.as_bytes());
    for (std::size_t s = 0; s < records_; ++s) {
      if (entry(s).state() != state || entry(s).link != h)
        continue;
      RELOCO_RETURN_IF_ERROR(read_record(s, old()));
      if (record(old()).is_named(name))
        return reloco::optional<std::size_t>(s);
    }
    return reloco::optional<std::size_t>();
  }
  [[nodiscard]] reloco::result<void> need(reloco::string_view name) noexcept {
    RELOCO_RETURN_IF_ERROR(check_name(name));
    RELOCO_RETURN_IF_ERROR(ensure());
    RELOCO_ASSIGN_OR_RETURN(const auto slot, find(name));
    return slot ? reloco::result<void>() : reloco::unexpected(reloco::error::not_found);
  }

  // --- The parts of a file

  /** Part @p i of a record. */
  [[nodiscard]] reloco::result<part> part_of(const record &r, std::size_t i) noexcept {
    if (r.form() == form_parts && i < r.parts())
      return r.part(i);
    const part list = r.form() == form_list ? r.part(0) : part();
    const auto which = static_cast<std::uint32_t>(i / per_list);
    if (r.form() != form_list || i / per_list >= list.count)
      return reloco::unexpected(reloco::error::bad_message);
    part wanted = list.after(which);
    if (!in_window_ || !in_window_->is(wanted)) {
      in_window_.reset();
      if (!bit_of(wanted.block, 1))
        return reloco::unexpected(reloco::error::bad_message);
      RELOCO_RETURN_IF_ERROR(read_blocks(wanted, window()));
      if (load(window(), per_list * part_size, 4) != r.file())
        return reloco::unexpected(reloco::error::bad_message);
      in_window_ = wanted;
    }
    return part::load(window().subspan(i % per_list * part_size, part_size));
  }
  /** The blocks of a file from block @p at of it on, as far as they are in one part. */
  [[nodiscard]] reloco::result<part> part_at(const record &r, walk &w, std::uint32_t at) noexcept {
    if (at < w.start)
      w = {};
    for (;;) {
      RELOCO_ASSIGN_OR_RETURN(const part p, part_of(r, w.index));
      if (at - w.start < p.count)
        return p.after(at - w.start);
      w.start += p.count;
      ++w.index;
    }
  }

  /** Reads from the file whose record is in `old()`. */
  [[nodiscard]] reloco::result<std::size_t> read_old(std::uint32_t offset, bytes out) noexcept {
    const record r(old());
    if (offset >= r.size())
      return std::size_t{0};
    const std::size_t size = std::min<std::size_t>(out.size(), r.size() - offset);
    if (r.form() == form_content) {
      out.first(size).copy_from(r.content().subspan(offset, size));
      return size;
    }
    walk w;
    for (std::size_t done = 0; done < size;) {
      const std::size_t at = offset + done, skip = at % block, left = size - done;
      RELOCO_ASSIGN_OR_RETURN(const part p, part_at(r, w, static_cast<std::uint32_t>(at / block)));
      if (skip == 0 && left >= block) {
        const std::size_t n = std::min<std::size_t>(p.count, left / block) * block;
        RELOCO_RETURN_IF_ERROR(read_blocks(p, out.subspan(done, n)));
        done += n;
      } else {
        const std::size_t n = std::min(left, block - skip);
        RELOCO_RETURN_IF_ERROR(read_blocks(p, space_.piece.first(block)));
        out.subspan(done, n).copy_from(space_.piece.subspan(skip, n));
        done += n;
      }
    }
    return size;
  }

  /** The blocks of the file in `old()` are free, but for the first @p low, and those of [@p high, @p end). */
  void release_old(std::uint32_t low, std::uint32_t high, std::uint32_t end) noexcept {
    const record r(old());
    const std::uint32_t blocks = r.blocks();
    walk w;
    for (std::uint32_t i = low; i < blocks;) {
      if (i >= high && i < end) {
        i = end;
        continue;
      }
      auto p = part_at(r, w, i);
      if (!p) {
        is_sure_ = false; // the change is done; what is free will be found out again
        return;
      }
      p->count = std::min(p->count, (i < high ? std::min(high, blocks) : blocks) - i);
      release(*p);
      i += p->count;
    }
    if (r.form() == form_list)
      release(r.part(0));
  }
  /** A newer record counts instead of this one. */
  void retire(std::size_t slot) noexcept {
    entry(slot).become(state_type::stale);
    entry(slot).link = 0; // what it had ended is overwritten already
    if (read_record(slot, old()))
      release_old(0, 0, 0);
    else
      is_sure_ = false;
  }

  // --- Writing files

  /** Makes the record of a change of one file, in the place of its old one. */
  [[nodiscard]] reloco::result<void> store_alone(request &q, const reloco::optional<std::size_t> &slot,
                                                 std::size_t size) noexcept {
    if (size > 0xFFFF'FFFFU - block)
      return reloco::unexpected(reloco::error::file_too_large);
    q.size = static_cast<std::uint32_t>(size);
    if (slot) {
      q.file = entry(*slot).file;
      RELOCO_RETURN_IF_ERROR(clear_for(q.file, record(old()).ends()));
      return store_file(q, *slot, slot);
    }
    RELOCO_ASSIGN_OR_RETURN(const std::size_t to, free_slot());
    q.file = next_file_++;
    return store_file(q, to, slot);
  }
  /** Writes a file, and its record to @p to. @p from: its record until now, which is in `old()`. */
  [[nodiscard]] reloco::result<void> store_file(request &q, std::size_t to,
                                                const reloco::optional<std::size_t> &from) noexcept {
    reloco::result<extent_range> written = write_content(q);
    if (!written && has_too_many_parts_ && q.keeps) {
      // Too many parts. What was written is free again after this.
      RELOCO_RETURN_IF_ERROR(remount());
      if (from)
        RELOCO_RETURN_IF_ERROR(read_record(*from, old()));
      q.rewrites = true;
      written = write_content(q);
    }
    if (!written)
      return reloco::unexpected(written.error());
    const bool alone = q.change == 0;
    RELOCO_RETURN_IF_ERROR(write_record(to, alone ? state_type::live : state_type::torn, hash(q.name.as_bytes())));
    if (alone && from)
      release_old(written->low, written->high, q.keeps && written->low + written->high != 0 ? blocks_for(q.size) : 0);
    return {};
  }

  /** Which blocks of the file are to be written. */
  [[nodiscard]] extent_range to_write(const request &q, std::uint32_t have) noexcept {
    const std::uint32_t blocks = blocks_for(q.size);
    extent_range w{blocks, 0};
    const auto add = [&w](std::uint32_t low, std::uint32_t high) noexcept {
      w.low = std::min(w.low, low);
      w.high = std::max(w.high, high);
    };
    if (!q.data.empty())
      add(static_cast<std::uint32_t>(q.offset / block),
          blocks_for(static_cast<std::uint32_t>(q.offset + q.data.size())));
    const std::uint32_t old_size = q.keeps ? record(old()).size() : 0;
    if (q.size > old_size) // from the end on, which may be within a block: what is behind it is not to be trusted
      add(std::min(have, old_size / std::uint32_t{block}), blocks);
    else if (have < blocks)
      add(have, blocks);
    if (q.rewrites)
      add(0, blocks);
    return w.low < w.high ? w : extent_range{blocks, blocks};
  }

  /** Writes what does not fit into the record, and makes the record in `fresh()`. Returns what was written, or 0 and 0
   * if nothing of the old blocks stays. */
  [[nodiscard]] reloco::result<extent_range> write_content(const request &q) noexcept {
    has_too_many_parts_ = false;
    const bytes b = fresh();
    b.fill(std::byte{0});
    store(b, at_kind, 1, kind_file);
    store(b, at_file, 4, q.file);
    store(b, at_size, 4, q.size);
    store(b, at_change, 4, q.change);
    store(b, at_ends, 4, q.ends);
    store(b, at_name_size, 1, static_cast<std::uint32_t>(q.name.size()));
    b.subspan(at_name, q.name.size()).copy_from(q.name.as_bytes());
    const bytes rest = b.subspan(at_name + q.name.size(), shared - q.name.size());
    if (q.size <= rest.size()) {
      if (q.keeps)
        RELOCO_RETURN_IF_ERROR(read_old(0, rest.first(q.size)));
      if (!q.data.empty())
        rest.subspan(q.offset, q.data.size()).copy_from(q.data);
      return extent_range{};
    }
    const std::uint32_t have = q.keeps ? record(old()).blocks() : 0;
    const extent_range w = to_write(q, have);
    if (w.high - w.low > free_blocks_)
      return reloco::unexpected(reloco::error::no_space);
    // From here on blocks are taken that are free again if this fails.
    is_sure_ = false;
    parts_ = 0;
    walk at;
    RELOCO_RETURN_IF_ERROR(keep_parts(at, 0, w.low));
    RELOCO_RETURN_IF_ERROR(write_data(q, w));
    RELOCO_RETURN_IF_ERROR(keep_parts(at, w.high, blocks_for(q.size)));
    RELOCO_RETURN_IF_ERROR(put_parts(q.file, rest));
    is_sure_ = true;
    return w;
  }

  /** Appends blocks [@p from, @p to) of the old file to the parts of the new one. */
  [[nodiscard]] reloco::result<void> keep_parts(walk &w, std::uint32_t from, std::uint32_t to) noexcept {
    while (from < to) {
      RELOCO_ASSIGN_OR_RETURN(part p, part_at(record(old()), w, from));
      p.count = std::min(p.count, to - from);
      RELOCO_RETURN_IF_ERROR(append(p));
      from += p.count;
    }
    return {};
  }
  [[nodiscard]] static std::size_t place_in_list(std::size_t i) noexcept {
    return i / per_list * block + i % per_list * part_size;
  }
  [[nodiscard]] reloco::result<void> append(const part &p) noexcept {
    if (parts_ != 0) {
      const bytes at = space_.list.subspan(place_in_list(parts_ - 1), part_size);
      part last = part::load(at);
      if (last.goes_on_with(p)) {
        last.count += p.count;
        last.store(at);
        return {};
      }
    }
    if (parts_ >= std::min(space_.list.size() / block, max_lists) * per_list) {
      has_too_many_parts_ = true;
      return reloco::unexpected(reloco::error::no_space);
    }
    p.store(space_.list.subspan(place_in_list(parts_), part_size));
    ++parts_;
    return {};
  }
  /** Writes the blocks of @p w to free places. */
  [[nodiscard]] reloco::result<void> write_data(const request &q, const extent_range &w) noexcept {
    walk at;
    for (std::uint32_t i = w.low; i < w.high;) {
      part run = take_run(w.high - i);
      if (run.count == 0)
        return reloco::unexpected(reloco::error::no_space);
      while (run.count != 0) {
        part p = run;
        p.count = static_cast<std::uint32_t>(std::min<std::size_t>(run.count, at_once()));
        for (std::uint32_t k = 0; k < p.count; ++k)
          RELOCO_RETURN_IF_ERROR(make_block(q, at, i + k, space_.piece.subspan(k * block, block)));
        RELOCO_ASSIGN_OR_RETURN(p.number, take_numbers(p.count));
        is_sure_ = false; // as before: `take_numbers` may have set it
        p.epoch = epoch_;
        RELOCO_RETURN_IF_ERROR(write_blocks(p, space_.piece));
        RELOCO_RETURN_IF_ERROR(append(p));
        run = run.after(p.count);
        i += p.count;
      }
    }
    return {};
  }
  /** Block @p i of the file as it is to be. */
  [[nodiscard]] reloco::result<void> make_block(const request &q, walk &w, std::uint32_t i, bytes out) noexcept {
    const std::size_t start = std::size_t{i} * block;
    const std::size_t size = std::min<std::size_t>(block, q.size - start); // of it that is in the file
    const std::size_t from = q.data.empty() ? start : std::max<std::size_t>(start, q.offset);
    const std::size_t to =
        q.data.empty() ? start : std::min<std::size_t>(start + size, std::size_t{q.offset} + q.data.size());
    out.fill(std::byte{0});
    if (q.keeps && (from != start || to != start + size)) {
      const record r(old());
      if (start < r.content().size())
        out.first(r.content().size() - start).copy_from(r.content().subspan(start, r.content().size() - start));
      if (i < r.blocks()) {
        RELOCO_ASSIGN_OR_RETURN(const part p, part_at(r, w, i));
        RELOCO_RETURN_IF_ERROR(read_blocks(p, out));
      }
      const std::size_t had = std::min<std::size_t>(size, r.size() > start ? r.size() - start : 0);
      out.subspan(had, block - had).fill(std::byte{0});
    }
    if (from < to)
      out.subspan(from - start, to - from).copy_from(q.data.subspan(from - q.offset, to - from));
    return {};
  }
  /** Puts the parts into the record, or into blocks of their own if they are too many. */
  [[nodiscard]] reloco::result<void> put_parts(std::uint32_t file, bytes rest) noexcept {
    if (parts_ * part_size <= rest.size()) {
      for (std::size_t i = 0; i < parts_; ++i)
        rest.subspan(i * part_size, part_size).copy_from(space_.list.subspan(place_in_list(i), part_size));
      store(fresh(), at_form, 1, form_parts);
      store(fresh(), at_parts, 1, static_cast<std::uint32_t>(parts_));
      return {};
    }
    const auto count = static_cast<std::uint32_t>((parts_ + per_list - 1) / per_list);
    part p = take_run(count);
    if (p.count < count)
      return reloco::unexpected(reloco::error::no_space);
    RELOCO_ASSIGN_OR_RETURN(p.number, take_numbers(count));
    is_sure_ = false;
    p.epoch = epoch_;
    space_.list.subspan(place_in_list(parts_), count * block - place_in_list(parts_)).fill(std::byte{0});
    p.store(rest.first(part_size));
    for (std::uint32_t i = 0; i < count; ++i)
      store(space_.list, i * block + per_list * part_size, 4, file);
    for (part left = p; left.count != 0;) {
      part some = left;
      some.count = static_cast<std::uint32_t>(std::min<std::size_t>(left.count, at_once()));
      RELOCO_RETURN_IF_ERROR(
          write_blocks(some, space_.list.subspan((left.block - p.block) * block, some.count * block)));
      left = left.after(some.count);
    }
    store(fresh(), at_form, 1, form_list);
    store(fresh(), at_parts, 1, 1);
    return {};
  }

  // --- Mounting

  /** Writes the volume blocks, so that no older write can come through any more, and finds what is there. */
  [[nodiscard]] reloco::result<void> remount() noexcept {
    is_sure_ = false;
    in_window_.reset();
    RELOCO_RETURN_IF_ERROR(read_volume());
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t counter, volume_.device(0).write_counter());
    epoch_ = counter;
    read_only_ = false;
    for (std::size_t r = volume_.regions(); r-- != 0;) {
      const auto written = write_volume(r, completed_);
      if (!written && written.error() == reloco::error::no_space)
        read_only_ = true; // it takes nothing any more, so nothing older either
      else if (!written)
        return written;
    }
    number_ = 1;
    RELOCO_RETURN_IF_ERROR(read_table());
    judge_records();
    space_.bits.fill(std::byte{0});
    free_blocks_ = data_blocks();
    RELOCO_RETURN_IF_ERROR(read_files());
    RELOCO_RETURN_IF_ERROR(check_names());
    is_sure_ = true;
    return {};
  }
  /** Calls @p f with the number of each record and its bytes, which are decrypted. */
  template <typename F> [[nodiscard]] reloco::result<void> each_record(F f) noexcept {
    for (std::size_t s = 0; s < records_;) {
      const std::size_t n = std::min(at_once(), records_ - s);
      const auto first = static_cast<std::uint16_t>(slot_block(s));
      RELOCO_RETURN_IF_ERROR(volume_.device(0).read(first, space_.piece.first(n * block), space_.frames));
      for (std::size_t i = 0; i < n; ++i) {
        const bytes b = space_.piece.subspan(i * block, block);
        RELOCO_RETURN_IF_ERROR(decrypt_record(b));
        RELOCO_RETURN_IF_ERROR(f(s + i, record(b)));
      }
      s += n;
    }
    return {};
  }
  /** First all numbers. `link` is the file that the record has ended, for now. */
  [[nodiscard]] reloco::result<void> read_table() noexcept {
    next_file_ = 1;
    return each_record([this](std::size_t slot, const record &r) noexcept -> reloco::result<void> {
      rpmb_file_entry &e = entry(slot);
      e = rpmb_file_entry();
      if (r.kind() == kind_free)
        return {};
      if (r.file() == 0xFFFF'FFFFU || r.epoch() >= epoch_) // what is written from now on is later than all others
        return reloco::unexpected(reloco::error::bad_message);
      e.file = r.file();
      e.epoch = r.epoch();
      e.number = r.number() & (numbers - 1);
      e.link = r.ends();
      e.become(r.change() > completed_    ? state_type::torn
               : r.kind() == kind_removal ? state_type::removal
                                          : state_type::live);
      next_file_ = std::max(next_file_, r.file() + 1);
      return {};
    });
  }
  /** Which records do not count because of a newer one. */
  void judge_records() noexcept {
    for (std::size_t s = 0; s < records_; ++s) {
      rpmb_file_entry &e = entry(s);
      if (e.state() != state_type::live && e.state() != state_type::removal)
        continue;
      for (std::size_t n = 0; n < records_; ++n) {
        const rpmb_file_entry &newer = entry(n);
        if (newer.state() != state_type::free && newer.state() != state_type::torn && newer.order() > e.order() &&
            (newer.file == e.file || newer.link == e.file)) {
          e.become(state_type::stale);
          break;
        }
      }
    }
  }
  /** Then, for the files that count, names and blocks. */
  [[nodiscard]] reloco::result<void> read_files() noexcept {
    return each_record([this](std::size_t slot, const record &r) noexcept -> reloco::result<void> {
      if (entry(slot).state() != state_type::live)
        return {};
      entry(slot).link = hash(r.name());
      std::size_t parts = 0;
      for (std::uint32_t i = 0; i < r.blocks(); ++parts) {
        RELOCO_ASSIGN_OR_RETURN(const part p, part_of(r, parts));
        if (p.count > r.blocks() - i || !take(p))
          return reloco::unexpected(reloco::error::bad_message);
        i += p.count;
      }
      const bool exact = r.form() == form_list ? (parts + per_list - 1) / per_list == r.part(0).count && take(r.part(0))
                                               : parts == r.parts();
      return exact ? reloco::result<void>() : reloco::unexpected(reloco::error::bad_message);
    });
  }
  /** No two files have one name. */
  [[nodiscard]] reloco::result<void> check_names() noexcept {
    for (std::size_t a = 0; a < records_; ++a) {
      if (entry(a).state() != state_type::live)
        continue;
      for (std::size_t b = a + 1; b < records_; ++b) {
        if (entry(b).state() != state_type::live || entry(b).link != entry(a).link)
          continue;
        RELOCO_RETURN_IF_ERROR(read_record(a, old()));
        RELOCO_RETURN_IF_ERROR(read_record(b, fresh()));
        if (record(old()).name().compare(record(fresh()).name()) == 0)
          return reloco::unexpected(reloco::error::bad_message);
      }
    }
    return {};
  }

  // --- Several files

  /** One file of a change of several; without @p data it will be gone. */
  [[nodiscard]] reloco::result<void> store_torn(reloco::string_view name,
                                                const reloco::optional<const_bytes> &data) noexcept {
    RELOCO_RETURN_IF_ERROR(check_name(name));
    RELOCO_ASSIGN_OR_RETURN(const auto again, find(name, state_type::torn));
    RELOCO_ASSIGN_OR_RETURN(const auto slot, find(name));
    const std::uint32_t file = slot ? entry(*slot).file : 0;
    for (std::size_t s = 0; slot && s < records_; ++s)
      if (s != *slot && entry(s).file == file)
        return reloco::unexpected(reloco::error::already_exists);
    if (again)
      return reloco::unexpected(reloco::error::already_exists);
    if (!data && !slot)
      return reloco::unexpected(reloco::error::not_found);
    const auto to = first_in(state_type::free);
    if (!to)
      return reloco::unexpected(reloco::error::no_space);
    if (!data) {
      fresh().fill(std::byte{0});
      store(fresh(), at_kind, 1, kind_removal);
      store(fresh(), at_file, 4, file);
      store(fresh(), at_change, 4, completed_ + 1);
      return write_record(*to, state_type::torn_removal, 0);
    }
    if (data->size() > 0xFFFF'FFFFU - block)
      return reloco::unexpected(reloco::error::file_too_large);
    request q;
    q.name = name;
    q.data = *data;
    q.size = static_cast<std::uint32_t>(data->size());
    q.change = completed_ + 1;
    q.file = slot ? file : next_file_++;
    return store_file(q, *to, reloco::nullopt);
  }
  /** Makes all records of the change count. After an error, `transaction` has the volume mounted again. */
  [[nodiscard]] reloco::result<void> complete() noexcept {
    RELOCO_RETURN_IF_ERROR(write_volume(0, completed_ + 1));
    ++completed_;
    for (std::size_t s = 0; s < records_; ++s) {
      const bool removes = entry(s).state() == state_type::torn_removal;
      if (!removes && entry(s).state() != state_type::torn)
        continue;
      for (std::size_t o = 0; o < records_; ++o)
        if (entry(o).state() == state_type::live && entry(o).file == entry(s).file)
          retire(o);
      entry(s).become(removes ? state_type::removal : state_type::live);
    }
    return {};
  }

  rpmb_volume<Rpmb> volume_;
  Cipher &cipher_;
  rpmb_files_space space_;
  reloco::array<std::byte, id_size> id_{};
  reloco::array<std::byte, check_size> check_{};
  std::size_t records_ = 0;
  std::uint32_t epoch_ = 0;     // with a number, never the same again
  std::uint32_t number_ = 1;    // the next one
  std::uint32_t completed_ = 0; // the last change of several files
  std::uint32_t next_file_ = 1;
  std::uint32_t free_blocks_ = 0;
  std::size_t parts_ = 0;              // in space_.list
  reloco::optional<part> in_window_{}; // which block of a list window() has
  bool has_too_many_parts_ = false;    // the last file that was written would have
  bool is_known_ = false;              // there is a volume
  bool is_sure_ = false;               // memory says what the device has
  bool read_only_ = false;
  bool is_open_ = false; // a transaction is
};

/** @brief A change of several files. Without `commit`, nothing of it is done. */
template <typename Rpmb, typename Cipher, std::uint32_t Numbers>
class RELOCO_POINTER rpmb_files<Rpmb, Cipher, Numbers>::transaction {
public:
  transaction(transaction &&other) noexcept
      : files_(std::move(other.files_)), has_failed_(other.has_failed_), count_(other.count_) {
    other.files_.reset();
  }
  transaction(const transaction &) = delete;
  transaction &operator=(const transaction &) = delete;
  transaction &operator=(transaction &&) = delete;
  ~transaction() {
    if (files_)
      end(count_ == 0 && !has_failed_);
  }

  /** @brief As `rpmb_files::put`. `already_exists` if this change has the file already. After any other error, nothing
   * of the change can be done. */
  [[nodiscard]] reloco::result<void> put(reloco::string_view name, reloco::span<const std::byte> data) noexcept {
    return add(name, reloco::optional<reloco::span<const std::byte>>(data));
  }
  /** @brief `not_found` if there is no such file. */
  [[nodiscard]] reloco::result<void> remove(reloco::string_view name) noexcept { return add(name, reloco::nullopt); }

  /** @brief The files as they were before, to read them. Only until `commit`. */
  [[nodiscard]] rpmb_files &files() noexcept RELOCO_LIFETIMEBOUND { return *files_; }

  /** @brief Does all of it. After an error, all of it is done or nothing. */
  [[nodiscard]] reloco::result<void> commit() noexcept {
    if (!files_ || has_failed_ || !files_->is_sure_)
      return reloco::unexpected(reloco::error::invalid_state);
    const auto done = count_ != 0 ? files_->complete() : reloco::result<void>();
    end(done.has_value());
    files_.reset();
    return done;
  }

private:
  friend rpmb_files;
  explicit transaction(rpmb_files &files RELOCO_LIFETIMEBOUND) noexcept : files_(files) { files.is_open_ = true; }

  [[nodiscard]] reloco::result<void> add(reloco::string_view name,
                                         const reloco::optional<reloco::span<const std::byte>> &data) noexcept {
    if (!files_ || has_failed_ || !files_->is_sure_)
      return reloco::unexpected(reloco::error::invalid_state);
    const auto r = files_->store_torn(name, data);
    if (r)
      ++count_;
    else if (r.error() != reloco::error::already_exists && r.error() != reloco::error::not_found)
      has_failed_ = true;
    return r;
  }
  void end(bool is_sure) noexcept {
    files_->is_open_ = false;
    files_->is_sure_ = files_->is_sure_ && is_sure;
  }

  reloco::optional<rpmb_files &> files_;
  bool has_failed_ = false;
  std::size_t count_ = 0;
};

} // namespace structo::fs
