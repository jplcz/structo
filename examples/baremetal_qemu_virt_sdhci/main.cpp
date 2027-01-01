// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// SD cards and an eMMC on QEMU: reads what run.sh has put on them, writes what run.sh looks for afterwards, by DMA and
// through the data register, and keeps a rollback counter in the eMMC's RPMB.

#include "board.hpp"

#include <structo/boot/rollback_counter.hpp>
#include <structo/dma_region.hpp>
#include <structo/fs/rpmb_file_cipher.hpp>
#include <structo/fs/rpmb_files.hpp>
#include <structo/hw/block_device_ref.hpp>
#include <structo/hw/mmc_card.hpp>
#include <structo/hw/rpmb.hpp>
#include <structo/hw/sdhci.hpp>
#include <structo/pci/enumerate.hpp>
#include <structo/pci/function.hpp>

#include <reloco/array.hpp>
#include <reloco/external_vector.hpp>
#include <reloco/secret.hpp>
#include <reloco/span.hpp>
#include <reloco/string_view.hpp>

#include <cstddef>
#include <cstdint>

extern "C" {
void trap(unsigned long kind, void *frame);
void kernel_main();
void second_main() {}
bool probe_copy(void *to, const void *from, unsigned long n);
void probe_failed();
}

namespace {

using namespace structo;
using host_type = hw::sdhci<board::env>;
using card_type = hw::mmc_card<host_type, board::env>;

int failures = 0;
bool check(bool ok, const char *what) {
  rt::print(ok ? "  ok    " : "  FAIL  ");
  rt::print(what);
  rt::print("\n");
  failures += ok ? 0 : 1;
  return ok;
}

constexpr std::size_t transfer = 64 * 1024;
struct alignas(4096) dma_memory {
  reloco::array<std::uint8_t, host_type::dma_bytes(transfer)> bytes;
};
dma_memory memory;
constexpr std::size_t data_size = 200 * 512; // more than one transfer, and more than one descriptor
reloco::array<std::byte, data_size> data, got;
reloco::array<std::byte, 512> work, block;
reloco::array<pci::device, 16> device_records;
fs::rpmb_files_memory<512, 8, 8, 1> file_memory;

void put_text(reloco::string_view text) {
  block.fill(std::byte{0});
  for (std::size_t i = 0; i < text.size(); ++i)
    block[i] = static_cast<std::byte>(text[i]);
}
bool has_text(reloco::string_view text) {
  for (std::size_t i = 0; i < text.size(); ++i)
    if (block[i] != static_cast<std::byte>(text[i]))
      return false;
  return true;
}
bool same() {
  for (std::size_t i = 0; i < data_size; ++i)
    if (data[i] != got[i])
      return false;
  return true;
}

void test_disk(const hw::block_device_ref &disk, unsigned seed) {
  const std::uint64_t last = disk.block_count() - 1;
  check(disk.try_read_blocks(last - 1, block) && has_text("made by the host"), "reads what the host wrote");
  put_text("made by the guest");
  check(disk.try_write_blocks(last, block).has_value(), "writes the last block");
  for (std::size_t i = 0; i < data_size; ++i)
    data[i] = static_cast<std::byte>((i * 7 + i / 512 + seed) & 0xFF);
  check(disk.try_write_blocks(last - 1000, data) && disk.try_read_blocks(last - 1000, got) && same(),
        "writes and reads 200 blocks");
  check(!disk.try_read_blocks(last + 1, block), "refuses what is outside");
}

/** The keys of a device: fixed, for the test. */
struct keys {
  hw::rpmb_key key;
  mutable std::uint32_t seed = 1;

  explicit keys(std::byte fill)
      : key(reloco::secret<hw::rpmb_key::bytes>::init_with([fill](hw::rpmb_key::bytes &b) noexcept { b.fill(fill); })) {
  }
  reloco::result<reloco::sha256_digest> mac(reloco::span<const std::byte> message) const noexcept {
    return key.mac(message);
  }
  reloco::result<reloco::sha256_digest> mac_frames(reloco::span<const std::byte> frames) const noexcept {
    return key.mac_frames(frames); // for several blocks at once
  }
  reloco::result<void> random(reloco::span<std::byte> out) const noexcept { // which nobody should use elsewhere
    for (std::byte &b : out) {
      seed = seed * 1'103'515'245 + 12345;
      b = static_cast<std::byte>((seed >> 16) & 0xFF);
    }
    return {};
  }
};

/** Files in the RPMB, behind the block of the rollback counter. */
template <typename Rpmb> void test_files(Rpmb &rpmb, bool first_time) {
  reloco::array<std::byte, 32> secret, id;
  secret.fill(std::byte{0x3C}); // fixed, for the test
  id.fill(std::byte{0x77});
  fs::rpmb_aead_cipher<reloco::chacha20_poly1305> cipher(secret);
  fs::rpmb_files files(fs::rpmb_volume<Rpmb>(rpmb, {8, 504}), cipher, file_memory.space());
  const auto mounted = files.mount();
  if (first_time) {
    check(!mounted && mounted.error() == reloco::error::not_found, "RPMB files: there are none at first");
    check(files.format(reloco::span<const std::byte>(id).first(16), 8).has_value(), "RPMB files: formats");
  } else {
    check(mounted.has_value(), "RPMB files: mounts");
  }
  for (std::size_t i = 0; i < 20'000; ++i)
    data[i] = static_cast<std::byte>((i * 11 + i / 256) & 0xFF); // the same in both rounds
  const reloco::span<const std::byte> large = reloco::span<const std::byte>(data).first(20'000);
  const reloco::span<std::byte> out = reloco::span<std::byte>(got).first(20'000);
  put_text(first_time ? "made in the first round" : "made in the second round");
  if (!first_time) {
    const auto n = files.get("large", out);
    check(n && *n == large.size() && out.compare(large) == 0, "RPMB files: a large one is still there");
    const auto small = files.get("small", out);
    check(small && *small == 100 && out[12] == static_cast<std::byte>('f'), "RPMB files: and a small one");
  }
  check(files.put("large", large) && files.put("small", reloco::span<const std::byte>(block).first(100)),
        "RPMB files: writes two");
  auto both = files.begin();
  check(both && both->put("a", large.first(300)) && both->put("b", large.first(10)) && both->commit(),
        "RPMB files: and two at once");
  const auto n = files.get("a", out);
  check(n && *n == 300 && out.first(300).compare(large.first(300)) == 0, "RPMB files: which are there");
}

void test_partitions(const card_type &card, bool first_time) {
  auto one = card.boot_partition(0), two = card.boot_partition(1);
  check(one.block_count() == 2048 && two.block_count() == 2048, "has two boot partitions");
  put_text("made by the guest, in the first boot partition");
  check(one.try_write_blocks(5, block).has_value(), "writes the first");
  put_text("made by the guest, in the second boot partition");
  check(two.try_write_blocks(5, block).has_value(), "writes the second");
  check(one.try_read_blocks(5, block) && has_text("made by the guest, in the first"), "reads the first back");

  auto port = card.rpmb_port();
  const keys right(std::byte{0x5A}), wrong(std::byte{0xA5});
  using store_type = hw::rpmb<hw::emmc_rpmb_port<host_type, board::env>, keys>;
  store_type store(port, right);
  if (first_time) {
    const auto before = store.write_counter();
    check(!before && before.error() == reloco::error::invalid_state, "RPMB: has no key at first");
    hw::rpmb_key::bytes key;
    key.fill(std::byte{0x5A});
    check(store.program_key(key).has_value(), "RPMB: takes one");
  }
  boot::rpmb_rollback_counter<store_type> counter(store, 3);
  const auto was = counter.read();
  check(was && *was == (first_time ? 0u : 7u), "RPMB: the rollback counter is where it was");
  check(counter.advance_to(first_time ? 7 : 9).has_value() && counter.advance_to(2).has_value(), "RPMB: it advances");
  const auto now = counter.read();
  check(now && *now == (first_time ? 7u : 9u), "RPMB: and does not go back");
  reloco::array<std::byte, 4 * 256> four{};
  reloco::array<std::byte, 4 * 512> frames{};
  check(store.most_read() >= 4 && store.read(1, four, frames) && store.most_read() >= 4 &&
            reloco::span<const std::byte>(four).subspan(2 * 256, 256).front() != std::byte{0},
        "RPMB: reads several blocks at once");
  test_files(store, first_time);
  store_type other(port, wrong);
  reloco::array<std::byte, 256> some{};
  const auto refused = other.write(3, some);
  check(!refused && refused.error() == reloco::error::security_violation, "RPMB: refuses another key");
}

void test_controller(const pci::device &d, std::size_t which) {
  static constexpr reloco::array<const char *, 3> names{"SD card up to 2 GB\n", "SD card of 4 GB\n", "eMMC\n"};
  static constexpr reloco::array<std::uint64_t, 3> blocks{131'072, 8'388'608, 8'378'368};
  rt::print(names[which]);
  auto window = board::map(d.bars[0].cpu_address, 0x100);
  const io_space_ref<device_io_space> regs(window);
  const board::env env;
  const dma_region dma(reloco::span<std::uint8_t>(memory.bytes),
                       dma_region::bus_address{reinterpret_cast<std::uintptr_t>(&memory)});
  for (const bool with_dma : {true, false}) {
    host_type host(regs, env, with_dma ? dma : dma_region());
    if (!check(host.start() && host.uses_dma() == with_dma,
               with_dma ? "controller started, with DMA" : "controller started, without DMA"))
      return;
    const auto there = host.card_present();
    check(there && *there, "a card is there");
    auto card = card_type::try_open(host, env, work);
    if (!check(card.has_value(), "and answers"))
      return;
    const hw::mmc_card_info &info = card->info();
    check(info.kind == (which == 2 ? hw::mmc_kind::emmc : hw::mmc_kind::sd) && info.blocks == blocks[which],
          "with the right kind and size");
    check(info.bus.width == 4 && info.bus.high_speed, "4 lines at high speed");
    test_disk(hw::block_device_ref(*card), with_dma ? 1 : 2);
    if (which == 2)
      test_partitions(*card, with_dma);
  }
}

void test_all() {
  const pci::config_ref config = board::config();
  reloco::external_vector<pci::device> devices{reloco::span<pci::device>(device_records)};
  pci::scan_options scan;
  scan.last_bus = board::last_bus;
  const reloco::array<pci::host_window, 1> windows{board::memory_window};
  if (!check(pci::scan(config, scan, devices) && pci::assign_resources(config, windows.as_span(), devices),
             "PCI devices found"))
    return;
  std::size_t found = 0;
  for (const pci::device &d : devices) {
    if (d.class_code >> 8 != 0x0805 || found == 3)
      continue;
    (void)pci::function(config, d.where).set_command(pci::command::bus_master | pci::command::memory_space);
    test_controller(d, found++);
  }
  check(found == 3, "three controllers tested");
}

} // namespace

void trap(unsigned long kind, void *) {
  rt::print("exception ");
  rt::print_hex(kind);
  rt::print("\n");
  platform::exit(100);
}

void kernel_main() {
#if defined(__x86_64__) || defined(__i386__)
  platform::begin_cpu();
#endif
  rt::print("structo SDHCI test\n");
  test_all();
  rt::print(failures == 0 ? "all passed\n" : "FAILED\n");
  platform::exit(failures);
}
