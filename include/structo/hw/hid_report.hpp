// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file hid_report.hpp
 * @brief `structo::hw::hid_decoder`: turns HID reports into `input_event`s, by the device's report descriptor.
 *
 * HID devices describe the layout of their reports themselves, so one decoder serves keyboards, mice, tablets,
 * touchscreens and gamepads, on any transport (USB: `usb/hid.hpp`; also I2C or Bluetooth). Nothing is allocated.
 *
 * @code
 * structo::hw::hid_decoder<> decoder;
 * if (decoder.parse(report_descriptor))                       // bytes read from the device
 *   decoder.decode(report, [&](const structo::hw::input_event &e) noexcept { queue.push(e); });
 * @endcode
 *
 * | In the report | Event |
 * |---|---|
 * | Keyboard page, as a list of keys or a bitmap | `key`, for what changed since the last report |
 * | Button page | `button`: mouse buttons, or `gamepad_*` in a gamepad's or joystick's collection |
 * | X, Y, Z, Rx, Ry, Rz, wheel, AC pan, tip pressure | `rel` if not zero, `abs` if changed |
 * | Hat switch | `button`: `dpad_*` |
 * | Tip switch | `button`: `touch` |
 *
 * The events of a report end with a `sync`. Everything else (media keys, vendor pages, further fingers) is skipped.
 */

#include "input_device_ref.hpp"

#include <reloco/array.hpp>
#include <reloco/error.hpp>
#include <reloco/expected.hpp>
#include <reloco/int_ops.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/optional.hpp>
#include <reloco/span.hpp>

#include <cstddef>
#include <cstdint>

namespace structo::hw {

namespace hid {

/** @brief Usage pages. */
namespace page {
inline constexpr std::uint16_t desktop = 0x01;
inline constexpr std::uint16_t keyboard = 0x07;
inline constexpr std::uint16_t led = 0x08;
inline constexpr std::uint16_t button = 0x09;
inline constexpr std::uint16_t consumer = 0x0C;
inline constexpr std::uint16_t digitizer = 0x0D;
} // namespace page

/** @brief The report descriptors of the boot protocol, for devices whose own cannot be read. */
inline constexpr reloco::array<std::uint8_t, 63> boot_keyboard_descriptor{
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0x95, 0x05, 0x75, 0x01,
    0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02, 0x95, 0x01, 0x75, 0x03, 0x91, 0x01, 0x95, 0x06,
    0x75, 0x08, 0x15, 0x00, 0x25, 0x65, 0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81, 0x00, 0xC0};
inline constexpr reloco::array<std::uint8_t, 50> boot_mouse_descriptor{
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15,
    0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x01, 0x05, 0x01,
    0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x02, 0x81, 0x06, 0xC0, 0xC0};

} // namespace hid

namespace detail {
constexpr std::uint16_t code_of(input_axis a) noexcept { return static_cast<std::uint16_t>(a); }
constexpr std::uint16_t code_of(input_button b) noexcept { return static_cast<std::uint16_t>(b); }
} // namespace detail

/**
 * @brief The layout of a device's reports, and the state needed to tell what changed between them.
 * @tparam MaxFields fields kept. One is a run of equal elements: a key bitmap, an array of keys, an axis.
 */
template <std::size_t MaxFields = 24> class hid_decoder {
public:
  static constexpr std::size_t max_reports = 12; ///< Report IDs of one device.
  static constexpr std::size_t max_keys = 32;    ///< Keys down at the same time.

  /**
   * @brief Reads a report descriptor and forgets the previous device. Errors: `invalid_argument` if it is malformed,
   * `capacity_exceeded` if it has too many fields or report IDs, `unsupported_operation` if no input of it is one the
   * decoder knows.
   */
  [[nodiscard]] reloco::result<void> parse(reloco::span<const std::uint8_t> descriptor) noexcept {
    clear();
    auto r = parse_items(descriptor);
    if (r && capabilities().classes == 0)
      r = reloco::unexpected(reloco::error::unsupported_operation);
    if (!r)
      clear();
    return r;
  }

  /** @brief Whether the reports start with a byte that says which report it is. */
  [[nodiscard]] bool numbered() const noexcept { return report_count_ != 0 && reports_[0].id != 0; }

  /** @brief The size of the longest input report in bytes, with its ID. */
  [[nodiscard]] std::size_t max_input_size() const noexcept {
    std::size_t bits = 0;
    for (std::size_t i = 0; i < report_count_; ++i)
      bits = reports_[i].input_bits > bits ? reports_[i].input_bits : bits;
    return bits == 0 ? 0 : (bits + 7) / 8 + (numbered() ? 1 : 0);
  }

  /** @brief What the device is. The vendor and product are the transport's to fill in. */
  [[nodiscard]] input_capabilities capabilities() const noexcept {
    input_capabilities c;
    for (std::size_t i = 0; i < field_count_; ++i) {
      const field &f = fields_[i];
      if (f.kind == target::key)
        c.classes = c.classes | input_class::keyboard;
      else if (f.gamepad)
        c.classes = c.classes | input_class::gamepad;
      else if (f.kind == target::axis && f.code == detail::code_of(input_axis::x))
        c.classes = c.classes | (f.relative ? input_class::mouse : input_class::tablet);
    }
    return c;
  }

  /** @brief The range of an absolute axis; `error::not_found` if the device has none such. */
  [[nodiscard]] reloco::result<input_abs_info> abs_info(input_axis axis) const noexcept {
    for (std::size_t i = 0; i < field_count_; ++i) {
      const field &f = fields_[i];
      if (f.kind == target::axis && !f.relative && f.code == detail::code_of(axis))
        return input_abs_info{f.min, f.max, 0};
    }
    return reloco::unexpected(reloco::error::not_found);
  }

  /** @brief Reports what @p report changes, through `emit(const input_event &)`. A report cut short gives what it
   * has; one with an unknown ID gives nothing. */
  template <typename Emit> void decode(reloco::span<const std::uint8_t> report, Emit &&emit) noexcept {
    std::uint8_t id = 0;
    if (numbered()) {
      if (report.empty())
        return;
      id = report[0];
      report = report.subspan(1);
    }
    bool any = decode_keys(id, report, emit);
    for (std::size_t i = 0; i < field_count_; ++i) {
      field f = fields_[i];
      if (f.report != id || f.kind == target::key)
        continue;
      const auto raw = read(f, 0, report);
      if (!raw)
        continue;
      const std::int32_t v = *raw;
      if (f.kind == target::hat) {
        // The device chooses the limits, so the differences may need 33 bits.
        const std::int64_t direction = std::int64_t{v} - f.min;
        any = set_hat(v >= f.min && v <= f.max && direction < 8 ? static_cast<std::int32_t>(direction) : 8,
                      std::int64_t{f.max} - f.min == 3, emit) ||
              any;
      } else if (f.kind == target::button) {
        for (std::uint16_t k = 0; k < f.count; ++k)
          if (const auto down = read(f, k, report))
            any = set_button(static_cast<std::uint16_t>(f.code + k), *down != 0, emit) || any;
      } else if (f.relative ? v != 0 : v != f.last || !f.seen) {
        fields_[i].last = v;
        fields_[i].seen = true;
        const auto axis = static_cast<input_axis>(f.code);
        emit(f.relative ? make_rel_event(axis, v) : make_abs_event(axis, v));
        any = true;
      }
    }
    if (any)
      emit(make_sync_event());
  }

  /** @brief Reports every key and button that is down as released: the device is gone. */
  template <typename Emit> void release_all(Emit &&emit) noexcept {
    const bool any = key_count_ != 0 || buttons_ != 0;
    while (key_count_ != 0)
      emit(make_key_event(keys_[--key_count_].usage, input_key_state::released));
    for (std::uint16_t i = 0; i < 32; ++i)
      if ((buttons_ & (std::uint32_t{1} << i)) != 0)
        emit(make_button_event(static_cast<input_button>(i < 16 ? i : i - 16 + 0x100), false));
    buttons_ = 0;
    if (any)
      emit(make_sync_event());
  }

  /**
   * @brief Builds the output report that sets the keyboard LEDs (`input_led` bits). Returns its size with the ID in
   * front, if there is one; `error::unsupported_operation` without LEDs, `error::capacity_exceeded` if
   * @p out is too short.
   */
  [[nodiscard]] reloco::result<std::size_t> led_report(std::uint8_t leds,
                                                       reloco::span<std::uint8_t> out) const noexcept {
    std::size_t size = 0;
    for (std::size_t i = 0; i < led_bits_.size(); ++i) {
      if (led_bits_[i] == no_led)
        continue;
      if (size == 0) {
        for (std::size_t k = 0; k < report_count_; ++k)
          if (reports_[k].id == led_report_)
            size = (reports_[k].output_bits + 7u) / 8 + (led_report_ != 0 ? 1 : 0);
        if (size > out.size())
          return reloco::unexpected(reloco::error::capacity_exceeded);
        for (std::size_t k = 0; k < size; ++k)
          out[k] = 0;
        if (led_report_ != 0)
          out[0] = led_report_;
      }
      if ((leds & (1u << i)) != 0) {
        const std::size_t at = led_bits_[i] + (led_report_ != 0 ? 8u : 0u);
        out[at / 8] = static_cast<std::uint8_t>(out[at / 8] | (1u << (at % 8)));
      }
    }
    if (size == 0)
      return reloco::unexpected(reloco::error::unsupported_operation);
    return size;
  }

  /** @brief The ID of the report `led_report` builds; 0 if reports have none. */
  [[nodiscard]] std::uint8_t led_report_id() const noexcept { return led_report_; }

private:
  enum class target : std::uint8_t { key, button, axis, hat };

  struct field {
    target kind = target::key;
    std::uint8_t report = 0;
    std::uint8_t bits = 0; ///< Of one element.
    bool relative = false;
    bool list = false;    ///< Keys: elements hold usages, rather than one bit per usage.
    bool gamepad = false; ///< In a gamepad's or joystick's collection.
    bool seen = false;
    std::uint16_t offset = 0; ///< In bits, after the report's ID.
    std::uint16_t count = 0;
    std::uint16_t code = 0; ///< First usage of the keys; an `input_button` or `input_axis`.
    std::int32_t min = 0;
    std::int32_t max = 0;
    std::int32_t last = 0;
  };
  struct report_size {
    std::uint8_t id = 0;
    std::uint16_t input_bits = 0;
    std::uint16_t output_bits = 0;
  };
  struct key_down {
    std::uint8_t usage = 0;
    std::uint8_t report = 0;
  };

  // ---- the descriptor ----

  struct globals {
    std::uint16_t page = 0;
    std::uint8_t report = 0;
    std::uint32_t size = 0;
    std::uint32_t count = 0;
    std::int32_t min = 0;
    std::int32_t max = 0;
  };
  struct locals {
    reloco::array<std::uint32_t, 12> usages{}; ///< Page in the high half.
    std::size_t usage_count = 0;
    std::uint32_t min = 0;
    std::uint32_t max = 0;
    bool range = false;
  };

  void clear() noexcept {
    field_count_ = 0;
    report_count_ = 0;
    key_count_ = 0;
    buttons_ = 0;
    led_bits_.fill(no_led);
    led_report_ = 0;
  }

  [[nodiscard]] reloco::result<void> parse_items(reloco::span<const std::uint8_t> d) noexcept {
    globals g, saved;
    locals l;
    bool gamepad = false;
    unsigned depth = 0;
    while (!d.empty()) {
      const std::uint8_t head = d[0];
      if (head == 0xFE) { // a long item: none is defined
        if (d.size() < 3 || d.size() < 3u + d[1])
          return reloco::unexpected(reloco::error::invalid_argument);
        d = d.subspan(3u + d[1]);
        continue;
      }
      const std::size_t size = (head & 3) == 3 ? 4 : head & 3;
      if (d.size() < 1 + size)
        return reloco::unexpected(reloco::error::invalid_argument);
      std::uint32_t v = 0;
      for (std::size_t i = 0; i < size; ++i)
        v |= std::uint32_t{d[1 + i]} << (8 * i);
      const std::uint32_t sign = size == 0 ? 0 : std::uint32_t{1} << (8 * size - 1);
      const auto s = static_cast<std::int32_t>((v ^ sign) - sign);
      d = d.subspan(1 + size);

      switch (head & 0xFC) {
      case 0x04: // Usage Page
        g.page = static_cast<std::uint16_t>(v);
        break;
      case 0x14:
        g.min = s;
        break;
      case 0x24: // Logical Maximum: many descriptors give 255 in one byte
        g.max = g.min >= 0 && s < 0 ? static_cast<std::int32_t>(v & 0x7FFFFFFF) : s;
        break;
      case 0x74:
        g.size = v;
        break;
      case 0x94:
        g.count = v;
        break;
      case 0x84: // Report ID
        if (v == 0 || v > 255)
          return reloco::unexpected(reloco::error::invalid_argument);
        g.report = static_cast<std::uint8_t>(v);
        break;
      case 0xA4: // Push; nested ones are not seen in practice
        saved = g;
        break;
      case 0xB4:
        g = saved;
        break;
      case 0x08: // Usage
        if (l.usage_count < l.usages.size())
          l.usages[l.usage_count++] = size == 4 ? v : (std::uint32_t{g.page} << 16) | v;
        break;
      case 0x18:
        l.min = size == 4 ? v : (std::uint32_t{g.page} << 16) | v;
        break;
      case 0x28:
        l.max = size == 4 ? v : (std::uint32_t{g.page} << 16) | v;
        l.range = true;
        break;
      case 0xA0: // Collection
        if (depth++ == 0) {
          const std::uint32_t use = l.usage_count != 0 ? l.usages[0] : 0;
          gamepad = use == 0x10004 || use == 0x10005 || use == 0x10008; // joystick, gamepad, multi-axis controller
        }
        l = locals{};
        break;
      case 0xC0:
        if (depth == 0)
          return reloco::unexpected(reloco::error::invalid_argument);
        --depth;
        l = locals{};
        break;
      case 0x80:
      case 0x90:
        if (const auto r = add_main((head & 0xFC) == 0x80, v, g, l, gamepad); !r)
          return r;
        l = locals{};
        break;
      case 0xB0: // Feature
        l = locals{};
        break;
      default:
        break;
      }
    }
    return {};
  }

  /** An Input or Output item: @p flags bit 0 constant, 1 variable, 2 relative. */
  [[nodiscard]] reloco::result<void> add_main(bool input, std::uint32_t flags, const globals &g, const locals &l,
                                              bool gamepad) noexcept {
    std::size_t r = 0;
    while (r < report_count_ && reports_[r].id != g.report)
      ++r;
    if (r == report_count_) {
      if (r == max_reports)
        return reloco::unexpected(reloco::error::capacity_exceeded);
      reports_[r] = report_size{g.report, 0, 0};
      ++report_count_;
    }
    if (g.size > 0xFFFF || g.count > 0xFFFF)
      return reloco::unexpected(reloco::error::invalid_argument);
    const std::uint32_t offset = input ? reports_[r].input_bits : reports_[r].output_bits;
    const std::uint64_t end = offset + std::uint64_t{g.size} * g.count;
    if (end > 0xFFF8)
      return reloco::unexpected(reloco::error::invalid_argument);
    (input ? reports_[r].input_bits : reports_[r].output_bits) = static_cast<std::uint16_t>(end);

    if ((flags & 1) != 0 || g.size == 0 || g.size > 32 || g.count == 0)
      return {}; // padding, or nothing the decoder reads
    const bool list = (flags & 2) == 0;
    field f;
    f.report = g.report;
    f.bits = static_cast<std::uint8_t>(g.size);
    f.relative = (flags & 4) != 0;
    f.gamepad = gamepad;
    f.min = g.min;
    f.max = g.max;
    if (list) {
      const std::uint32_t first = l.range ? l.min : l.usage_count != 0 ? l.usages[0] : 0;
      if (!input || first >> 16 != hid::page::keyboard)
        return {};
      f.list = true;
      f.offset = static_cast<std::uint16_t>(offset);
      f.count = static_cast<std::uint16_t>(g.count);
      f.code = static_cast<std::uint16_t>(first);
      return add_field(f);
    }
    if (l.range && l.max >= l.min && l.min >> 16 == l.max >> 16) {
      const std::uint32_t n = l.max - l.min < g.count ? l.max - l.min + 1 : g.count;
      const std::uint32_t usage_page = l.min >> 16;
      if (usage_page == hid::page::keyboard || usage_page == hid::page::button) // one field for the whole run
        return input ? add_usages(f, l.min, offset, n) : reloco::result<void>{};
      for (std::uint32_t i = 0; i < n && i < 64; ++i)
        if (const auto a = add_usage(f, input, l.min + i, offset + i * g.size); !a)
          return a;
      return {};
    }
    for (std::uint32_t i = 0; i < g.count && i < l.usage_count; ++i)
      if (const auto a = add_usage(f, input, l.usages[i], offset + i * g.size); !a)
        return a;
    return {};
  }

  [[nodiscard]] reloco::result<void> add_usage(const field &like, bool input, std::uint32_t usage,
                                               std::uint32_t offset) noexcept {
    if (input)
      return add_usages(like, usage, offset, 1);
    const std::uint32_t led = usage - ((std::uint32_t{hid::page::led} << 16) | 1); // Num, Caps, Scroll Lock
    if (led < led_bits_.size() && (led_report_ == like.report || !has_leds())) {
      led_bits_[led] = static_cast<std::uint16_t>(offset);
      led_report_ = like.report;
    }
    return {};
  }

  [[nodiscard]] bool has_leds() const noexcept {
    for (const std::uint16_t b : led_bits_)
      if (b != no_led)
        return true;
    return false;
  }

  /** @p count elements from @p usage on; more than one only for keys and buttons. */
  [[nodiscard]] reloco::result<void> add_usages(const field &like, std::uint32_t usage, std::uint32_t offset,
                                                std::uint32_t count) noexcept {
    const auto id = static_cast<std::uint16_t>(usage);
    field f = like;
    f.offset = static_cast<std::uint16_t>(offset);
    f.count = static_cast<std::uint16_t>(count);
    f.code = id;
    switch (usage >> 16) {
    case hid::page::keyboard:
      f.kind = target::key;
      return add_field(f);
    case hid::page::button: {
      const std::uint16_t known = f.gamepad ? 11 : 5; // up to thumb_r; left to forward
      if (id == 0 || id > known)
        return {};
      f.kind = target::button;
      f.code = static_cast<std::uint16_t>((f.gamepad ? detail::code_of(input_button::gamepad_a) : 0) + id - 1);
      f.count = static_cast<std::uint16_t>(count < known - id + 1u ? count : known - id + 1u);
      return add_field(f);
    }
    case hid::page::desktop:
      if (id == 0x39) {
        f.kind = target::hat;
        return add_field(f);
      }
      return add_axis(f, id >= 0x30 && id <= 0x38 ? desktop_axes[id - 0x30u] : no_axis);
    case hid::page::consumer:
      return add_axis(f, id == 0x238 ? detail::code_of(input_axis::hwheel) : no_axis); // AC Pan
    case hid::page::digitizer:
      if (id == 0x42) { // Tip Switch
        f.kind = target::button;
        f.code = detail::code_of(input_button::touch);
        return has(target::button, f.code, f.report) ? reloco::result<void>{} : add_field(f);
      }
      return add_axis(f, id == 0x30 ? detail::code_of(input_axis::pressure) : no_axis);
    default:
      return {};
    }
  }

  [[nodiscard]] reloco::result<void> add_axis(field f, std::uint16_t axis) noexcept {
    // The second X of a report belongs to a second finger, which events have no name for.
    if (axis == no_axis || has(target::axis, axis, f.report))
      return {};
    f.kind = target::axis;
    f.code = axis;
    return add_field(f);
  }

  [[nodiscard]] bool has(target kind, std::uint16_t code, std::uint8_t report) const noexcept {
    for (std::size_t i = 0; i < field_count_; ++i)
      if (fields_[i].kind == kind && fields_[i].code == code && fields_[i].report == report)
        return true;
    return false;
  }

  [[nodiscard]] reloco::result<void> add_field(const field &f) noexcept {
    if (field_count_ == MaxFields)
      return reloco::unexpected(reloco::error::capacity_exceeded);
    fields_[field_count_++] = f;
    return {};
  }

  // ---- reports ----

  /** Element @p i of @p f; none if the report ends before it. */
  [[nodiscard]] static reloco::optional<std::int32_t> read(const field &f, std::uint32_t i,
                                                           reloco::span<const std::uint8_t> report) noexcept {
    // The numbers are those of the device: in 64 bits, none of them wraps.
    const std::uint64_t at = f.offset + std::uint64_t{i} * f.bits;
    if ((at + f.bits + 7) / 8 > report.size())
      return reloco::nullopt;
    std::uint64_t v = 0;
    const auto from = static_cast<std::size_t>(at / 8);
    const std::uint32_t bytes = (static_cast<std::uint32_t>(at % 8) + f.bits + 7U) / 8U;
    for (std::uint32_t n = 0; n < bytes; ++n)
      v |= std::uint64_t{report[from + n]} << (8 * n);
    v = (v >> (at % 8)) & ((std::uint64_t{1} << f.bits) - 1);
    if (f.min < 0 && ((v >> (f.bits - 1)) & 1) != 0)
      v |= ~std::uint64_t{0} << f.bits;
    return static_cast<std::int32_t>(static_cast<std::uint32_t>(v));
  }

  /** The key that element @p i of @p f says is down; 0 if none. */
  [[nodiscard]] static std::uint8_t key_at(const field &f, std::uint32_t i,
                                           reloco::span<const std::uint8_t> report) noexcept {
    const auto v = read(f, i, report);
    if (!v)
      return 0;
    // The device chooses the limits too, so the difference may need 33 bits.
    const std::int64_t usage = f.list ? std::int64_t{*v} - f.min + f.code : *v != 0 ? std::int64_t{f.code} + i : 0;
    return usage >= 0 && usage <= 0xFF ? static_cast<std::uint8_t>(usage) : std::uint8_t{0};
  }

  [[nodiscard]] bool reports_key(std::uint8_t id, std::uint8_t usage,
                                 reloco::span<const std::uint8_t> report) const noexcept {
    for (std::size_t i = 0; i < field_count_; ++i) {
      const field &f = fields_[i];
      if (f.kind != target::key || f.report != id)
        continue;
      if (!f.list) {
        if (usage >= f.code && usage - f.code < f.count && key_at(f, usage - f.code, report) != 0)
          return true;
        continue;
      }
      for (std::uint32_t k = 0; k < f.count; ++k)
        if (key_at(f, k, report) == usage)
          return true;
    }
    return false;
  }

  template <typename Emit>
  [[nodiscard]] bool decode_keys(std::uint8_t id, reloco::span<const std::uint8_t> report, Emit &emit) noexcept {
    // Usage 1 in the list: more keys are down than the keyboard can tell apart. What it said before still holds.
    if (reports_key(id, 1, report))
      return false;
    bool any = false;
    for (std::size_t i = key_count_; i-- > 0;) {
      const key_down k = keys_[i];
      if (k.report != id || reports_key(id, k.usage, report))
        continue;
      keys_[i] = keys_[--key_count_];
      emit(make_key_event(k.usage, input_key_state::released));
      any = true;
    }
    for (std::size_t i = 0; i < field_count_; ++i) {
      const field f = fields_[i];
      if (f.kind != target::key || f.report != id)
        continue;
      for (std::uint32_t k = 0; k < f.count; ++k) {
        const std::uint8_t usage = key_at(f, k, report);
        if (usage < 4 || is_down(usage) || key_count_ == max_keys) // 1 to 3 are error codes
          continue;
        keys_[key_count_++] = key_down{usage, id};
        emit(make_key_event(usage, input_key_state::pressed));
        any = true;
      }
    }
    return any;
  }

  [[nodiscard]] bool is_down(std::uint8_t usage) const noexcept {
    for (std::size_t i = 0; i < key_count_; ++i)
      if (keys_[i].usage == usage)
        return true;
    return false;
  }

  template <typename Emit> [[nodiscard]] bool set_button(std::uint16_t code, bool down, Emit &emit) noexcept {
    const std::uint32_t bit = std::uint32_t{1} << (code < 0x100 ? code : code - 0x100 + 16);
    if (((buttons_ & bit) != 0) == down)
      return false;
    buttons_ ^= bit;
    emit(make_button_event(static_cast<input_button>(code), down));
    return true;
  }

  /** @p direction: clockwise from up, in eighths of a turn, or quarters if @p quarters; anything else is centred. */
  template <typename Emit> [[nodiscard]] bool set_hat(std::int32_t direction, bool quarters, Emit &emit) noexcept {
    const std::int32_t d = direction > 7 ? 8 : quarters ? direction * 2 : direction;
    bool any = set_button(detail::code_of(input_button::dpad_up), d == 7 || d == 0 || d == 1, emit);
    any = set_button(detail::code_of(input_button::dpad_right), d >= 1 && d <= 3, emit) || any;
    any = set_button(detail::code_of(input_button::dpad_down), d >= 3 && d <= 5, emit) || any;
    return set_button(detail::code_of(input_button::dpad_left), d >= 5 && d <= 7, emit) || any;
  }

  static constexpr std::uint16_t no_led = 0xFFFF;
  static constexpr std::uint16_t no_axis = 0xFFFF;
  /** Usages 0x30 to 0x38: X, Y, Z, Rx, Ry, Rz, slider, dial, wheel. */
  static constexpr reloco::array<std::uint16_t, 9> desktop_axes{detail::code_of(input_axis::x),
                                                                detail::code_of(input_axis::y),
                                                                detail::code_of(input_axis::z),
                                                                detail::code_of(input_axis::rx),
                                                                detail::code_of(input_axis::ry),
                                                                detail::code_of(input_axis::rz),
                                                                no_axis,
                                                                no_axis,
                                                                detail::code_of(input_axis::wheel)};

  reloco::array<field, MaxFields> fields_{};
  std::size_t field_count_ = 0;
  reloco::array<report_size, max_reports> reports_{};
  std::size_t report_count_ = 0;
  reloco::array<key_down, max_keys> keys_{};
  std::size_t key_count_ = 0;
  std::uint32_t buttons_ = 0; ///< Bit n: `input_button` n, or from bit 16 on the gamepad's.
  reloco::array<std::uint16_t, 3> led_bits_{no_led, no_led, no_led};
  std::uint8_t led_report_ = 0;
};

} // namespace structo::hw
