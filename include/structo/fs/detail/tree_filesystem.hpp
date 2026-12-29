// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

// What the read-only filesystems share: paths with "..", and symbolic links without recursion; the table of what is
// open; the functions of filesystem_traits; and reads of any size from a disk of blocks.
//
// A filesystem derives from tree_filesystem<Reader>, whose Reader has, all noexcept:
//
//   using node; using cursor;                                       // node has file_type type; std::uint64_t size;
//   std::uint64_t root() const;                                     // a number for each file and directory
//   result<node> load(std::uint64_t id);
//   result<std::size_t> read(node &n, std::uint64_t at, span<std::byte> out);  // at < n.size; may keep notes in n
//   result<std::size_t> read_link(node &n, span<char> out);         // all of it, or capacity_exceeded
//   result<optional<std::uint64_t>> next(node &dir, cursor &at, dir_entry &out);
//                                                       // the number of the next one, without "." and ".."; sets name
//                                                       and type

#include <structo/fs/filesystem_ref.hpp>
#include <structo/hw/block_device_ref.hpp>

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

namespace structo::fs::detail {

using namespace reloco;

/** @brief The little-endian number at @p at, which is there. */
template <typename T> [[nodiscard]] T le_at(span<const std::byte> b, std::size_t at) noexcept {
  T v = 0;
  for (std::size_t i = sizeof(T); i-- > 0;) {
    v = static_cast<T>(static_cast<T>(v << 7U << 1U) | std::to_integer<T>(b[at + i]));
  }
  return v;
}

/** @brief Reads bytes at any place of a disk, and keeps the last block that was only read in part. */
class RELOCO_POINTER byte_source {
public:
  byte_source(hw::block_device_ref dev RELOCO_LIFETIMEBOUND, span<std::byte> block RELOCO_LIFETIMEBOUND) noexcept
      : dev_(dev), block_(block) {}

  /** @brief Whether there is a disk and a buffer for one of its blocks. */
  [[nodiscard]] bool usable() const noexcept { return dev_.block_size() != 0 && block_.size() >= dev_.block_size(); }
  [[nodiscard]] std::size_t block_size() const noexcept { return dev_.block_size(); }
  [[nodiscard]] std::uint64_t size() const noexcept { return dev_.size_bytes(); }

  [[nodiscard]] result<void> read(std::uint64_t at, span<std::byte> out) noexcept {
    if (at > size() || out.size() > size() - at) {
      return reloco::unexpected(error::io_error); // the filesystem says it is there
    }
    const std::size_t bs = block_size();
    while (!out.empty()) {
      const std::uint64_t lba = at / bs;
      const auto within = static_cast<std::size_t>(at % bs);
      std::size_t n = 0;
      if (within == 0 && out.size() >= bs) {
        n = out.size() - out.size() % bs;
        RELOCO_RETURN_IF_ERROR(dev_.try_read_blocks(lba, out.first(n)));
      } else {
        if (held_ != lba) {
          held_.reset();
          RELOCO_RETURN_IF_ERROR(dev_.try_read_blocks(lba, block_.first(bs)));
          held_ = lba;
        }
        n = std::min(bs - within, out.size());
        out.first(n).copy_from(block_.subspan(within, n));
      }
      at += n;
      out = out.subspan(n);
    }
    return {};
  }

private:
  hw::block_device_ref dev_;
  span<std::byte> block_;
  optional<std::uint64_t> held_{};
};

/** @brief The first @p size bytes of the name of @p e, to be written. */
[[nodiscard]] inline span<std::byte> name_room(dir_entry &e RELOCO_LIFETIMEBOUND, std::size_t size) noexcept {
  return e.name.as_span().first(size).as_writable_bytes();
}

struct tree_access;

template <typename Reader> class tree_filesystem {
  using node = typename Reader::node;
  using cursor = typename Reader::cursor;

public:
  static constexpr std::size_t max_open_objects = 8;   ///< Files and directories that are open.
  static constexpr std::size_t max_depth = 32;         ///< Directories in one another, in a path.
  static constexpr unsigned max_links = 16;            ///< Symbolic links that are followed for a path.
  static constexpr std::size_t max_link_length = 1024; ///< Of the target of a link, and the rest of a link before it.

  tree_filesystem(const tree_filesystem &) = delete;
  tree_filesystem &operator=(const tree_filesystem &) = delete;

  /** @brief Files and directories that are open now. */
  [[nodiscard]] std::size_t open_count() const noexcept {
    std::size_t n = 0;
    for (const slot &s : slots_) {
      n += s.used ? 1U : 0U;
    }
    return n;
  }

protected:
  explicit tree_filesystem(Reader reader RELOCO_LIFETIMEBOUND) noexcept : reader_(reader) {}
  ~tree_filesystem() = default;

  /** @brief What @p path leads to, also through links. */
  [[nodiscard]] result<node> resolve(string_view path) noexcept {
    depth_ = 0;
    parents_[0] = reader_.root();
    link_at_ = max_link_length;
    unsigned links = 0;
    RELOCO_ASSIGN_OR_RETURN(node at, reader_.load(parents_[0]));
    for (;;) {
      RELOCO_ASSIGN_OR_RETURN(const step s, next_step(path, at));
      if (s == step::end) {
        return at;
      }
      if (s == step::same) {
        continue;
      }
      if (s == step::up) {
        depth_ -= depth_ != 0 ? 1U : 0U;
        RELOCO_ASSIGN_OR_RETURN(at, reader_.load(parents_[depth_]));
        continue;
      }
      if (at.type == file_type::symlink) {
        if (++links > max_links) {
          return reloco::unexpected(error::invalid_argument);
        }
        RELOCO_RETURN_IF_ERROR(follow(at));
        RELOCO_ASSIGN_OR_RETURN(at, reader_.load(parents_[depth_]));
        continue;
      }
      if (at.type == file_type::directory) {
        if (depth_ + 1 == max_depth) {
          return reloco::unexpected(error::capacity_exceeded);
        }
        parents_[++depth_] = found_;
      }
    }
  }

  Reader reader_;

private:
  friend struct tree_access;

  struct slot {
    bool used{false};
    node what{};
    cursor at{};
  };

  /** @brief The next part of a path, which is removed from it; empty at the end. */
  [[nodiscard]] static string_view take_part(string_view &path) noexcept {
    std::size_t from = 0;
    while (from < path.size() && path[from] == '/') {
      ++from;
    }
    std::size_t to = from;
    while (to < path.size() && path[to] != '/') {
      ++to;
    }
    const string_view part = path.substr(from, to - from);
    path = path.substr(to);
    return part;
  }

  enum class step : std::uint8_t { end, same, up, down };
  /** @brief Takes a part of the links, or else of @p path, and finds it in @p dir, which it replaces. */
  [[nodiscard]] RELOCO_NOINLINE result<step> next_step(string_view &path, node &dir) noexcept {
    string_view link(link_.as_span().subspan(link_at_));
    string_view part = take_part(link);
    link_at_ = max_link_length - link.size();
    if (part.empty()) {
      part = take_part(path);
    }
    if (part.empty()) {
      return step::end;
    }
    if (dir.type != file_type::directory) {
      return reloco::unexpected(error::invalid_argument);
    }
    if (part == ".") {
      return step::same;
    }
    if (part == "..") {
      return step::up;
    }
    if (part.size() > max_name_length) {
      return reloco::unexpected(error::not_found);
    }
    RELOCO_ASSIGN_OR_RETURN(found_, find(reader_, dir, part));
    RELOCO_ASSIGN_OR_RETURN(dir, reader_.load(found_));
    return step::down;
  }
  /** @brief The number of what is called @p name in the directory @p dir. */
  [[nodiscard]] RELOCO_NOINLINE static result<std::uint64_t> find(Reader &reader, node &dir,
                                                                  string_view name) noexcept {
    cursor at{};
    dir_entry e;
    for (;;) {
      RELOCO_ASSIGN_OR_RETURN(const optional<std::uint64_t> id, reader.next(dir, at, e));
      if (!id.has_value()) {
        return reloco::unexpected(error::not_found);
      }
      if (e.name_view() == name) {
        return *id;
      }
    }
  }
  /** @brief Puts what the link @p link says in front of what is left of the last one. */
  [[nodiscard]] RELOCO_NOINLINE result<void> follow(node &link) noexcept {
    if (link.size == 0 || link.size >= link_at_) {
      return reloco::unexpected(link.size == 0 ? error::invalid_argument : error::capacity_exceeded);
    }
    const auto size = static_cast<std::size_t>(link.size);
    const std::size_t from = link_at_ - size - 1;
    RELOCO_ASSIGN_OR_RETURN(const std::size_t got, reader_.read_link(link, link_.as_span().subspan(from, size)));
    if (got != size) {
      return reloco::unexpected(error::io_error);
    }
    link_[from + size] = '/';
    link_at_ = from;
    if (link_[from] == '/') {
      depth_ = 0;
    }
    return {};
  }

  [[nodiscard]] result<fs_handle> open(string_view path, bool directory) noexcept {
    std::size_t i = 0;
    while (i < slots_.size() && slots_[i].used) {
      ++i;
    }
    if (i == slots_.size()) {
      return reloco::unexpected(error::busy);
    }
    RELOCO_ASSIGN_OR_RETURN(const node what, resolve(path));
    if ((what.type == file_type::directory) != directory) {
      return reloco::unexpected(error::invalid_argument);
    }
    slots_[i] = slot{true, what, cursor{}};
    return static_cast<fs_handle>(i + 1);
  }
  [[nodiscard]] result<std::size_t> index_of(fs_handle h) const noexcept {
    if (h == 0 || h > slots_.size() || !slots_[static_cast<std::size_t>(h - 1)].used) {
      return reloco::unexpected(error::invalid_argument);
    }
    return static_cast<std::size_t>(h - 1);
  }

  array<slot, max_open_objects> slots_{};
  array<std::uint64_t, max_depth> parents_{}; // of the path that is being resolved
  array<char, max_link_length> link_{};       // its end, from link_at_: what links have put before the path
  std::size_t link_at_{max_link_length};
  std::size_t depth_{0};
  std::uint64_t found_{0}; // what the last part of the path is
};

/** @brief Friend of every `tree_filesystem`: what `tree_traits` does. */
struct tree_access {
  template <typename Reader>
  static result<fs_handle> open(tree_filesystem<Reader> &f, string_view path, bool directory) noexcept {
    return f.open(path, directory);
  }
  template <typename Reader> static result<void> close(tree_filesystem<Reader> &f, fs_handle h) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::size_t i, f.index_of(h));
    f.slots_[i].used = false;
    return {};
  }
  template <typename Reader>
  static result<std::size_t> read(tree_filesystem<Reader> &f, fs_handle h, std::uint64_t at,
                                  span<std::byte> out) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::size_t i, f.index_of(h));
    auto &what = f.slots_[i].what;
    if (what.type != file_type::regular) {
      return reloco::unexpected(error::invalid_argument);
    }
    if (at >= what.size || out.empty()) {
      return std::size_t{0};
    }
    const std::uint64_t left = what.size - at;
    return f.reader_.read(what, at, out.first(static_cast<std::size_t>(std::min<std::uint64_t>(out.size(), left))));
  }
  template <typename Reader>
  static result<bool> read_dir(tree_filesystem<Reader> &f, fs_handle h, dir_entry &out) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::size_t i, f.index_of(h));
    auto &dir = f.slots_[i];
    if (dir.what.type != file_type::directory) {
      return reloco::unexpected(error::invalid_argument);
    }
    out.size = 0;
    RELOCO_ASSIGN_OR_RETURN(const optional<std::uint64_t> id, f.reader_.next(dir.what, dir.at, out));
    if (!id.has_value()) {
      return false;
    }
    if (out.type == file_type::regular) {
      RELOCO_ASSIGN_OR_RETURN(const auto child, f.reader_.load(*id));
      out.size = child.size;
    }
    return true;
  }
  template <typename Reader> static result<file_info> stat(tree_filesystem<Reader> &f, string_view path) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const auto what, f.resolve(path));
    return file_info{what.type, what.size};
  }
  template <typename Reader> static result<file_info> fstat(tree_filesystem<Reader> &f, fs_handle h) noexcept {
    RELOCO_ASSIGN_OR_RETURN(const std::size_t i, f.index_of(h));
    return file_info{f.slots_[i].what.type, f.slots_[i].what.size};
  }
};

/** @brief The functions of `filesystem_traits` for a `tree_filesystem`. */
template <typename Fs> struct tree_traits {
  static result<fs_handle> try_open(Fs &f, string_view path, open_flags flags) noexcept {
    if (flags != open_flags::read) {
      return reloco::unexpected(error::permission_denied);
    }
    return tree_access::open(f, path, false);
  }
  static result<fs_handle> try_open_dir(Fs &f, string_view path) noexcept { return tree_access::open(f, path, true); }
  static result<void> try_close(Fs &f, fs_handle h) noexcept { return tree_access::close(f, h); }
  static result<std::size_t> try_read(Fs &f, fs_handle h, std::uint64_t at, span<std::byte> out) noexcept {
    return tree_access::read(f, h, at, out);
  }
  static result<bool> try_read_dir(Fs &f, fs_handle h, dir_entry &out) noexcept {
    return tree_access::read_dir(f, h, out);
  }
  static result<file_info> try_stat(Fs &f, string_view path) noexcept { return tree_access::stat(f, path); }
  static result<file_info> try_fstat(Fs &f, fs_handle h) noexcept { return tree_access::fstat(f, h); }
};

} // namespace structo::fs::detail
