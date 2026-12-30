// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

// The one translation unit defining the __asan_* functions for jplcz_structo_kasan_runtime_tests, built without
// -fsanitize=kernel-address, like a kernel's KASAN runtime. It also maps the shadow and provides a small heap.

#include "kasan_test_hooks.hpp"

#include <reloco/int_ops.hpp>
#include <reloco/mem.hpp>
#include <structo/runtime/kasan.hpp>

#include <cstdio>
#include <cstdlib>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>

namespace kasan_test {

const test_global<reloco::array<char, 8192>> log_storage;
std::atomic<std::size_t> log_size{0};
const test_global<structo::rt::kasan_report> last;
std::atomic<std::size_t> report_count{0};

namespace {

constexpr std::uintptr_t user_space_end = std::uintptr_t{1} << 47;

void append(void *, microfmt::string_view sv) noexcept {
  RELOCO_UNSAFE("only the test's own thread uses the log") {
    auto &log = log_storage.get();
    for (char c : sv) {
      if (log_size.load() < log.size() - 1U) {
        log[log_size++] = c;
      }
    }
  }
}

std::atomic<int> map_state{0}; // 0 not tried, 1 mapped, -1 failed

struct block {
  void *memory;
  std::size_t usable;
};
const test_global<std::vector<block>> blocks;

constexpr std::size_t redzone = 32;

} // namespace

bool shadow_ready() noexcept {
  RELOCO_UNSAFE("the mapping is new (MAP_FIXED_NOREPLACE), and never unmapped") {
    if (map_state == 0) {
      void *want = reinterpret_cast<void *>(shadow_offset);
      void *got = mmap(want, user_space_end >> 3, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
      map_state = got == want ? 1 : -1;
      if (map_state == 1) {
        // As ASan does: keep the 16 TiB shadow out of core dumps (the death test's abort would otherwise dump it).
        static_cast<void>(madvise(got, user_space_end >> 3, MADV_DONTDUMP));
      }
    }
    return map_state == 1;
  }
}

struct traits {
  static constexpr std::uintptr_t shadow_offset = kasan_test::shadow_offset;
  static constexpr bool multi_shot = true;
  static bool enabled() noexcept { return shadow_ready(); }
  static bool has_shadow(std::uintptr_t address, std::size_t size) noexcept {
    return address < user_space_end && size <= user_space_end - address;
  }
  static void report(const structo::rt::kasan_report &r) noexcept {
    RELOCO_UNSAFE("only the test's own thread uses the log") {
      last.get() = reloco::unsafe_unbound(r);
      ++report_count;
      microfmt::format_to(microfmt::sink{nullptr, append}, "{}\n", r);
    }
  }
  [[noreturn]] static void halt(const structo::rt::kasan_report &) noexcept {
    RELOCO_UNSAFE("the length is that of the log's text") {
      std::fprintf(stderr, "%.*s", static_cast<int>(log_size.load()), log_storage.get().data());
    }
    std::abort();
  }
};

using runtime = structo::rt::kasan_runtime<traits>;

void *alloc(std::size_t size) noexcept {
  RELOCO_UNSAFE("only the test's own thread uses the heap, and each block is freed once") {
    const std::size_t usable = reloco::next_multiple_of<std::size_t>(size, 8) + redzone;
    void *p = std::aligned_alloc(16, reloco::next_multiple_of<std::size_t>(usable, 16));
    runtime::on_alloc(reinterpret_cast<std::uintptr_t>(p), size, usable);
    blocks.get().push_back(block{p, usable});
    return p;
  }
}

void free(void *p) noexcept {
  RELOCO_UNSAFE("only the test's own thread uses the heap, and each block is freed once") {
    for (const block &b : blocks.get()) {
      if (b.memory == p) {
        static_cast<void>(runtime::on_free(reinterpret_cast<std::uintptr_t>(p), b.usable));
        return;
      }
    }
  }
}

void release_all() noexcept {
  RELOCO_UNSAFE("only the test's own thread uses the heap, and each block is freed once") {
    for (const block &b : blocks.get()) {
      runtime::unpoison(reinterpret_cast<std::uintptr_t>(b.memory), b.usable);
      std::free(b.memory);
    }
    blocks.get().clear();
  }
}

} // namespace kasan_test

STRUCTO_KASAN_RUNTIME(kasan_test::traits)
