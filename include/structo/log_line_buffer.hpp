// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file log_line_buffer.hpp
 * @brief Fixed-size line buffer that slices a character stream into log records.
 *
 * Meant for printf-like front-ends that emit text in pieces. The piece boundaries are arbitrary; the buffer
 * joins them and forwards **one log record per line** to an upstream `extended_log_sink`. The terminating
 * newline is never part of the record text.
 *
 * The buffer holds no locks and does no synchronization: give each execution context its own instance
 * (`thread_local`, or one per CPU used with preemption disabled). There is no allocation.
 *
 * All behaviour lives in the non-template @ref log_line_buffer_base, so code that does not care where the
 * storage is can take a @ref log_line_buffer_ref (type erasure, chosen at run time by context):
 *  - @ref log_line_buffer<N>: `N` bytes of inline storage (compile-time capacity),
 *  - @ref outline_log_line_buffer: storage is a caller-owned raw C array (e.g. in a per-CPU structure).
 *
 * A record is sent upstream when
 *  - a `'\n'` arrives (the text before it; an empty line yields an empty record),
 *  - the buffer is full and more text of the same line arrives (the line is split, no newline implied), or
 *  - @ref log_line_buffer::flush is called with a partial line pending.
 *
 * Level, logger name, source location and @ref microfmt::log::log_meta are chosen by the caller and apply to
 * the records emitted afterwards. Changing the level, logger name or metadata while a partial line is
 * pending first sends that partial line with its old settings, so one record never mixes settings.
 *
 * @code
 * // One buffer per thread; 160 bytes per line before it is split. 'upstream' is any extended_log_sink,
 * // e.g. fanout.as_sink().
 * thread_local structo::log_line_buffer<160> line;
 * line.set_upstream(upstream);
 * line.set_logger_name("kern");                       // must outlive the buffer (string literal)
 * line.set_level(microfmt::log::level::info);         // severity of the records that follow
 * microfmt::log::log_meta meta;
 * meta.set(microfmt::log::log_flag::can_wait);        // thread context: the upstream may block
 * line.set_meta(meta);
 *
 * line.write("partial ");                             // buffered, nothing emitted yet
 * line.write("line\nsecond");                         // emits "partial line"; "second" stays buffered
 * line.print("{} items\n", 3);                        // microfmt formatting; emits "second3 items"
 * line.flush();                                       // emits any pending partial line, flushes upstream
 * @endcode
 */

#include <algorithm>
#include <cstddef>
#include <microfmt/log/extended_sink.hpp>
#include <microfmt/microfmt.hpp>
#include <reloco/array.hpp>
#include <reloco/call_location.hpp>
#include <reloco/detail/assert.hpp>
#include <reloco/mem.hpp>
#include <reloco/optional.hpp>
#include <reloco/optional_ref.hpp>
#include <reloco/span.hpp>

#if __cplusplus < 202002L && !defined(_MSVC_LANG)
#error "structo/log_line_buffer.hpp needs C++20 (microfmt's extended log sinks use concepts)"
#endif

namespace structo {

/**
 * @brief Storage-agnostic line-slicing logic; see the file comment. Not constructible directly: use
 * @ref log_line_buffer or @ref outline_log_line_buffer, and pass it around as @ref log_line_buffer_ref (or by
 * reference to this class).
 */
class RELOCO_POINTER log_line_buffer_base {
public:
  log_line_buffer_base(const log_line_buffer_base &) = delete;
  log_line_buffer_base &operator=(const log_line_buffer_base &) = delete;

  /** @brief Maximum text bytes per record (the storage size). */
  [[nodiscard]] std::size_t capacity() const noexcept { return storage_.size(); }

  /** @brief Selects the sink records go to. A pending partial line is sent to the old one first. */
  void set_upstream(microfmt::log::extended_log_sink upstream RELOCO_LIFETIME_CAPTURE_BY_THIS) & noexcept {
    emit_pending();
    upstream_ = upstream;
  }

  /** @brief Severity of the following records. Sends a pending partial line first if it changes. */
  void set_level(microfmt::log::level lvl) & noexcept {
    if (lvl != lvl_) {
      emit_pending();
      lvl_ = lvl;
    }
  }

  /** @brief Logger name of the following records; the text must outlive the buffer. Flushes a partial line if it
   * changes. */
  void set_logger_name(microfmt::string_view name RELOCO_LIFETIME_CAPTURE_BY_THIS) & noexcept {
    if (name != name_) {
      emit_pending();
      name_ = name;
    }
  }

  /** @brief Execution-context metadata of the following records. Sends a pending partial line first if it changes. */
  void set_meta(const microfmt::log::log_meta &meta) & noexcept {
    if (meta.pid != meta_.pid || meta.tid != meta_.tid || meta.cpu != meta_.cpu || meta.flags != meta_.flags) {
      emit_pending();
      meta_ = meta;
    }
  }

  /** @brief Source location stamped on records emitted from now on (a partial line gets the latest one). */
  void set_location(reloco::call_location_ref loc) & noexcept { loc_ = loc; }

  /** @brief Bytes of the line currently buffered. */
  [[nodiscard]] std::size_t pending() const noexcept { return len_; }

  /** @brief Appends @p text, emitting a record for every completed line. */
  void write(microfmt::string_view text) & noexcept {
    while (!text.empty()) {
      const std::size_t nl = text.find('\n');
      append(nl == microfmt::string_view::npos ? text : text.substr(0, nl));
      if (nl == microfmt::string_view::npos) {
        return;
      }
      emit(); // a newline always ends a line, even an empty one
      text.remove_prefix(nl + 1);
    }
  }

  /** @brief Appends one character. */
  void put(char c) & noexcept {
    if (c == '\n') {
      emit();
      return;
    }
    if (len_ == storage_.size()) {
      emit();
    }
    storage_[len_++] = c;
  }

  /** @brief Formats with microfmt straight into the buffer (`"{}"` placeholders), e.g. `print("{} items\n", n)`. */
  template <typename... Args> void print(microfmt::string_view fmt, const Args &...args) & noexcept {
    const microfmt::sink s = as_sink();
    microfmt::format_to(s, fmt, args...);
  }

  /** @brief `microfmt::sink` adapter writing into this buffer; must not outlive it. */
  [[nodiscard]] microfmt::sink as_sink() & noexcept RELOCO_LIFETIMEBOUND {
    return reloco::sink::to<&log_line_buffer_base::write>(*this);
  }

  /** @brief Sends a pending partial line upstream, then flushes the upstream sink. */
  void flush() & noexcept {
    emit_pending();
    upstream_.flush();
  }

protected:
  log_line_buffer_base() noexcept = default;
  ~log_line_buffer_base() = default;

  /** @brief Selects the (non-empty) storage; called once by the derived constructor. */
  void bind(reloco::span<char> storage RELOCO_LIFETIME_CAPTURE_BY_THIS) & noexcept {
    RELOCO_ASSERT(!storage.empty(), "log_line_buffer needs non-empty storage");
    storage_ = storage;
  }

private:
  void emit_pending() & noexcept {
    if (len_ != 0) {
      emit();
    }
  }

  // Appends text that contains no newline, splitting into records whenever the buffer is already full.
  void append(microfmt::string_view text) & noexcept {
    while (!text.empty() && !storage_.empty()) {
      if (len_ == storage_.size()) {
        emit();
      }
      const std::size_t n = std::min(text.size(), storage_.size() - len_);
      const reloco::span<char> room = storage_.subspan(len_, n);
      room.copy_from(reloco::span<const char>(text).first(n));
      len_ += n;
      text.remove_prefix(n);
    }
  }

  void emit() & noexcept {
    microfmt::log::extended_log_msg msg;
    msg.logger_name = microfmt::string_view(name_.data(), name_.size());
    msg.lvl = lvl_;
    msg.payload = microfmt::string_view(reloco::span<const char>(storage_).first(len_));
    msg.loc = loc_;
    msg.meta = meta_;
    len_ = 0; // payload stays valid: the upstream is done with it when log() returns
    upstream_.log(msg);
  }

  microfmt::log::extended_log_sink upstream_{};
  reloco::span<char> storage_{};
  std::size_t len_{0};
  microfmt::string_view name_{};
  microfmt::log::level lvl_{microfmt::log::level::info};
  microfmt::log::log_meta meta_{};
  reloco::call_location_ref loc_{};
};

/**
 * @brief Line buffer with `Capacity` bytes of inline storage.
 * @tparam Capacity Maximum bytes of one record's text (longer lines are split). Must be > 0.
 */
template <std::size_t Capacity> class RELOCO_OWNER log_line_buffer : public log_line_buffer_base {
  static_assert(Capacity > 0, "log_line_buffer needs a non-zero capacity");

public:
  log_line_buffer() noexcept {
    // A self-reference of a pinned object: the base keeps a view of this object's own inline_.
    RELOCO_UNSAFE("inline_ is this object's own storage, reached only through storage_; the object does not move "
                  "(copy and move deleted) and the base never reads storage_ once the derived part is destroyed") {
      const reloco::span<char> own = reloco::unsafe_unbound(reloco::span<char>(inline_));
      bind(own);
    }
  }

  /** @param upstream Sink receiving the records (a cheap handle; copied). */
  explicit log_line_buffer(microfmt::log::extended_log_sink upstream RELOCO_LIFETIMEBOUND) noexcept
      : log_line_buffer() {
    set_upstream(upstream);
  }

private:
  reloco::array<char, Capacity> inline_{};
};

/**
 * @brief Line buffer over caller-owned storage given as a raw C array (e.g. a member of a per-CPU structure).
 * The array must outlive the buffer and be used only through it.
 */
class outline_log_line_buffer : public log_line_buffer_base {
public:
  /** @param storage Raw C array; its size is the maximum text bytes per record. */
  template <std::size_t N>
  explicit outline_log_line_buffer(RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY_THIS char (&storage)[N]) noexcept {
    static_assert(N > 0, "outline_log_line_buffer needs a non-empty array");
    bind(reloco::span<char>(storage));
  }

  template <std::size_t N>
  outline_log_line_buffer(RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY_THIS char (&storage)[N],
                          microfmt::log::extended_log_sink upstream RELOCO_LIFETIMEBOUND) noexcept
      : outline_log_line_buffer(storage) {
    set_upstream(upstream);
  }
};

/**
 * @brief Rebindable, copyable, type-erased handle to any @ref log_line_buffer_base (inline or outline), for
 * code that picks the buffer by context (thread, IRQ, per-CPU). Forwards the whole API; it does not own the
 * buffer, which must outlive it.
 */
class RELOCO_POINTER log_line_buffer_ref {
public:
  constexpr log_line_buffer_ref() noexcept = default;
  explicit log_line_buffer_ref(log_line_buffer_base &buf RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept
      : buf_(buf) {}
  log_line_buffer_ref(log_line_buffer_base &&) = delete; // a temporary would dangle

  [[nodiscard]] explicit operator bool() const noexcept { return buf_.has_value(); }

  /** @brief The referenced buffer, if any. */
  [[nodiscard]] reloco::optional<log_line_buffer_base &> get() const noexcept { return buf_; }

  // Every forwarding call below is a no-op on an empty reference (as_sink() returns a sink that discards). The
  // mutating ones take the handle mutably, as Rust's `&mut self` on a `&mut` the handle holds.
  void set_upstream(microfmt::log::extended_log_sink u RELOCO_LIFETIME_CAPTURE_BY_THIS) & noexcept {
    if (buf_)
      buf_->set_upstream(u);
  }
  void set_level(microfmt::log::level l) & noexcept {
    if (buf_)
      buf_->set_level(l);
  }
  void set_logger_name(microfmt::string_view n RELOCO_LIFETIME_CAPTURE_BY_THIS) & noexcept {
    if (buf_)
      buf_->set_logger_name(n);
  }
  void set_meta(const microfmt::log::log_meta &m) & noexcept {
    if (buf_)
      buf_->set_meta(m);
  }
  void set_location(reloco::call_location_ref l) & noexcept {
    if (buf_)
      buf_->set_location(l);
  }
  [[nodiscard]] std::size_t pending() const noexcept { return buf_ ? buf_->pending() : 0; }
  [[nodiscard]] std::size_t capacity() const noexcept { return buf_ ? buf_->capacity() : 0; }
  void write(microfmt::string_view t) & noexcept {
    if (buf_)
      buf_->write(t);
  }
  void put(char c) & noexcept {
    if (buf_)
      buf_->put(c);
  }
  template <typename... Args> void print(microfmt::string_view fmt, const Args &...args) & noexcept {
    if (buf_)
      buf_->print(fmt, args...);
  }
  [[nodiscard]] microfmt::sink as_sink() & noexcept RELOCO_LIFETIMEBOUND {
    return buf_ ? buf_->as_sink() : microfmt::sink{};
  }
  void flush() & noexcept {
    if (buf_)
      buf_->flush();
  }

private:
  reloco::optional<log_line_buffer_base &> buf_{};
};

} // namespace structo
