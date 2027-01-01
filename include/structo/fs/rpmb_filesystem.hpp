// SPDX-FileCopyrightText: 2027 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file rpmb_filesystem.hpp
 * @brief `structo::fs::rpmb_filesystem`: the files of an RPMB (`fs/rpmb_files.hpp`) behind a `filesystem_ref`.
 *
 * @code
 * structo::fs::rpmb_filesystem backend(files);                     // `files`: an rpmb_files that is mounted
 * structo::fs::filesystem_ref fs(backend);
 * auto ok = fs.try_write_file("/wifi.key", key);
 * @endcode
 *
 * There is one directory, "/". A path is a name, with or without "/" in front.
 *
 * Each write through a `file` is a change of its own, done when it returns: nothing is kept in memory, so `try_sync`
 * has nothing to do. To replace a file as a whole, use `rpmb_files::put`, or write another one and rename it:
 * `try_write_file` cuts the file first, and a loss of power in between leaves it empty.
 *
 * A file that is open can be renamed, but not removed or replaced by renaming (`busy`).
 */

#include <structo/fs/filesystem_ref.hpp>
#include <structo/fs/rpmb_files.hpp>

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace structo::fs {

/** @brief See the top of this file. @p MaxOpen files and directories can be open at once. */
template <typename Files, std::size_t MaxOpen = 8> class RELOCO_POINTER rpmb_filesystem {
public:
  explicit rpmb_filesystem(Files &files RELOCO_LIFETIMEBOUND) noexcept : files_(files) {}

private:
  friend struct filesystem_traits<rpmb_filesystem>;

  struct open_type {
    reloco::array<char, 64> name{};
    std::uint8_t name_size = 0;
    bool is_directory = false;
    bool appends = false;
    std::size_t cursor = 0; // of a directory

    [[nodiscard]] reloco::string_view view() const noexcept RELOCO_LIFETIMEBOUND {
      return reloco::string_view(reloco::span<const char>(name).first(name_size));
    }
    void call(reloco::string_view n) noexcept {
      name.as_span().first(n.size()).copy_from(reloco::span<const char>(n));
      name_size = static_cast<std::uint8_t>(n.size());
    }
  };

  /** The name in a path; empty for the directory. */
  [[nodiscard]] static reloco::result<reloco::string_view>
  name_in(reloco::string_view path RELOCO_LIFETIMEBOUND) noexcept {
    const reloco::string_view name = path.starts_with('/') ? path.substr(1) : path;
    for (const char c : name)
      if (c == '/')
        return reloco::unexpected(error::not_found); // there are no other directories
    return name.size() <= 64 ? reloco::result<reloco::string_view>(name) : reloco::unexpected(error::name_too_long);
  }
  /** That of a file. */
  [[nodiscard]] static reloco::result<reloco::string_view>
  file_in(reloco::string_view path RELOCO_LIFETIMEBOUND) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const reloco::string_view name, name_in(path));
    return name.empty() ? reloco::result<reloco::string_view>(reloco::unexpected(error::is_a_directory)) : name;
  }
  [[nodiscard]] bool is_open(reloco::string_view name) const noexcept {
    for (const auto &o : open_)
      if (o && !o->is_directory && o->view() == name)
        return true;
    return false;
  }
  [[nodiscard]] reloco::result<fs_handle> take(const open_type &what) noexcept {
    for (std::size_t i = 0; i < MaxOpen; ++i)
      if (!open_[i]) {
        open_[i] = what;
        return fs_handle{i};
      }
    return reloco::unexpected(error::too_many_open_files);
  }
  using table = reloco::array<reloco::optional<open_type>, MaxOpen>;
  /** What is open as @p h: borrows the table only, not the files. */
  [[nodiscard]] static reloco::result<open_type &> at(table &open RELOCO_LIFETIMEBOUND, fs_handle h,
                                                      bool is_directory) noexcept {
    if (h >= MaxOpen || !open[static_cast<std::size_t>(h)] ||
        open[static_cast<std::size_t>(h)]->is_directory != is_directory)
      return reloco::unexpected(error::bad_file_descriptor);
    return *open[static_cast<std::size_t>(h)];
  }

  Files &files_;
  table open_{};
};

template <typename Files, std::size_t MaxOpen> struct filesystem_traits<rpmb_filesystem<Files, MaxOpen>> {
  using backend = rpmb_filesystem<Files, MaxOpen>;
  using open_type = typename backend::open_type;

  static result<fs_handle> try_open(backend &b, string_view path, open_flags flags) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const string_view name, backend::file_in(path));
    const auto size = b.files_.size(name);
    if (!size && (size.error() != error::not_found || !has_flag(flags, open_flags::create)))
      return reloco::unexpected(size.error());
    if (size && has_flag(flags, open_flags::create | open_flags::exclusive))
      return reloco::unexpected(error::already_exists);
    open_type o;
    o.call(name);
    o.appends = has_flag(flags, open_flags::append);
    RELOCO_ASSIGN_OR_RETURN(const fs_handle h, b.take(o));
    const auto made =
        !size || (has_flag(flags, open_flags::truncate) && *size != 0) ? b.files_.put(name, {}) : result<void>();
    if (made)
      return h;
    b.open_[static_cast<std::size_t>(h)].reset();
    return reloco::unexpected(made.error());
  }
  static result<fs_handle> try_open_dir(backend &b, string_view path) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const string_view name, backend::name_in(path));
    if (!name.empty())
      return reloco::unexpected(b.files_.size(name) ? error::not_a_directory : error::not_found);
    open_type o;
    o.is_directory = true;
    return b.take(o);
  }
  static result<void> try_close(backend &b, fs_handle h) noexcept {
    if (h >= MaxOpen || !b.open_[static_cast<std::size_t>(h)])
      return reloco::unexpected(error::bad_file_descriptor);
    b.open_[static_cast<std::size_t>(h)].reset();
    return {};
  }
  static result<std::size_t> try_read(backend &b, fs_handle h, std::uint64_t offset, span<std::byte> dst) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const open_type &o, backend::at(b.open_, h, false));
    return offset > 0xFFFF'FFFFU ? result<std::size_t>(std::size_t{0})
                                 : b.files_.read(o.view(), static_cast<std::uint32_t>(offset), dst);
  }
  static result<bool> try_read_dir(backend &b, fs_handle h, dir_entry &out) noexcept {
    std::size_t cursor = 0;
    {
      RELOCO_ASSIGN_OR_RETURN(const open_type &o, backend::at(b.open_, h, true));
      cursor = o.cursor;
    }
    rpmb_file_info info;
    RELOCO_ASSIGN_OR_RETURN(const bool more, b.files_.next(cursor, info));
    b.open_[static_cast<std::size_t>(h)]->cursor = cursor;
    out.set_name(info.name_view());
    out.type = file_type::regular;
    out.size = info.size;
    return more;
  }
  static result<file_info> try_stat(backend &b, string_view path) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const string_view name, backend::name_in(path));
    if (name.empty())
      return file_info{file_type::directory, 0};
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t size, b.files_.size(name));
    return file_info{file_type::regular, size};
  }
  static result<file_info> try_fstat(backend &b, fs_handle h) noexcept {
    if (backend::at(b.open_, h, true))
      return file_info{file_type::directory, 0};
    RELOCO_ASSIGN_OR_RETURN(const open_type &o, backend::at(b.open_, h, false));
    RELOCO_ASSIGN_OR_RETURN(const std::uint32_t size, b.files_.size(o.view()));
    return file_info{file_type::regular, size};
  }
  static result<std::size_t> try_write(backend &b, fs_handle h, std::uint64_t offset,
                                       span<const std::byte> src) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const open_type &o, backend::at(b.open_, h, false));
    if (o.appends) {
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t size, b.files_.size(o.view()));
      offset = size;
    }
    if (offset > 0xFFFF'FFFFU)
      return reloco::unexpected(error::file_too_large);
    RELOCO_RETURN_IF_ERROR(b.files_.write(o.view(), static_cast<std::uint32_t>(offset), src));
    return src.size();
  }
  static result<void> try_truncate(backend &b, fs_handle h, std::uint64_t size) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const open_type &o, backend::at(b.open_, h, false));
    return size > 0xFFFF'FFFFU ? result<void>(reloco::unexpected(error::file_too_large))
                               : b.files_.resize(o.view(), static_cast<std::uint32_t>(size));
  }
  static result<void> try_sync(backend & /*b*/, fs_handle /*h*/) noexcept { return {}; }
  static result<void> try_sync_all(backend & /*b*/) noexcept { return {}; }
  static result<void> try_remove(backend &b, string_view path) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const string_view name, backend::file_in(path));
    return b.is_open(name) ? result<void>(reloco::unexpected(error::busy)) : b.files_.remove(name);
  }
  static result<void> try_rename(backend &b, string_view from, string_view to) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const string_view old, backend::file_in(from));
    RELOCO_ASSIGN_OR_RETURN(const string_view name, backend::file_in(to));
    if (old != name && b.is_open(name))
      return reloco::unexpected(error::busy);
    RELOCO_RETURN_IF_ERROR(b.files_.rename(old, name));
    for (auto &o : b.open_)
      if (o && !o->is_directory && o->view() == old)
        o->call(name);
    return {};
  }
  static result<filesystem_info> try_statfs(backend &b) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::uint64_t left, b.files_.free_bytes());
    filesystem_info i;
    i.block_size = 256;
    i.total_blocks = b.files_.total_bytes() / 256;
    i.free_blocks = left / 256;
    return i;
  }
  static bool is_read_only(backend &b) noexcept { return b.files_.is_read_only(); }
};

} // namespace structo::fs
