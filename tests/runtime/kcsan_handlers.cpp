// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// The one translation unit that defines the __tsan_* functions for jplcz_structo_kcsan_runtime_tests, built without
// -fsanitize=thread, like a kernel's.

#include "kcsan_test_hooks.hpp"

#include <structo/runtime/kcsan.hpp>

#include <reloco/guarded_mutex.hpp>

#include <ctime>
#include <string>
#include <unistd.h>

namespace {

const reloco::guarded_mutex<std::string> text;

struct traits {
  static structo::rt::kcsan_context &context() noexcept {
    static thread_local structo::rt::kcsan_context own;
    RELOCO_UNSAFE("each thread has its own, for as long as it runs") { return own; }
  }
  static void delay() noexcept {
    const timespec t{0, 100'000};
    RELOCO_UNSAFE("t is a local variable") { nanosleep(&t, nullptr); }
  }
  static void report(const structo::rt::kcsan_report &r) noexcept {
    auto to = text.lock();
    RELOCO_UNSAFE("the sink is used only during this call") {
      microfmt::format_to(microfmt::sink{&*to,
                                         [](void *out, microfmt::string_view s) noexcept {
                                           static_cast<std::string *>(out)->append(s.data(), s.size());
                                         }},
                          "{}\n", r);
    }
  }
  static std::uint64_t current() noexcept { return static_cast<std::uint64_t>(gettid()); }
  static constexpr std::uint32_t watch_every = 200;
  static constexpr bool multi_shot = true;
};

} // namespace

std::string kcsan_test::log() { return *text.lock(); }
void kcsan_test::clear_log() { text.lock()->clear(); }

STRUCTO_KCSAN_RUNTIME(traits)
