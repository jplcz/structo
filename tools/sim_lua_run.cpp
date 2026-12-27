// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

/** @file sim_lua_run.cpp
 * @brief Host runner for Lua-scripted simulator blocks (user space). Loads a block script, maps it on a bus at
 * 0x4000'0000 and executes line-oriented commands from stdin, so a script can be exercised and debugged
 * (VS Code launch configurations are provided in tools/sim/vscode/).
 *
 *   sim_lua_run block.lua < commands.txt
 *
 * Commands (numbers accept 0x hex; sizes are 1, 2, 4 or 8 bytes; "s"/"ns" = secure/non-secure initiator):
 *   r <offset> [size] [s|ns]       read
 *   w <offset> <value> [size] [s|ns]   write
 *   t <ticks>                      advance simulated time
 *   reset                          reset the block
 *   dump                           print every register
 *   irq                            print the interrupt line
 *   quit
 */

#include <structo/sim/bus.hpp>
#include <structo/sim/lua/lua_block.hpp>

#include <reloco/array.hpp>

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace structo::sim;

namespace {

constexpr std::uint64_t kBase = 0x4000'0000u;

const char *status_name(bus_status s) noexcept {
  switch (s) {
  case bus_status::ok:
    return "ok";
  case bus_status::decode_error:
    return "decode_error";
  case bus_status::denied:
    return "denied";
  case bus_status::bad_access:
    return "bad_access";
  }
  return "?";
}

using block = lua::lua_block<64, 16>;

/**
 * @brief Runs @p f on a bus with @p blk mapped at kBase. The mapping borrows blk's registers mutably while it lives,
 * and the other commands use blk directly, so the bus is built for each access (lent per call) instead of kept.
 */
template <typename F> bool on_bus(block &blk, F &&f) noexcept {
  bus<2> fabric;
  const device dev = blk.make_device(0x10000, "scripted");
  if (!fabric.try_map(kBase, dev.size(), dev))
    return false;
  f(fabric);
  return true;
}

} // namespace

int main(int argc, char **argv) {
  RELOCO_UNSAFE("C stdio: each format matches its arguments, and each buffer its width; the file is closed once") {
    if (argc != 2) {
      std::fprintf(stderr, "usage: %s block.lua < commands\n", argv[0]);
      return 2;
    }
    reloco::array<char, 65536> source{};
    std::size_t len = 0;
    if (std::FILE *f = std::fopen(argv[1], "rb")) {
      len = std::fread(source.data(), 1, source.size(), f);
      std::fclose(f);
    } else {
      std::fprintf(stderr, "cannot open %s\n", argv[1]);
      return 2;
    }

    block blk;
    if (!blk.try_load(reloco::string_view(source.data(), len), "=block")) {
      const auto err = blk.last_error();
      std::fprintf(stderr, "load failed: %.*s\n", static_cast<int>(err.size()), err.data());
      return 1;
    }
    if (!on_bus(blk, [](bus<2> &) noexcept {})) {
      std::fprintf(stderr, "map failed\n");
      return 1;
    }
    std::printf("loaded %zu registers, window 0x10000 at 0x%llx\n", blk.register_count(),
                static_cast<unsigned long long>(kBase));

    reloco::array<char, 256> line{};
    unsigned reported = 0;
    while (std::fgets(line.data(), static_cast<int>(line.size()), stdin) != nullptr) {
      reloco::array<char, 16> cmd{};
      reloco::array<char, 32> a1{};
      reloco::array<char, 32> a2{};
      reloco::array<char, 32> a3{};
      reloco::array<char, 32> a4{};
      const int n =
          std::sscanf(line.data(), "%15s %31s %31s %31s %31s", cmd.data(), a1.data(), a2.data(), a3.data(), a4.data());
      if (n < 1)
        continue;
      const auto num = [](const char *s) { return std::strtoull(s, nullptr, 0); };
      const auto state_of = [](const char *s) {
        return std::strcmp(s, "ns") == 0 ? security_state::non_secure : security_state::secure;
      };
      if (std::strcmp(cmd.data(), "r") == 0 && n >= 2) {
        const unsigned size = n >= 3 && a2[0] >= '0' && a2[0] <= '9' ? static_cast<unsigned>(num(a2.data())) : 4u;
        const security_state st = state_of(n >= 4 ? a3.data() : a2.data());
        const std::uint64_t at = kBase + num(a1.data());
        (void)on_bus(blk, [&](bus<2> &fabric) noexcept {
          const auto r = fabric.read(at, size, st);
          std::printf("%s 0x%llx\n", status_name(r.status), static_cast<unsigned long long>(r.value));
        });
      } else if (std::strcmp(cmd.data(), "w") == 0 && n >= 3) {
        const unsigned size = n >= 4 && a3[0] >= '0' && a3[0] <= '9' ? static_cast<unsigned>(num(a3.data())) : 4u;
        const security_state st = state_of(n >= 5 ? a4.data() : a3.data());
        const std::uint64_t at = kBase + num(a1.data());
        const std::uint64_t value = num(a2.data());
        (void)on_bus(
            blk, [&](bus<2> &fabric) noexcept { std::printf("%s\n", status_name(fabric.write(at, size, value, st))); });
      } else if (std::strcmp(cmd.data(), "t") == 0 && n >= 2) {
        std::printf("fired %zu, now %llu\n", blk.advance(num(a1.data())),
                    static_cast<unsigned long long>(blk.timers().now()));
      } else if (std::strcmp(cmd.data(), "reset") == 0) {
        blk.reset();
      } else if (std::strcmp(cmd.data(), "dump") == 0) {
        for (std::size_t i = 0; i < blk.register_count(); ++i)
          std::printf("[%zu] 0x%08x\n", i, blk.bank().value(i));
      } else if (std::strcmp(cmd.data(), "irq") == 0) {
        std::printf("irq=%d\n", blk.irq().level() ? 1 : 0);
      } else if (std::strcmp(cmd.data(), "quit") == 0) {
        break;
      } else {
        std::printf("?\n");
      }
      if (blk.error_count() != reported) {
        reported = blk.error_count();
        const auto err = blk.last_error();
        std::printf("script error(s): %u, last: %.*s\n", blk.error_count(), static_cast<int>(err.size()), err.data());
      }
    }
    return 0;
  }
}
