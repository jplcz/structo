// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file cpio.hpp
 * @brief `structo::fs::cpio_filesystem`: a cpio archive in memory, such as Linux's initramfs, as a read-only
 * filesystem for `filesystem_ref`. Nothing is allocated, and files are not copied.
 *
 * @code
 * const auto n = structo::fs::cpio_filesystem::count_nodes(archive);      // about one for each entry
 * auto nodes = ...;                                                       // span<cpio_node> of *n, from an allocator
 * structo::fs::cpio_filesystem root(archive, nodes);
 * if (auto ok = root.mount(); !ok) ...
 * structo::fs::filesystem_ref fs(root);
 * auto init = root.view("/sbin/init");                                    // where it is in the archive
 * @endcode
 *
 * - The archive has to be unpacked: see `boot/decompress.hpp`.
 * - As in Linux, several archives in a row are one, and a later file takes the place of an earlier one with its name.
 *   Files with several names (hard links) are the same file. Directories that the archive does not mention are made.
 * - Entries behind a link to a directory go there, as when Linux unpacks them.
 * - Finding a name takes as long as the directory is long.
 */

#include <structo/fs/detail/tree_filesystem.hpp>
#include <structo/fs/filesystem_ref.hpp>

#include <reloco/cpio.hpp>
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

/** @brief What a `cpio_filesystem` knows about a file or directory. */
struct RELOCO_POINTER cpio_node {
  reloco::string_view name;
  reloco::span<const std::byte> data;
  std::uint32_t next{0};  ///< In the same directory; 0 for none.
  std::uint32_t child{0}; ///< The first one.
  std::uint32_t last{0};  ///< The last one.
  std::uint32_t inode{0}; ///< Of a file with other names, whose data is still to come.
  file_type type{file_type::directory};
  bool waits{false};
};

namespace detail::cpio {
struct node {
  file_type type{file_type::other};
  std::uint64_t size{0};
  std::uint32_t index{0};
};
struct cursor {
  bool begun{false};
  std::uint32_t index{0};
};
/** @brief A name of an entry, cut behind its first part. */
struct RELOCO_POINTER cut_name {
  string_view part; ///< Empty at the end.
  string_view rest;
};
/** @brief The first part of @p name that is not empty and not ".". */
[[nodiscard]] inline cut_name cut(string_view name RELOCO_LIFETIMEBOUND) noexcept {
  for (;;) {
    std::size_t from = 0;
    while (from < name.size() && name[from] == '/') {
      ++from;
    }
    std::size_t to = from;
    while (to < name.size() && name[to] != '/') {
      ++to;
    }
    const string_view part = name.substr(from, to - from);
    name = name.substr(to);
    if (part != ".") {
      return {part, name};
    }
  }
}

class RELOCO_POINTER reader {
public:
  using node = cpio::node;
  using cursor = cpio::cursor;

  explicit reader(span<cpio_node> nodes RELOCO_LIFETIMEBOUND) noexcept : nodes_(nodes) {}

  [[nodiscard]] result<void> begin() noexcept {
    if (nodes_.empty()) {
      return reloco::unexpected(error::capacity_exceeded);
    }
    nodes_[0] = cpio_node{};
    count_ = 1;
    return {};
  }
  [[nodiscard]] std::size_t count() const noexcept { return count_; }
  [[nodiscard]] file_type type_of(std::uint32_t at) const noexcept { return nodes_[at].type; }
  [[nodiscard]] span<const std::byte> data_of(std::uint32_t at) const noexcept { return nodes_[at].data; }

  /** @brief The node @p name in the directory @p at, which is made if it is not there. */
  [[nodiscard]] result<std::uint32_t> child_of(std::uint32_t at,
                                               string_view name RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    for (std::uint32_t i = nodes_[at].child; i != 0; i = nodes_[i].next) {
      if (nodes_[i].name == name) {
        return i;
      }
    }
    if (count_ == nodes_.size() || count_ == UINT32_MAX) {
      return reloco::unexpected(error::capacity_exceeded);
    }
    const auto made = static_cast<std::uint32_t>(count_++);
    nodes_[made] = cpio_node{};
    nodes_[made].name = name;
    if (nodes_[at].last != 0) {
      nodes_[nodes_[at].last].next = made;
    } else {
      nodes_[at].child = made;
    }
    nodes_[at].last = made;
    return made;
  }

  /** @brief Makes the node @p at what @p e is. */
  [[nodiscard]] result<void> put(std::uint32_t at, cpio_entry e RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    const std::uint32_t kind = e.mode & cpio_mode::kind;
    const file_type type = kind == cpio_mode::directory       ? file_type::directory
                           : kind == cpio_mode::file          ? file_type::regular
                           : kind == cpio_mode::symbolic_link ? file_type::symlink
                                                              : file_type::other;
    cpio_node &n = nodes_[at];
    if (type == file_type::directory || at == 0) {
      if (type != n.type) {
        n = cpio_node{n.name, {}, n.next, 0, 0, 0, type, false};
      }
      return at == 0 && type != file_type::directory ? result<void>(reloco::unexpected(error::invalid_argument))
                                                     : result<void>();
    }
    if (n.child != 0) {
      return reloco::unexpected(error::invalid_argument); // a file in the place of a directory that is used
    }
    n.type = type;
    n.data = e.data;
    n.waits = false;
    if (type == file_type::regular && e.links > 1) {
      if (e.data.empty()) {
        n.inode = e.inode;
        n.waits = true;
      } else {
        for (cpio_node &other : nodes_.first(count_)) { // the last name comes with the data
          if (other.waits && other.inode == e.inode) {
            other.data = e.data;
            other.waits = false;
          }
        }
      }
    }
    return {};
  }
  // What tree_filesystem needs.

  [[nodiscard]] std::uint64_t root() const noexcept { return 0; }
  [[nodiscard]] result<node> load(std::uint64_t id) const noexcept {
    if (id >= count_) {
      return reloco::unexpected(error::invalid_state); // not mounted
    }
    const auto index = static_cast<std::uint32_t>(id);
    return node{nodes_[index].type, nodes_[index].data.size(), index};
  }
  [[nodiscard]] result<std::size_t> read(const node &n, std::uint64_t at, span<std::byte> out) const noexcept {
    out.copy_from(nodes_[n.index].data.subspan(static_cast<std::size_t>(at), out.size()));
    return out.size();
  }
  [[nodiscard]] result<std::size_t> read_link(const node &n, span<char> out) const noexcept {
    std::size_t i = 0;
    for (char &c : out) {
      c = std::to_integer<char>(nodes_[n.index].data[i++]);
    }
    return out.size();
  }
  [[nodiscard]] result<optional<std::uint64_t>> next(const node &dir, cursor &at, dir_entry &out) const noexcept {
    at.index = at.begun ? nodes_[at.index].next : nodes_[dir.index].child;
    at.begun = true; // at the end the index is 0, the root, which has no next one
    if (at.index == 0) {
      return optional<std::uint64_t>();
    }
    const cpio_node &n = nodes_[at.index];
    out.set_name(n.name);
    out.type = n.type;
    return optional<std::uint64_t>(at.index);
  }

private:
  span<cpio_node> nodes_;
  std::size_t count_{0};
};

} // namespace detail::cpio

/** @brief A cpio archive in memory; see the file comment. */
class RELOCO_POINTER cpio_filesystem : public detail::tree_filesystem<detail::cpio::reader> {
public:
  /** @brief Both have to outlive it. */
  cpio_filesystem(reloco::span<const std::byte> archive RELOCO_LIFETIMEBOUND,
                  reloco::span<cpio_node> nodes RELOCO_LIFETIMEBOUND) noexcept
      : tree_filesystem(detail::cpio::reader(nodes)), archive_(archive) {}

  /** @brief How many nodes are enough for @p archive. */
  [[nodiscard]] static reloco::result<std::size_t> count_nodes(reloco::span<const std::byte> archive) noexcept {
    reloco::cpio_reader r(archive);
    std::size_t n = 1; // the root
    reloco::string_view last;
    for (;;) {
      RELOCO_ASSIGN_OR_RETURN(const reloco::optional<reloco::cpio_entry> e, r.next());
      if (!e.has_value()) {
        return n;
      }
      // Directories that the last name was in are there already.
      detail::cpio::cut_name a = detail::cpio::cut(last);
      bool same = true;
      for (auto b = detail::cpio::cut(e->name); !b.part.empty(); b = detail::cpio::cut(b.rest)) {
        same = same && a.part == b.part;
        n += same ? 0U : 1U;
        a = detail::cpio::cut(a.rest);
      }
      last = e->name;
    }
  }

  /** @brief Reads the archive; once, before anything else. `bad_message` for what is no cpio archive,
   * `capacity_exceeded` if there are too few nodes, `invalid_argument` for a name with ".." or in a file. */
  [[nodiscard]] reloco::result<void> mount() noexcept {
    RELOCO_RETURN_IF_ERROR(reader_.begin());
    reloco::cpio_reader r(archive_);
    for (;;) {
      RELOCO_ASSIGN_OR_RETURN(const reloco::optional<reloco::cpio_entry> e, r.next());
      if (!e.has_value()) {
        return {};
      }
      RELOCO_ASSIGN_OR_RETURN(const std::uint32_t at, place_of(e->name));
      RELOCO_RETURN_IF_ERROR(reader_.put(at, *e));
    }
  }

  [[nodiscard]] std::size_t node_count() const noexcept { return reader_.count(); }

  /** @brief The contents of the file @p path, where they are in the archive. */
  [[nodiscard]] reloco::result<reloco::span<const std::byte>>
  view(reloco::string_view path) noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_ASSIGN_OR_RETURN(const detail::cpio::node n, this->resolve(path));
    if (n.type != file_type::regular) {
      return reloco::unexpected(reloco::error::invalid_argument);
    }
    return reader_.data_of(n.index);
  }

private:
  /** @brief The node for the entry @p name, which is made with its directories if it is not there. */
  [[nodiscard]] reloco::result<std::uint32_t>
  place_of(reloco::string_view name RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept {
    std::uint32_t at = 0;
    std::size_t done = 0; // of the name
    for (auto c = detail::cpio::cut(name); !c.part.empty(); c = detail::cpio::cut(c.rest)) {
      if (reader_.type_of(at) == file_type::symlink) { // such as lib/x behind lib -> usr/lib
        RELOCO_ASSIGN_OR_RETURN(const detail::cpio::node to, this->resolve(name.substr(0, done)));
        at = to.index;
      }
      if (c.part == ".." || c.part.size() > max_name_length || reader_.type_of(at) != file_type::directory) {
        return reloco::unexpected(reloco::error::invalid_argument);
      }
      RELOCO_ASSIGN_OR_RETURN(at, reader_.child_of(at, c.part));
      done = name.size() - c.rest.size();
    }
    return at;
  }

  reloco::span<const std::byte> archive_;
};

template <> struct filesystem_traits<cpio_filesystem> : detail::tree_traits<cpio_filesystem> {};

} // namespace structo::fs
