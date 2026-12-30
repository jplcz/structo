// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// Shared helpers for the fuzz harnesses: a reader over the fuzzer's input and a failure check that aborts with a
// message (libFuzzer then saves the input as a crash reproducer).

#pragma once

#include <reloco/array.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/mem.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace structo_fuzz {

/** Aborts with @p what when @p ok is false. */
inline void check(bool ok, const char *what) noexcept {
  if (!ok) {
    std::fprintf(stderr, "fuzz check failed: %s\n", what);
    std::abort();
  }
}

/** Reads every byte of @p bytes, so that a sanitizer sees a view of memory that is not there. */
template <typename Byte> void touch(reloco::span<const Byte> bytes) noexcept {
  volatile unsigned sum = 0;
  for (const Byte b : bytes)
    sum = (sum + static_cast<unsigned char>(b)) & 0xFFFFU;
}
inline void touch(reloco::string_view text) noexcept { touch(text.as_bytes()); }

/** The fuzzer's input, read front to back; zeros after its end. */
class RELOCO_POINTER input {
public:
  explicit input(reloco::span<const std::byte> bytes RELOCO_LIFETIMEBOUND) noexcept : bytes_(bytes) {}

  [[nodiscard]] bool empty() const noexcept { return bytes_.empty(); }
  [[nodiscard]] std::size_t size() const noexcept { return bytes_.size(); }

  std::uint8_t byte() noexcept {
    if (bytes_.empty())
      return 0;
    const auto b = std::to_integer<std::uint8_t>(bytes_[0]);
    bytes_ = bytes_.subspan(1);
    return b;
  }
  /** A big-endian number of @p size bytes. */
  std::uint64_t number(std::size_t size) noexcept {
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < size; ++i)
      v = (v << 8U) | byte();
    return v;
  }
  /** The next @p size bytes, or what is left. */
  reloco::span<const std::byte> take(std::size_t size) noexcept {
    const std::size_t n = size < bytes_.size() ? size : bytes_.size();
    const auto part = bytes_.first(n);
    bytes_ = bytes_.subspan(n);
    return part;
  }
  /** Bytes whose number comes first, in @p prefix bytes. */
  reloco::span<const std::byte> sized(std::size_t prefix = 1) noexcept {
    return take(static_cast<std::size_t>(number(prefix)));
  }
  [[nodiscard]] reloco::span<const std::byte> rest() const noexcept { return bytes_; }

private:
  reloco::span<const std::byte> bytes_;
};

/** @p bytes as octets, which the network and USB code uses. */
[[nodiscard]] inline reloco::span<const std::uint8_t>
octets(reloco::span<const std::byte> bytes RELOCO_LIFETIMEBOUND) noexcept {
  return bytes.cast_to<const std::uint8_t>();
}

} // namespace structo_fuzz

/** Defines the entry point: `RUN(span of bytes)` for every input. */
#define STRUCTO_FUZZ_TARGET(RUN)                                                                                       \
  extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size) {                                  \
    RELOCO_UNSAFE("the fuzzer passes a buffer of size bytes") {                                                        \
      RUN(reloco::span<const std::uint8_t>(data, size).as_bytes());                                                    \
    }                                                                                                                  \
    return 0;                                                                                                          \
  }
