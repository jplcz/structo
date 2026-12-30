// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// The TPM's commands, sealing, measured boot and the rollback counter, over models of a TPM's registers (FIFO in
// memory, behind SPI and behind I2C, and CRB). Behind the models is swtpm, a TPM 2.0 in software, where it is
// installed; the tests that need it are skipped elsewhere. What must work without one runs against answers written
// here.

#include "test_cell.hpp"

#include <gtest/gtest.h>
#include <structo/tpm/crb.hpp>
#include <structo/tpm/event_log.hpp>
#include <structo/tpm/rollback_counter.hpp>
#include <structo/tpm/seal.hpp>
#include <structo/tpm/tis.hpp>
#include <structo/tpm/tpm2.hpp>

#include <reloco/array.hpp>
#include <reloco/digest.hpp>
#include <reloco/hex.hpp>
#include <reloco/string_view.hpp>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#define STRUCTO_TEST_SWTPM 1
#include <csignal>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace structo;
using reloco::error;

namespace {

using bytes = std::vector<std::byte>;
bytes copy_of(reloco::span<const std::byte> from) {
  bytes b;
  for (const std::byte v : from)
    b.push_back(v);
  return b;
}
reloco::string_view chars(reloco::span<const std::byte> b RELOCO_LIFETIMEBOUND) {
  return reloco::string_view::from_bytes(b);
}

struct wall_env {
  std::uint64_t now_ms() const noexcept {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
  }
  void barrier() const noexcept {}
  void relax() const noexcept {}
};
const wall_env env{};

/** What is behind the registers: takes a command, gives the answer. */
struct brain {
  brain() = default;
  brain(const brain &) = delete;
  brain &operator=(const brain &) = delete;
  virtual ~brain() = default;
  virtual bytes execute(const bytes &command) = 0;
};

/** The FIFO interface. A command that the driver writes against the rules shows in `violations`. */
struct fifo_chip {
  brain &tpm;
  std::size_t burst = 7;
  bool dead = false; ///< Never answers.
  bool short_by_one = false;
  unsigned violations = 0;
  bool ours = false;
  enum { idle, ready, receiving, busy, answering } state = idle;
  bytes in{}, out{};
  std::size_t given = 0;
  int slow = 0;

  std::size_t announced() const {
    return in.size() < 6
               ? 6
               : (std::to_integer<std::size_t>(in.at(2)) << 24) | (std::to_integer<std::size_t>(in.at(3)) << 16) |
                     (std::to_integer<std::size_t>(in.at(4)) << 8) | std::to_integer<std::size_t>(in.at(5));
  }
  std::uint8_t read(std::uint32_t reg) {
    switch (reg) {
    case 0x00:
      return ours ? 0xA1 : 0x81;
    case 0x18: {
      std::uint8_t s = 0x80;
      if (state == ready)
        s |= 0x40;
      if (state == receiving && in.size() < announced())
        s |= 0x08;
      if (state == busy && !dead && ++slow > 3) {
        out = tpm.execute(in);
        if (short_by_one)
          out.push_back(std::byte{0});
        given = 0;
        state = answering;
      }
      if (state == answering && given < out.size())
        s |= 0x10;
      return s;
    }
    case 0x19:
      return static_cast<std::uint8_t>(state == answering ? std::min(burst, out.size() - given) : burst);
    case 0x24:
      if (state != answering || given >= out.size()) {
        ++violations;
        return 0xFF;
      }
      return std::to_integer<std::uint8_t>(out.at(given++));
    case 0xF00:
      return 0x14;
    case 0xF01:
      return 0x10;
    default:
      return 0;
    }
  }
  void write(std::uint32_t reg, std::uint8_t v) {
    if (reg == 0) {
      if (v == 2)
        ours = true;
      else if (v == 0x20)
        ours = false;
      else
        ++violations;
      return;
    }
    violations += ours ? 0u : 1u;
    if (reg == 0x18 && v == 0x40) {
      state = ready;
      in.clear();
    } else if (reg == 0x18 && v == 0x20) {
      violations += state == receiving && in.size() == announced() ? 0u : 1u;
      state = busy;
      slow = 0;
    } else if (reg == 0x24 && (state == ready || state == receiving)) {
      state = receiving;
      in.push_back(std::byte{v});
      violations += in.size() <= announced() ? 0u : 1u;
    } else {
      ++violations;
    }
  }
};

struct fifo_window {
  const test_cell<fifo_chip> &chip;
};

/** The CRB, with its buffer at 0x80. */
struct crb_chip {
  brain &tpm;
  bool dead = false;
  unsigned violations = 0;
  bool ours = false, is_ready = false, started = false, cancelled = false;
  int slow = 0;
  bytes memory = bytes(0x1000 - 0x80);

  std::uint32_t read(std::uint64_t reg) {
    switch (reg) {
    case 0x00:
      return ours ? 0x82 : 0x80;
    case 0x4C:
      if (started && !dead && ++slow > 3) {
        const std::size_t n =
            (std::to_integer<std::size_t>(memory.at(4)) << 8) | std::to_integer<std::size_t>(memory.at(5));
        const bytes answer = tpm.execute(copy_of(reloco::span<const std::byte>(memory).first(n)));
        reloco::span<std::byte>(memory).first(answer.size()).copy_from(answer);
        started = false;
      }
      return started ? 1 : 0;
    case 0x58:
    case 0x64:
      return static_cast<std::uint32_t>(memory.size());
    default:
      return 0;
    }
  }
  void write(std::uint64_t reg, std::uint32_t v) {
    if (reg == 0x08 && v == 1)
      ours = true;
    else if (reg == 0x08 && v == 2)
      ours = false;
    else if (reg == 0x40 && ours)
      is_ready = v == 1;
    else if (reg == 0x4C && v == 1 && ours && is_ready) {
      started = true;
      slow = 0;
    } else if (reg == 0x48) {
      cancelled = cancelled || v == 1;
      started = false;
    } else {
      ++violations;
    }
  }
};
struct crb_window {
  const test_cell<crb_chip> &chip;
};
struct crb_memory {
  const test_cell<crb_chip> &chip;
};

/** Registers behind SPI: checks the header, and lets the driver wait. */
struct spi_chip {
  const test_cell<fifo_chip> &chip;
};
struct i2c_chip {
  const test_cell<fifo_chip> &chip;
  std::uint32_t selected = 0;
  int busy = 0; ///< Does not answer that often.
};

template <typename T> reloco::result<T> no() { return reloco::unexpected(error::unsupported_operation); }

} // namespace

template <> struct structo::io_space_traits<fifo_window> {
  static reloco::result<std::uint8_t> read8(fifo_window &w, std::uint64_t a) noexcept {
    return w.chip->read(static_cast<std::uint32_t>(a));
  }
  static reloco::result<std::uint16_t> read16(fifo_window &, std::uint64_t) noexcept { return no<std::uint16_t>(); }
  static reloco::result<std::uint32_t> read32(fifo_window &, std::uint64_t) noexcept { return no<std::uint32_t>(); }
  static reloco::result<std::uint64_t> read64(fifo_window &, std::uint64_t) noexcept { return no<std::uint64_t>(); }
  static reloco::result<void> write8(fifo_window &w, std::uint64_t a, std::uint8_t v) noexcept {
    w.chip->write(static_cast<std::uint32_t>(a), v);
    return {};
  }
  static reloco::result<void> write16(fifo_window &, std::uint64_t, std::uint16_t) noexcept { return no<void>(); }
  static reloco::result<void> write32(fifo_window &, std::uint64_t, std::uint32_t) noexcept { return no<void>(); }
  static reloco::result<void> write64(fifo_window &, std::uint64_t, std::uint64_t) noexcept { return no<void>(); }
};
template <> struct structo::io_space_traits<crb_window> {
  static reloco::result<std::uint8_t> read8(crb_window &, std::uint64_t) noexcept { return no<std::uint8_t>(); }
  static reloco::result<std::uint16_t> read16(crb_window &, std::uint64_t) noexcept { return no<std::uint16_t>(); }
  static reloco::result<std::uint32_t> read32(crb_window &w, std::uint64_t a) noexcept { return w.chip->read(a); }
  static reloco::result<std::uint64_t> read64(crb_window &, std::uint64_t) noexcept { return no<std::uint64_t>(); }
  static reloco::result<void> write8(crb_window &, std::uint64_t, std::uint8_t) noexcept { return no<void>(); }
  static reloco::result<void> write16(crb_window &, std::uint64_t, std::uint16_t) noexcept { return no<void>(); }
  static reloco::result<void> write32(crb_window &w, std::uint64_t a, std::uint32_t v) noexcept {
    w.chip->write(a, v);
    return {};
  }
  static reloco::result<void> write64(crb_window &, std::uint64_t, std::uint64_t) noexcept { return no<void>(); }
};
template <> struct structo::io_space_traits<crb_memory> {
  static reloco::result<std::uint8_t> read8(crb_memory &w, std::uint64_t a) noexcept {
    return std::to_integer<std::uint8_t>(w.chip->memory.at(static_cast<std::size_t>(a)));
  }
  static reloco::result<std::uint16_t> read16(crb_memory &, std::uint64_t) noexcept { return no<std::uint16_t>(); }
  static reloco::result<std::uint32_t> read32(crb_memory &, std::uint64_t) noexcept { return no<std::uint32_t>(); }
  static reloco::result<std::uint64_t> read64(crb_memory &, std::uint64_t) noexcept { return no<std::uint64_t>(); }
  static reloco::result<void> write8(crb_memory &w, std::uint64_t a, std::uint8_t v) noexcept {
    w.chip->memory.at(static_cast<std::size_t>(a)) = std::byte{v};
    return {};
  }
  static reloco::result<void> write16(crb_memory &, std::uint64_t, std::uint16_t) noexcept { return no<void>(); }
  static reloco::result<void> write32(crb_memory &, std::uint64_t, std::uint32_t) noexcept { return no<void>(); }
  static reloco::result<void> write64(crb_memory &, std::uint64_t, std::uint64_t) noexcept { return no<void>(); }
};
template <> struct structo::hw::spi_traits<spi_chip> {
  static reloco::result<void> try_transfer(spi_chip &c, const spi_transfer &t) noexcept {
    EXPECT_TRUE(t.waits);
    EXPECT_EQ(t.command.size(), 4u);
    const auto head = [&](std::size_t i) { return std::to_integer<std::uint32_t>(t.command[i]); };
    const std::size_t n = (head(0) & 0x3F) + 1;
    EXPECT_EQ(head(1), 0xD4u);
    const std::uint32_t reg = (head(2) << 8) | head(3);
    const bool reading = (head(0) & 0x80) != 0;
    EXPECT_EQ(n, reading ? t.in.size() : t.out.size());
    for (std::size_t i = 0; i < n; ++i) {
      const std::uint32_t at = reg == 0x24 ? reg : reg + static_cast<std::uint32_t>(i);
      if (reading)
        t.in[i] = std::byte{c.chip->read(at)};
      else
        c.chip->write(at, std::to_integer<std::uint8_t>(t.out[i]));
    }
    return {};
  }
};
template <> struct structo::hw::i2c_traits<i2c_chip> {
  static reloco::result<void> try_transfer(i2c_chip &c, const i2c_transfer &t) noexcept {
    if (t.address != 0x2E || ++c.busy % 3 == 0)
      return reloco::unexpected(error::no_such_device);
    if (!t.command.empty()) {
      const auto r = std::to_integer<std::uint32_t>(t.command[0]);
      c.selected = r == 0x04 ? 0 : r == 0x48 ? 0xF00 : r;
      EXPECT_NE(r, 0u); // the locality
    }
    const auto at = [&](std::size_t i) {
      return c.selected == 0x24 ? c.selected : c.selected + static_cast<std::uint32_t>(i);
    };
    for (std::size_t i = 0; i < t.data.size(); ++i)
      c.chip->write(at(i), std::to_integer<std::uint8_t>(t.data[i]));
    for (std::size_t i = 0; i < t.reply.size(); ++i)
      t.reply[i] = std::byte{c.chip->read(at(i))};
    return {};
  }
};

namespace {

/** Answers with what the test gave it, and keeps the commands. */
struct scripted : brain {
  std::vector<std::string> answers{};
  std::vector<std::string> asked{};
  std::size_t used = 0;
  std::string last() const { return asked.at(asked.size() - 1); }
  void say(std::vector<std::string> next) {
    answers = std::move(next);
    used = 0;
  }
  bytes execute(const bytes &command) override {
    std::string hex;
    for (const std::byte b : command) {
      constexpr reloco::string_view digits = "0123456789abcdef";
      hex.push_back(digits[std::to_integer<std::size_t>(b) >> 4]);
      hex.push_back(digits[std::to_integer<std::size_t>(b) & 15]);
    }
    asked.push_back(hex);
    if (used >= answers.size())
      return bytes(10);
    const std::string next = answers.at(used++);
    bytes out(next.size() / 2);
    EXPECT_TRUE(reloco::hex_decode(next, out).has_value());
    return out;
  }
};

/** A transport without registers. */
struct direct {
  const test_cell<scripted> &tpm;
  reloco::result<std::size_t> transmit(reloco::span<std::byte> buffer, std::size_t size) const noexcept {
    const bytes answer = tpm->execute(copy_of(buffer.first(size)));
    buffer.first(answer.size()).copy_from(answer);
    return answer.size();
  }
};

reloco::array<std::byte, 32> filled(std::uint8_t v) {
  reloco::array<std::byte, 32> a{};
  for (std::byte &b : a)
    b = std::byte{v};
  return a;
}

} // namespace

TEST(Tpm2, SpeaksTheProtocol) {
  const test_cell<scripted> script{};
  const direct wire{script};
  reloco::array<std::byte, 1024> buffer{};
  tpm::tpm2 tpm(wire, buffer);

  script->say({"80010000000a00000100"});
  EXPECT_TRUE(tpm.startup()); // somebody else did it
  EXPECT_EQ(script->last(), "80010000000c000001440000");
  EXPECT_EQ(tpm.last_code(), 0x100u);

  script->say({"80010000000a00000922", "80010000000a0000090a", "80010000000a00000000"});
  EXPECT_TRUE(tpm.self_test()); // asks again
  EXPECT_EQ(script->asked.size(), 4u);
  EXPECT_EQ(script->last(), "80010000000b0000014300");

  script->say({"80010000001100000000"
               "0003"
               "0102ff"
               "0000",
               "80010000000d00000000"
               "0001"
               "07"});
  reloco::array<std::byte, 4> r{};
  EXPECT_TRUE(tpm.random(r)); // in two parts
  EXPECT_EQ(r[2], std::byte{0xFF});
  EXPECT_EQ(r[3], std::byte{0x07});

  script->say({"80020000001300000000"
               "00000000"
               "0000010000"});
  const auto digest = filled(0xAB);
  EXPECT_TRUE(tpm.extend(8, tpm::hash::sha256, digest));
  EXPECT_EQ(script->last(), "8002000000410000018200000008"
                            "00000009"
                            "40000009"
                            "0000"
                            "00"
                            "0000"
                            "00000001"
                            "000b"
                            "abababababababababababababababababababababababababababababababab");
  EXPECT_EQ(tpm.extend(8, tpm::hash::sha1, digest).error(), error::invalid_argument);
}

TEST(Tpm2, SaysWhatIsWrong) {
  const test_cell<scripted> script{};
  const direct wire{script};
  reloco::array<std::byte, 64> buffer{};
  tpm::tpm2 tpm(wire, buffer);
  auto code = [&](const char *hex) {
    script->say({std::string("80010000000a") + hex});
    return tpm.self_test().error();
  };
  EXPECT_EQ(code("0000098e"), error::permission_denied); // AUTH_FAIL, first session
  EXPECT_EQ(code("0000099d"), error::permission_denied); // POLICY_FAIL
  EXPECT_EQ(code("00000921"), error::permission_denied);
  EXPECT_EQ(code("0000018b"), error::not_found);
  EXPECT_EQ(code("0000014a"), error::not_found);
  EXPECT_EQ(code("0000014c"), error::already_exists);
  EXPECT_EQ(code("000001df"), error::security_violation); // INTEGRITY, first parameter
  EXPECT_EQ(code("00000902"), error::no_space);
  EXPECT_EQ(code("00000143"), error::unsupported_operation);
  EXPECT_EQ(code("000001d5"), error::invalid_argument);
  EXPECT_EQ(code("00000101"), error::io_error);
  EXPECT_EQ(tpm.last_code(), 0x101u);

  // Answers that are cut off.
  script->say({"80010000000b0000000000"});
  reloco::array<std::byte, 4> r{};
  EXPECT_EQ(tpm.random(r).error(), error::out_of_bounds);
  script->say({"80010000000c000000000005"});
  EXPECT_FALSE(tpm.random(r));
  script->say({"80010000000c000000000000"});
  EXPECT_EQ(tpm.random(r).error(), error::io_error);
  script->say({"800100000011000000000005"
               "0102030405"});
  EXPECT_EQ(tpm.random(r).error(), error::io_error); // more than asked for
  // A command that does not fit.
  EXPECT_EQ(tpm.create_storage_key().error(), error::capacity_exceeded);
}

namespace {

template <typename Transport> void check_transport(const Transport &wire, const test_cell<scripted> &script) {
  reloco::array<std::byte, 600> buffer{};
  buffer[5] = std::byte{200}; // the size
  buffer[1] = std::byte{1};
  buffer[199] = std::byte{0x77};
  std::string answer = "8001000001f400000000";
  for (int i = 10; i < 500; ++i)
    answer += "5a";
  script->say({answer});
  const auto n = wire.transmit(buffer, 200);
  ASSERT_TRUE(n) << static_cast<int>(n.error());
  EXPECT_EQ(*n, 500u);
  EXPECT_EQ(buffer[499], std::byte{0x5A});
  EXPECT_EQ(buffer[500], std::byte{0});
  ASSERT_EQ(script->asked.size(), 1u);
  EXPECT_EQ(script->asked.at(0).size(), 400u);
  EXPECT_EQ(script->asked.at(0).substr(396), "0077");
  // Longer than the memory for it.
  script->say({answer});
  buffer[1] = std::byte{1};
  buffer[2] = buffer[3] = buffer[4] = std::byte{0};
  buffer[5] = std::byte{12};
  EXPECT_EQ(wire.transmit(buffer.as_span().first(499), 12).error(), error::capacity_exceeded);
  // And one more, to see that nothing is left of that.
  script->say({"80010000000a00000000"});
  buffer[2] = buffer[3] = buffer[4] = std::byte{0};
  buffer[5] = std::byte{12};
  EXPECT_EQ(wire.transmit(buffer, 12).value_or(0), 10u);
  EXPECT_EQ(wire.transmit(buffer, 9).error(), error::invalid_argument);
  EXPECT_EQ(wire.transmit(buffer, 601).error(), error::invalid_argument);
}

} // namespace

TEST(TpmTransport, FifoInMemory) {
  const test_cell<scripted> script{};
  const test_cell<fifo_chip> chip(*script);
  fifo_window window{chip};
  const tpm::tis_mmio regs{io_space_ref<device_io_space>(window)};
  tpm::tis_options quick;
  quick.timeout_ms = 20;
  quick.command_timeout_ms = 20;
  const tpm::tis wire(regs, env, quick);
  EXPECT_EQ(wire.id().value_or(0), 0x1014u);
  check_transport(wire, script);
  EXPECT_EQ(chip->violations, 0u);
  EXPECT_FALSE(chip->ours);

  reloco::array<std::byte, 64> buffer{};
  buffer[5] = std::byte{12};
  chip->short_by_one = true; // more than its header says
  script->say({"80010000000a00000000"});
  EXPECT_EQ(wire.transmit(buffer, 12).error(), error::io_error);
  chip->short_by_one = false;
  chip->dead = true;
  buffer[5] = std::byte{12};
  EXPECT_EQ(wire.transmit(buffer, 12).error(), error::timed_out);
  EXPECT_FALSE(chip->ours);
  buffer[5] = std::byte{13}; // not the size it has
  EXPECT_EQ(wire.transmit(buffer, 12).error(), error::io_error);
}

TEST(TpmTransport, FifoBehindSpiAndI2c) {
  {
    const test_cell<scripted> script{};
    const test_cell<fifo_chip> chip(*script);
    chip->burst = 100;
    spi_chip device{chip};
    const tpm::tis_spi regs{hw::spi_ref(device)};
    const tpm::tis wire(regs, env);
    EXPECT_EQ(wire.id().value_or(0), 0x1014u);
    check_transport(wire, script);
    EXPECT_EQ(chip->violations, 0u);
  }
  const test_cell<scripted> script{};
  const test_cell<fifo_chip> chip(*script);
  i2c_chip device{chip};
  const tpm::tis_i2c regs{hw::i2c_ref(device), env};
  const tpm::tis wire(regs, env);
  EXPECT_EQ(wire.id().value_or(0), 0x1014u);
  check_transport(wire, script);
  EXPECT_EQ(chip->violations, 0u);
}

TEST(TpmTransport, Crb) {
  const test_cell<scripted> script{};
  const test_cell<crb_chip> chip(*script);
  crb_window window{chip};
  crb_memory memory{chip};
  tpm::crb_options quick;
  quick.timeout_ms = 20;
  quick.command_timeout_ms = 20;
  const tpm::crb wire(io_space_ref<device_io_space>(window), io_space_ref<device_io_space>(memory), env, quick);
  check_transport(wire, script);
  EXPECT_EQ(chip->violations, 0u);
  EXPECT_FALSE(chip->ours);
  chip->dead = true;
  reloco::array<std::byte, 64> buffer{};
  buffer[5] = std::byte{12};
  EXPECT_EQ(wire.transmit(buffer, 12).error(), error::timed_out);
  EXPECT_TRUE(chip->cancelled);
}

TEST(TpmEventLog, IsReadAndReplayed) {
  reloco::array<std::byte, 600> memory{};
  tpm::event_log log(memory);
  EXPECT_EQ(log.begin(0).error(), error::invalid_argument);
  const std::uint32_t banks = tpm::bank_bit(tpm::hash::sha1) | tpm::bank_bit(tpm::hash::sha256);
  ASSERT_TRUE(log.begin(banks));
  EXPECT_EQ(log.bytes().size(), 32u + 16 + 12 + 8 + 1);

  const test_cell<scripted> script{};
  const direct wire{script};
  reloco::array<std::byte, 256> buffer{};
  tpm::tpm2 tpm(wire, buffer);
  tpm::measurer measure(tpm, log, banks);
  const auto text = [](reloco::string_view s) { return s.as_bytes(); };
  const auto ok = [&](int n) {
    script->say(std::vector<std::string>(static_cast<std::size_t>(n), "80020000001300000000"
                                                                      "00000000"
                                                                      "0000010000"));
  };
  ok(2);
  ASSERT_TRUE(measure(8, tpm::event::ipl, text("abc"), "kernel"));
  EXPECT_EQ(script->asked.size(), 2u); // one for each bank
  EXPECT_NE(script->asked.at(0).find("a9993e364706816aba3e25717850c26c9cd0d89d"), std::string::npos);
  ok(2);
  ASSERT_TRUE(measure.separate(8));
  ok(2);
  ASSERT_TRUE(measure(9, tpm::event::ipl, text(""), ""));

  {
    auto reader = tpm::event_log_reader::open(log.bytes()).value();
    EXPECT_EQ(reader.banks(), banks);
    tpm::logged_event e;
    ASSERT_TRUE(reader.next(e).value_or(false));
    EXPECT_EQ(e.pcr, 8u);
    EXPECT_EQ(e.type, tpm::event::ipl);
    EXPECT_EQ(chars(e.data), "kernel");
    EXPECT_EQ(e.digest(tpm::hash::sha1).size(), 20u);
    EXPECT_TRUE(e.digest(tpm::hash::sha512).empty());
  }
  reloco::array<std::byte, 32> pcr{};
  ASSERT_TRUE(tpm::event_log_reader::open(log.bytes()).value().replay(8, tpm::hash::sha256, pcr));
  // By hand.
  reloco::sha256_digest want{};
  const reloco::array<std::byte, 4> zeros{};
  for (const reloco::sha256_digest &d : {reloco::sha256(text("abc")).value(), reloco::sha256(zeros).value()}) {
    reloco::sha256_hasher h;
    want = h.update(want).update(d).finish().value();
  }
  EXPECT_EQ(pcr, want);

  // Another program goes on with the log.
  const std::size_t size = log.bytes().size();
  tpm::event_log later(memory);
  ASSERT_TRUE(later.resume());
  EXPECT_EQ(later.bytes().size(), size);
  EXPECT_EQ(later.banks(), banks);
  EXPECT_FALSE(later.fits(600));

  // A bank that the log does not have, and no more room: nothing is measured.
  script->asked.clear();
  tpm::measurer other(tpm, later, banks | tpm::bank_bit(tpm::hash::sha384));
  EXPECT_EQ(other(8, 1, text("x"), "").error(), error::unsupported_operation);
  tpm::measurer same(tpm, later, banks);
  const reloco::array<std::byte, 600> much{};
  EXPECT_EQ(same(8, 1, text("x"), chars(much)).error(), error::no_space);
  EXPECT_TRUE(script->asked.empty());

  // Whatever is in the memory, reading it ends.
  for (std::size_t i = 0; i < size; ++i) {
    reloco::array<std::byte, 600> broken = memory;
    broken[i] ^= std::byte{0xFF};
    auto r = tpm::event_log_reader::open(broken);
    tpm::logged_event e;
    for (int n = 0; r && r->next(e).value_or(false); ++n)
      ASSERT_LT(n, 100);
    EXPECT_FALSE(tpm::event_log_reader::open(memory.as_span().first(i < 69 ? i : 0)));
  }
}

#ifdef STRUCTO_TEST_SWTPM
namespace {

/** A software TPM with its state in a directory, so that it can be switched off and on. */
struct swtpm : brain {
  std::filesystem::path dir;
  pid_t pid = -1;
  int fd = -1;

  static bool installed() {
    RELOCO_UNSAFE("a constant string") { return std::system("command -v swtpm >/dev/null 2>&1") == 0; }
  }

  swtpm() {
    std::string name = (std::filesystem::temp_directory_path() / "structo-tpm-XXXXXX").string();
    RELOCO_UNSAFE("mkdtemp changes the last letters of the string") { EXPECT_NE(::mkdtemp(name.data()), nullptr); }
    dir = name;
    on();
  }
  ~swtpm() override {
    off();
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
  }
  void on() {
    const std::string state = "dir=" + dir.string(), path = (dir / "s").string();
    const std::string server = "type=unixio,path=" + path;
    RELOCO_UNSAFE("system calls, with strings and an address that live here") {
      pid = ::fork();
      if (pid == 0) {
        ::execlp("swtpm", "swtpm", "socket", "--tpm2", "--tpmstate", state.c_str(), "--server", server.c_str(),
                 "--flags", "not-need-init", "--log", "level=0", static_cast<char *>(nullptr));
        ::_exit(127);
      }
      sockaddr_un a{};
      a.sun_family = AF_UNIX;
      path.copy(a.sun_path, sizeof(a.sun_path) - 1);
      for (int i = 0; i < 500; ++i) {
        fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (::connect(fd, reinterpret_cast<const sockaddr *>(&a), sizeof(a)) == 0)
          return;
        ::close(fd);
        fd = -1;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    }
    ADD_FAILURE() << "swtpm does not start";
  }
  void off() {
    if (fd >= 0)
      ::close(fd);
    fd = -1;
    if (pid > 0) {
      ::kill(pid, SIGKILL); // the power goes off
      RELOCO_UNSAFE("without a place for the status") { ::waitpid(pid, nullptr, 0); }
    }
    pid = -1;
    std::error_code ignored;
    std::filesystem::remove(dir / "s", ignored);
  }
  bytes execute(const bytes &command) override {
    bytes answer(4096);
    RELOCO_UNSAFE("send and recv, with the sizes of the vectors") {
      if (::send(fd, command.data(), command.size(), 0) != static_cast<ssize_t>(command.size()))
        return bytes(10, std::byte{0xFF});
      const ssize_t n = ::recv(fd, answer.data(), answer.size(), 0);
      answer.resize(n > 0 ? static_cast<std::size_t>(n) : 0);
    }
    return answer;
  }
};

struct RealTpm : ::testing::Test {
  void SetUp() override {
    if (!swtpm::installed())
      GTEST_SKIP() << "swtpm is not installed";
  }
};

} // namespace

TEST_F(RealTpm, MeasuresAndSeals) {
  const test_cell<swtpm> soft{};
  const test_cell<fifo_chip> chip(*soft);
  chip->burst = 64;
  fifo_window window{chip};
  const tpm::tis_mmio regs{io_space_ref<device_io_space>(window)};
  const tpm::tis wire(regs, env);
  reloco::array<std::byte, 1024> buffer{};
  tpm::tpm2 tpm(wire, buffer);
  ASSERT_EQ(tpm.self_test().error(), error::not_initialized);
  ASSERT_TRUE(tpm.startup());
  ASSERT_TRUE(tpm.startup());
  ASSERT_TRUE(tpm.self_test(true));
  EXPECT_EQ(tpm.property(0x105).value_or(0), 0x49424D00u); // "IBM"
  EXPECT_EQ(tpm.property(0x1FF).error(), error::not_found);
  reloco::array<std::byte, 100> random{};
  ASSERT_TRUE(tpm.random(random));
  // The last 16 are filled, too: all of them 0 by chance is once in 2^128.
  EXPECT_TRUE(random.as_span().last(16).any([](std::byte b) { return b != std::byte{0}; }));

  // Measured boot, in all banks.
  const std::uint32_t banks = tpm.active_banks().value_or(0);
  ASSERT_NE(banks & tpm::bank_bit(tpm::hash::sha256), 0u);
  reloco::array<std::byte, 2048> memory{};
  tpm::event_log log(memory);
  ASSERT_TRUE(log.begin(banks));
  tpm::measurer measure(tpm, log, banks);
  ASSERT_TRUE(measure(8, tpm::event::ipl, reloco::string_view("kernel image").as_bytes(), "kernel"));
  ASSERT_TRUE(measure(9, tpm::event::ipl, reloco::string_view("quiet").as_bytes(), "command line"));
  ASSERT_TRUE(measure.separate(8));
  const auto reader = tpm::event_log_reader::open(log.bytes()).value();
  for (const tpm::hash h : tpm::known_hashes) {
    if ((banks & tpm::bank_bit(h)) == 0)
      continue;
    for (const unsigned pcr : {7u, 8u, 9u}) {
      reloco::array<std::byte, 64> said{}, is{};
      ASSERT_TRUE(reader.replay(pcr, h, said.as_span().first(tpm::digest_size(h))));
      ASSERT_TRUE(tpm.read_pcr(pcr, h, is.as_span().first(tpm::digest_size(h))));
      EXPECT_EQ(said, is) << pcr;
    }
  }
  const auto ones = filled(1);
  ASSERT_TRUE(tpm.extend(16, tpm::hash::sha256, ones));
  ASSERT_TRUE(tpm.reset_pcr(16));
  EXPECT_FALSE(tpm.reset_pcr(8));

  // Sealed to what was measured, and to a PIN.
  const reloco::array<std::byte, 32> key = filled(0x42);
  tpm::seal_options plain;
  plain.pcrs = tpm::pcr_set::of({8, 9});
  tpm::seal_options with_pin = plain;
  with_pin.pin = reloco::string_view("1234").as_bytes();
  tpm::seal_options pin_only;
  pin_only.pin = with_pin.pin;
  reloco::array<std::byte, tpm::max_sealed_size> file1{}, file2{}, file3{}, file4{};
  const auto sealed1 = tpm::seal(tpm, key, plain, file1);
  ASSERT_TRUE(sealed1) << static_cast<int>(sealed1.error()) << " " << std::hex << tpm.last_code();
  const auto sealed2 = tpm::seal(tpm, key, with_pin, file2);
  ASSERT_TRUE(sealed2) << std::hex << tpm.last_code();
  const auto sealed3 = tpm::seal(tpm, key, pin_only, file3);
  ASSERT_TRUE(sealed3) << std::hex << tpm.last_code();
  // For a kernel to come: PCR 8 will be something else.
  reloco::sha256_hasher values;
  const auto next = filled(0x99);
  reloco::array<std::byte, 32> pcr9{};
  ASSERT_TRUE(tpm.read_pcr(9, tpm::hash::sha256, pcr9));
  const auto expected = values.update(next).update(pcr9).finish().value();
  tpm::seal_options future = plain;
  future.expected_pcrs = expected;
  const auto sealed4 = tpm::seal(tpm, key, future, file4);
  ASSERT_TRUE(sealed4) << std::hex << tpm.last_code();
  for (const auto &s : {*sealed1, *sealed2, *sealed3, *sealed4}) {
    const auto text = chars(s), secret = chars(key);
    EXPECT_EQ(text.find(secret), reloco::string_view::npos);
  }
  reloco::array<std::byte, tpm::max_sealed_size> file5{};
  EXPECT_EQ(tpm::seal(tpm, key, tpm::seal_options{}, file5).error(), error::invalid_argument); // for anybody
  EXPECT_EQ(tpm::seal(tpm, key, plain, file5.as_span().first(100)).error(), error::capacity_exceeded);

  reloco::array<std::byte, 64> out{};
  EXPECT_EQ(tpm::unseal(tpm, *sealed1, {}, out).value_or(0), 32u) << std::hex << tpm.last_code();
  EXPECT_EQ(chars(out.as_span().first(32)), chars(key));
  out = {};
  EXPECT_EQ(tpm::unseal(tpm, *sealed2, with_pin.pin, out).value_or(0), 32u) << std::hex << tpm.last_code();
  EXPECT_EQ(out[31], std::byte{0x42});
  EXPECT_EQ(tpm::unseal(tpm, *sealed3, with_pin.pin, out).value_or(0), 32u) << std::hex << tpm.last_code();
  EXPECT_EQ(tpm::unseal(tpm, *sealed2, reloco::string_view("1235").as_bytes(), out).error(), error::permission_denied);
  EXPECT_EQ(tpm::unseal(tpm, *sealed2, {}, out).error(), error::permission_denied);
  EXPECT_EQ(tpm::unseal(tpm, *sealed1, with_pin.pin, out).error(), error::permission_denied);
  EXPECT_EQ(tpm::unseal(tpm, *sealed1, {}, out.as_span().first(31)).error(), error::capacity_exceeded);
  EXPECT_EQ(tpm::unseal(tpm, *sealed4, {}, out).error(), error::permission_denied);
  reloco::array<std::byte, tpm::max_sealed_size> changed = file1;
  changed[60] ^= std::byte{1};
  EXPECT_EQ(tpm::unseal(tpm, changed.as_span().first(sealed1->size()), {}, out).error(), error::security_violation);
  EXPECT_EQ(tpm::unseal(tpm, sealed1->first(20), {}, out).error(), error::out_of_bounds);
  // Nobody forgot anything in the TPM's memory: it has room for three objects only.
  for (int i = 0; i < 5; ++i)
    ASSERT_EQ(tpm::unseal(tpm, *sealed1, {}, out).value_or(0), 32u) << std::hex << tpm.last_code();

  // Once more is measured, it stays closed.
  ASSERT_TRUE(tpm.extend(8, tpm::hash::sha256, ones));
  EXPECT_EQ(tpm::unseal(tpm, *sealed1, {}, out).error(), error::permission_denied);
  EXPECT_EQ(tpm::unseal(tpm, *sealed2, with_pin.pin, out).error(), error::permission_denied);
  EXPECT_EQ(tpm::unseal(tpm, *sealed3, with_pin.pin, out).value_or(0), 32u);

  // The machine starts again, with the same programs.
  ASSERT_TRUE(tpm.shutdown());
  soft->off();
  soft->on();
  ASSERT_TRUE(tpm.startup());
  EXPECT_EQ(tpm::unseal(tpm, *sealed1, {}, out).error(), error::permission_denied); // before it has measured them
  reloco::array<std::byte, 2048> memory2{};
  tpm::event_log log2(memory2);
  ASSERT_TRUE(log2.begin(banks));
  tpm::measurer again(tpm, log2, banks);
  ASSERT_TRUE(again(8, tpm::event::ipl, reloco::string_view("kernel image").as_bytes(), "kernel"));
  ASSERT_TRUE(again(9, tpm::event::ipl, reloco::string_view("quiet").as_bytes(), "command line"));
  ASSERT_TRUE(again.separate(8));
  EXPECT_EQ(tpm::unseal(tpm, *sealed1, {}, out).value_or(0), 32u) << std::hex << tpm.last_code();
  // With a key that stays in the TPM.
  const auto root = tpm.create_storage_key();
  ASSERT_TRUE(root);
  ASSERT_TRUE(tpm.make_persistent(*root, tpm::storage_root_key));
  ASSERT_TRUE(tpm.flush(*root));
  EXPECT_EQ(tpm::unseal(tpm, *sealed1, {}, out, tpm::storage_root_key).value_or(0), 32u);
  ASSERT_TRUE(tpm.remove_persistent(tpm::storage_root_key));
  EXPECT_FALSE(tpm::unseal(tpm, *sealed1, {}, out, tpm::storage_root_key));

  // Too many wrong PINs.
  error last = error::io_error;
  for (int i = 0; i < 40 && tpm.last_code() != 0x921; ++i)
    last = tpm::unseal(tpm, *sealed3, reloco::string_view("0000").as_bytes(), out).error();
  EXPECT_EQ(last, error::permission_denied);
  EXPECT_EQ(tpm::unseal(tpm, *sealed3, with_pin.pin, out).error(), error::permission_denied); // locked
  EXPECT_EQ(tpm::unseal(tpm, *sealed1, {}, out).value_or(0), 32u);                            // not those without
  EXPECT_EQ(chip->violations, 0u);
}

TEST_F(RealTpm, CountsUpOnly) {
  const test_cell<swtpm> soft{};
  const test_cell<crb_chip> chip(*soft);
  crb_window window{chip};
  crb_memory memory{chip};
  const tpm::crb wire(io_space_ref<device_io_space>(window), io_space_ref<device_io_space>(memory), env);
  reloco::array<std::byte, 1024> buffer{};
  tpm::tpm2 tpm(wire, buffer);
  ASSERT_TRUE(tpm.startup());
  {
    tpm::rollback_counter counter(tpm, 0x0150'0001);
    EXPECT_EQ(counter.read().value_or(9), 0u);
    ASSERT_TRUE(counter.lock());
    ASSERT_TRUE(counter.advance_to(3)) << std::hex << tpm.last_code();
    EXPECT_EQ(counter.read().value_or(9), 3u);
    ASSERT_TRUE(counter.advance_to(2));
    EXPECT_EQ(counter.read().value_or(9), 3u);
    ASSERT_TRUE(counter.advance_to(7));
    ASSERT_TRUE(counter.lock());
    EXPECT_EQ(counter.advance_to(8).error(), error::permission_denied);
    EXPECT_FALSE(tpm.nv_undefine(tpm::owner, 0x0150'0001));
  }
  ASSERT_TRUE(tpm.disable_platform());
  EXPECT_EQ(tpm.nv_undefine(tpm::platform, 0x0150'0001).error(), error::permission_denied);

  // The owner's memory: a counter of the TPM's own, and data.
  ASSERT_TRUE(tpm.nv_define(tpm::owner, 0x0180'0001, tpm::nv::counter | tpm::nv::owner_write | tpm::nv::owner_read, 8));
  reloco::array<std::byte, 8> a{}, b{};
  EXPECT_EQ(tpm.nv_read(tpm::owner, 0x0180'0001, a).error(), error::not_found); // not written yet
  ASSERT_TRUE(tpm.nv_increment(tpm::owner, 0x0180'0001));
  ASSERT_TRUE(tpm.nv_read(tpm::owner, 0x0180'0001, a));
  ASSERT_TRUE(tpm.nv_increment(tpm::owner, 0x0180'0001));
  ASSERT_TRUE(tpm.nv_read(tpm::owner, 0x0180'0001, b));
  EXPECT_EQ(std::to_integer<int>(b[7]), std::to_integer<int>(a[7]) + 1);
  ASSERT_TRUE(tpm.nv_define(tpm::owner, 0x0180'0002, tpm::nv::owner_write | tpm::nv::owner_read, 700));
  reloco::array<std::byte, 700> data{}, back{};
  for (std::size_t i = 0; i < data.size(); ++i)
    data[i] = static_cast<std::byte>(i % 251);
  ASSERT_TRUE(tpm.nv_write(tpm::owner, 0x0180'0002, data));
  ASSERT_TRUE(tpm.nv_read(tpm::owner, 0x0180'0002, back));
  EXPECT_EQ(data, back);
  EXPECT_EQ(tpm.nv_define(tpm::owner, 0x0180'0002, tpm::nv::owner_write | tpm::nv::owner_read, 8).error(),
            error::already_exists);
  ASSERT_TRUE(tpm.nv_undefine(tpm::owner, 0x0180'0002));

  soft->off();
  soft->on();
  ASSERT_TRUE(tpm.startup());
  tpm::rollback_counter counter(tpm, 0x0150'0001);
  EXPECT_EQ(counter.read().value_or(9), 7u);
  ASSERT_TRUE(counter.advance_to(8));
  EXPECT_EQ(counter.read().value_or(9), 8u);
  EXPECT_EQ(chip->violations, 0u);
}
#endif
