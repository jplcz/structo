// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// Starts the TPM, measures itself, seals a key to that, and counts its boots in the TPM: run.sh boots it twice.

#include "board.hpp"

#include <structo/mmio_space.hpp>
#include <structo/tpm/crb.hpp>
#include <structo/tpm/event_log.hpp>
#include <structo/tpm/rollback_counter.hpp>
#include <structo/tpm/seal.hpp>
#include <structo/tpm/tis.hpp>
#include <structo/tpm/tpm2.hpp>

#include <reloco/array.hpp>

#include <cstdint>

namespace {

namespace tpm = structo::tpm;

int failures = 0;
void check(bool ok, const char *what) noexcept {
  rt::print(ok ? "  ok    " : "  FAIL  ");
  rt::print(what);
  rt::print("\n");
  failures += ok ? 0 : 1;
}

const board::env env{};
reloco::array<std::byte, 1024> buffer{};
reloco::array<std::byte, 2048> log_memory{};

template <typename Transport> void test(const Transport &wire) noexcept {
  tpm::tpm2 chip(wire, buffer);
  check(chip.startup().has_value(), "the TPM starts");
  check(chip.self_test().has_value(), "and has tested itself");
  reloco::array<std::byte, 32> key{};
  check(chip.random(key).has_value() && key != reloco::array<std::byte, 32>{}, "it has random numbers");

  // Measured boot. PCR 9 is not the firmware's: it has what this kernel says.
  const std::uint32_t banks = chip.active_banks().value_or(0);
  tpm::event_log log(log_memory);
  check(log.begin(banks).has_value(), "there is a log for its banks");
  tpm::measurer measure(chip, log, banks);
  const auto code = reloco::string_view("the code of a kernel").as_bytes();
  check(measure(9, tpm::event::ipl, code, "kernel").has_value() && measure.separate(9).has_value(),
        "the kernel is measured");
  reloco::array<std::byte, 32> said{}, is{};
  const auto reader = tpm::event_log_reader::open(log.bytes());
  check(reader && reader->replay(9, tpm::hash::sha256, said) && chip.read_pcr(9, tpm::hash::sha256, is) && said == is,
        "the log says what the PCR says");

  tpm::seal_options with;
  with.pcrs = tpm::pcr_set::of({9});
  with.pin = reloco::string_view("1234").as_bytes();
  reloco::array<std::byte, tpm::max_sealed_size> file{};
  reloco::array<std::byte, 32> out{};
  const auto sealed = tpm::seal(chip, key, with, file);
  check(sealed.has_value(), "a key is sealed");
  if (sealed) {
    check(tpm::unseal(chip, *sealed, with.pin, out).value_or(0) == 32 && out == key, "and opened");
    check(chip.extend(9, tpm::hash::sha256, key).has_value(), "after another measurement");
    const auto refused = tpm::unseal(chip, *sealed, with.pin, out);
    check(!refused && refused.error() == reloco::error::permission_denied, "it stays closed");
  }

  // A counter that nobody can turn back. The firmware of a PC keeps the platform's memory for itself.
  constexpr tpm::handle index = 0x0180'0001;
#if defined(__i386__) || defined(__x86_64__)
  const auto denied = chip.nv_define(tpm::platform, index, tpm::nv::platform_write | tpm::nv::platform_read, 8);
  check(!denied && denied.error() == reloco::error::permission_denied, "the platform's memory is the firmware's");
  (void)chip.nv_define(tpm::owner, index, tpm::nv::counter | tpm::nv::owner_write | tpm::nv::owner_read, 8);
  reloco::array<std::byte, 8> count{};
  check(chip.nv_increment(tpm::owner, index).has_value() && chip.nv_read(tpm::owner, index, count).has_value(),
        "the TPM counts");
  const auto boots = std::to_integer<std::uint32_t>(count[7]);
#else
  tpm::rollback_counter counter(chip, index);
  const std::uint32_t boots = static_cast<std::uint32_t>(counter.read().value_or(99)) + 1;
  check(counter.advance_to(boots).has_value() && counter.lock().has_value() && counter.read().value_or(0) == boots,
        "the TPM counts");
  check(!counter.advance_to(boots + 1), "until that is locked");
#endif
  check(chip.shutdown().has_value(), "it is told that the power goes");
  rt::print("boot ");
  rt::print_hex(boots);
  rt::print("\n");
}

} // namespace

extern "C" {

#if defined(__i386__) || defined(__x86_64__)
void kernel_main() {
#elif defined(__riscv)
void test_main(unsigned long) {
#else
void test_main() {
#endif
  structo::mmio_space_backend window(reinterpret_cast<volatile void *>(board::tpm), 0x1000);
  const structo::io_space_ref<structo::device_io_space> regs(window);
  // The register that says which interface it is: the CRB is only in PCs.
  const auto kind = regs.read(structo::io_address<std::uint32_t, structo::device_io_space>{0x30}).value_or(0) & 0xF;
  if (kind == 1) {
    structo::mmio_space_backend data(reinterpret_cast<volatile void *>(board::tpm + 0x80), 0xF80);
    rt::print("  a command response buffer\n");
    test(tpm::crb(regs, structo::io_space_ref<structo::device_io_space>(data), env));
  } else {
    rt::print("  a FIFO\n");
    const tpm::tis_mmio fifo(regs);
    test(tpm::tis(fifo, env));
  }
  rt::print(failures == 0 ? "passed\n" : "failed\n");
  platform::exit(failures == 0 ? 0 : 1);
}
} // extern "C"
