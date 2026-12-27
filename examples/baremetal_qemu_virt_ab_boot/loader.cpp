// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// The boot loader: chooses a program, copies it to memory and starts it. When there is none left that may start, it
// says whether this is how the test should end.

#include "board.hpp"
#include "layout.hpp"

#include <structo/boot/ab_loader.hpp>
#include <structo/boot/rollback_counter.hpp>
#include <structo/boot/start_image.hpp>
#include <structo/hw/otp_storage.hpp>

#include <reloco/array.hpp>
#include <reloco/signature.hpp>
#include <reloco/span.hpp>

extern "C" {
void trap(unsigned long kind, void *frame);
void kernel_main();
void second_main() {}
bool probe_copy(void *to, const void *from, unsigned long n);
void probe_failed();
}

namespace {

/** Fuses, played by the first sector of the flash, which nobody erases: programming a bit cannot be undone there
 * either. Only for this test: whoever can write to the flash could erase it. */
struct pretended_fuses {
  board::flash &flash;
};
constexpr std::size_t fuse_step = 32;

[[noreturn]] void stop(const char *why) {
  rt::print(why);
  rt::print("\n");
  platform::exit(1);
}

} // namespace

template <> struct structo::hw::otp_storage_traits<pretended_fuses> {
  static std::size_t size_bytes(pretended_fuses &) noexcept { return 8; }
  static reloco::result<void> try_read(pretended_fuses &f, std::size_t offset, reloco::span<std::byte> dst) noexcept {
    RELOCO_RETURN_IF_ERROR(f.flash.read(offset, dst));
    for (std::byte &b : dst)
      b = ~b;
    return {};
  }
  static reloco::result<void> try_program(pretended_fuses &f, std::size_t offset,
                                          reloco::span<const std::byte> bits) noexcept {
    reloco::array<std::byte, 8> all{};
    RELOCO_RETURN_IF_ERROR(f.flash.read(0, all));
    for (std::size_t i = 0; i < bits.size(); ++i)
      all[offset + i] &= ~bits[i];
    return f.flash.program(0, all.as_span());
  }
};

namespace {

reloco::array<std::byte, 4096> work;

void boot() {
  using namespace structo;
  const board::env env;
  auto window = board::flash_window();
  auto flash = board::flash::try_probe(io_space_ref<device_io_space>(window), board::flash_bus, env);
  if (!flash)
    stop("loader: FAIL, no flash");
  pretended_fuses fuses{*flash};
  boot::otp_rollback_counter counter(hw::otp_storage_ref(fuses), 0, 4);
  reloco::ed25519_verifier maker(example::public_key);
  boot::ab_loader loader(*flash, example::firmware(flash->geometry().sector_size), maker, counter);

  const auto image = loader.choose(work);
  if (!image) {
    // The last program destroyed itself, and the first one, which is still there, is too old now.
    const auto epoch = counter.read();
    const auto first = [&] {
      reloco::array<std::byte, 16> header{};
      const bool read = flash->read(flash->geometry().sector_size, header).has_value();
      return read && header[8] == std::byte{1} && header[11] == std::byte{1};
    }();
    if (image.error() == reloco::error::not_found && epoch && *epoch == 2 && first) {
      rt::print("loader: the old program is refused\nall passed\n");
      platform::exit(0);
    }
    stop("loader: FAIL, no program");
  }
  if (loader.counter_error())
    stop("loader: FAIL, the counter does not count");
  rt::print("loader: slot ");
  rt::print(image->slot == 0 ? "0" : "1");
  rt::print(image->confirmed ? ", confirmed, version " : ", on trial, version ");
  rt::print_hex(image->info.version);
  rt::print("\n");

  const auto ram = [] {
    return reloco::span<std::byte>(reinterpret_cast<std::byte *>(board::program_base), example::slot_data);
  }();
  const auto program = loader.load(*image, ram);
  if (!program)
    stop("loader: FAIL, the program changed");
  boot::start_image(*program, image->slot, image->confirmed ? 1 : 0);
}

} // namespace

void trap(unsigned long kind, void *) {
  rt::print("FAIL, exception ");
  rt::print_hex(kind);
  rt::print("\n");
  platform::exit(100);
}

void kernel_main() {
#if defined(__x86_64__) || defined(__i386__)
  platform::begin_cpu();
#endif
  boot();
}
