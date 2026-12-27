// SPDX-FileCopyrightText: 2026 Jarosław Pelczar
//
// SPDX-License-Identifier: BSD-2-Clause

// The GDB stub, talked to as GDB would. `examples/baremetal_qemu_virt_gdb` and `examples/gdb_stub_linux_demo.cpp` do it
// with GDB itself.

#include <gtest/gtest.h>

#include "scoped_threads.hpp"
#include "test_cell.hpp"

#include <structo/arch/arm64/debug_regs.hpp>
#include <structo/arch/x86/debug_regs.hpp>
#include <structo/debug/gdb_stub.hpp>

#include <reloco/array.hpp>
#include <reloco/span.hpp>
#include <reloco/vector.hpp>

#include <atomic>
#include <string>
#include <thread>

using namespace structo::debug;
namespace arm64 = structo::arch::arm64;
namespace x86 = structo::arch::x86;
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

namespace {

std::string packet(const std::string &data) {
  u8 sum = 0;
  for (const char c : data)
    sum = static_cast<u8>(sum + static_cast<u8>(c));
  const std::string digits = "0123456789abcdef";
  return "$" + data + "#" + digits.at(sum >> 4) + digits.at(sum & 15);
}

constexpr u64 ram = 0x8000'0000;

/** A machine: some memory, and what the debugger does to it. GDB's side is a script written in advance: the stub
 * returns to the test when it lets the machine go. */
struct machine {
  test_cell<reloco::array<u8, 4096>> memory{};
  test_cell<std::string> input{};
  test_cell<std::string> output{};
  test_cell<std::size_t> at{std::size_t{0}};
  test_cell<reloco::vector<hardware_point>> points{};
  test_cell<int> stepping{0};
  test_cell<int> killed{0};

  reloco::optional<u8> get() const noexcept {
    if (*at == input->size())
      return reloco::nullopt;
    return static_cast<u8>(input->at((*at)++));
  }
  void put(u8 c) const noexcept { output->push_back(static_cast<char>(c)); }
  bool read_memory(u64 address, reloco::span<u8> out) const noexcept {
    if (address < ram || address - ram > memory->size() || memory->size() - (address - ram) < out.size())
      return false;
    out.copy_from(memory->as_span().subspan(address - ram, out.size()));
    return true;
  }
  bool write_memory(u64 address, reloco::span<const u8> data) const noexcept {
    if (address < ram || address - ram > memory->size() || memory->size() - (address - ram) < data.size())
      return false;
    memory->as_span().subspan(address - ram, data.size()).copy_from(data);
    return true;
  }
  void set_stepping(bool on) const noexcept { *stepping = on ? 1 : 0; }
  std::size_t hardware_slots(point_kind) const noexcept { return 2; }
  bool accepts(const hardware_point &p) const noexcept { return arm64::debug_point_fits(p); }
  void load_points(reloco::span<const hardware_point> all) const noexcept {
    points->clear();
    for (const auto &p : all)
      EXPECT_TRUE(points->try_push_back(p).has_value());
  }
  template <typename Print> bool command(reloco::string_view line, Print &&print) const noexcept {
    if (line != "hello")
      return false;
    print("hi\n");
    return true;
  }
  void kill() const noexcept { ++*killed; }

  void word(u64 address, u32 v) const {
    for (std::size_t i = 0; i < 4; ++i)
      (*memory)[address - ram + i] = static_cast<u8>(v >> (8 * i));
  }
  [[nodiscard]] u32 word(u64 address) const {
    u32 v = 0;
    for (std::size_t i = 0; i < 4; ++i)
      v |= u32{(*memory)[address - ram + i]} << (8 * i);
    return v;
  }
  void say(const std::string &data) const { *input += packet(data); }
  /** The packets the stub has sent since the last call, and its acknowledgements, as they are. */
  [[nodiscard]] std::string heard() const {
    std::string s;
    std::swap(s, *output);
    return s;
  }
};

/** What the stub answers to @p question: one packet and its acknowledgement. */
std::string answer(const std::string &data) { return "+" + packet(data); }

constexpr stop_reason trap{stop_kind::breakpoint, gdb_signal::trap, 0};

class GdbStub : public ::testing::Test {
protected:
  machine m;
  test_cell<gdb_stub<gdb_arm64, machine>> stub{m};
  test_cell<arm64_frame> frame{};
  void SetUp() override {
    frame->pc = ram + 0x100;
    frame->sp = ram + 0x800;
    m.word(ram + 0x100, 0xD420'0000); // brk #0, compiled in
  }
  [[nodiscard]] bool stop(const stop_reason &why = trap) const { return stub->enter(0, *frame, why); }
};

} // namespace

TEST_F(GdbStub, RegistersMemoryAndContinue) {
  frame->x[0] = 0x1122334455667788;
  frame->pstate = 0x3C5;
  m.say("qSupported:swbreak+;hwbreak+");
  m.say("?");
  m.say("p0");
  m.say("p21");
  m.say("P1=0807060504030201");
  m.say("m80000010,4");
  m.say("M80000010,2:beef");
  m.say("X80000012,2:}\x03}\x5d"); // escapes: '#' and '}'
  m.say("m80000010,4");
  m.say("m1234,4");
  m.say("m80000ffe,8"); // the end of memory: what there is
  m.say("vMustReplyEmpty");
  m.say("vCont;c");
  ASSERT_TRUE(stop());
  EXPECT_EQ(m.heard(),
            answer("PacketSize=400;qXfer:features:read+;swbreak+;hwbreak+;vContSupported+;QStartNoAckMode+") +
                // Behind the compiled-in breakpoint, or it would be met for ever.
                answer("T05thread:1;1f:0008008000000000;20:0401008000000000;") + answer("8877665544332211") +
                answer("c5030000") + answer("OK") + answer("00000000") + answer("OK") + answer("OK") +
                answer("beef237d") + answer("E0e") + answer("0000") + answer("") + "+");
  EXPECT_EQ(frame->x[1], 0x0102030405060708u);
  EXPECT_EQ(frame->pc, ram + 0x104);
  EXPECT_TRUE(stub->attached());
}

TEST_F(GdbStub, AllRegistersAndTheirDescription) {
  std::string all;
  for (int i = 0; i < 33; ++i)
    all += "0100000000000000";
  m.say("G" + all + "02000000");
  m.say("g");
  m.say("G00");
  m.say("qXfer:features:read:target.xml:0,10");
  m.say("qXfer:features:read:target.xml:10000,10");
  m.say("c");
  ASSERT_TRUE(stop());
  std::string xml;
  for (const char c : gdb_arm64::target_xml().substr(0, 16))
    xml += c;
  EXPECT_EQ(m.heard(),
            answer("OK") + answer(all + "02000000") + answer("E01") + answer("m" + xml) + answer("E01") + "+");
  EXPECT_EQ(frame->pc, 1u);
}

TEST_F(GdbStub, BreakpointsAreInvisibleInMemory) {
  m.word(ram + 0x200, 0xAABB'CCDD);
  m.say("Z0,80000200,4");
  m.say("Z0,80000200,4");
  m.say("m800001fe,8");
  m.say("M80000202,1:11"); // under the breakpoint
  m.say("m80000200,4");
  m.say("Z0,1000,4");
  m.say("vCont;c:-1");
  ASSERT_TRUE(stop());
  EXPECT_EQ(m.heard(), answer("OK") + answer("OK") + answer("0000ddccbbaa0000") + answer("OK") + answer("ddcc11aa") +
                           answer("E0e") + "+");
  EXPECT_EQ(m.word(ram + 0x200), 0xD420'0000u);
  // The kernel gets there: GDB is told without asking.
  frame->pc = ram + 0x200;
  m.say("z0,80000200,4");
  m.say("D");
  ASSERT_TRUE(stop());
  EXPECT_EQ(m.heard(), packet("T05thread:1;1f:0008008000000000;20:0002008000000000;") + answer("OK") + answer("OK"));
  EXPECT_EQ(m.word(ram + 0x200), 0xAA11'CCDDu);
  EXPECT_EQ(frame->pc, ram + 0x200);
  EXPECT_FALSE(stub->attached());
}

TEST_F(GdbStub, DetachRemovesEverything) {
  m.say("Z0,80000300,4");
  m.say("Z2,80000400,8");
  m.say("D");
  ASSERT_TRUE(stop());
  EXPECT_EQ(m.word(ram + 0x300), 0u);
  EXPECT_TRUE(m.points->empty());
}

TEST_F(GdbStub, StepByTheCpu) {
  frame->pstate = gdb_arm64::debug_masked;
  m.say("vCont;s:1;c");
  ASSERT_TRUE(stop());
  EXPECT_EQ(*m.stepping, 1);
  EXPECT_EQ(frame->pstate, gdb_arm64::single_step);
  (void)m.heard();
  frame->pc += 4;
  frame->pstate = 0;
  m.say("c");
  ASSERT_TRUE(stop({stop_kind::step, gdb_signal::trap, 0}));
  EXPECT_EQ(m.heard(), packet("T05thread:1;1f:0008008000000000;20:0801008000000000;") + "+");
  EXPECT_EQ(*m.stepping, 0);
  EXPECT_EQ(frame->pstate, gdb_arm64::debug_masked);
}

TEST_F(GdbStub, Watchpoints) {
  m.say("Z2,80000400,8");
  m.say("Z4,80000410,4");
  m.say("Z3,80000420,4"); // the third of two
  m.say("Z1,80000100,4"); // but breakpoints have slots of their own
  m.say("Z2,80000404,8"); // across two doublewords
  m.say("c");
  ASSERT_TRUE(stop());
  EXPECT_EQ(m.heard(), answer("OK") + answer("OK") + answer("E0e") + answer("OK") + answer("E0e") + "+");
  EXPECT_EQ(m.points->size(), 3u);
  m.say("z2,80000400,8");
  m.say("k");
  ASSERT_TRUE(stop({stop_kind::watchpoint, gdb_signal::trap, ram + 0x412}));
  EXPECT_EQ(m.heard(),
            packet("T05thread:1;awatch:80000410;1f:0008008000000000;20:0401008000000000;") + answer("OK") + "+");
  EXPECT_EQ(*m.killed, 1);
}

TEST_F(GdbStub, DamagedPacketsAndNoAcknowledgements) {
  *m.input += "$?#00";   // wrong sum
  *m.input += "$g$?#3f"; // cut off by the next
  *m.input += "-";       // the answer got lost
  m.say("QStartNoAckMode");
  *m.input += "+";
  m.say("qC");
  m.say("c");
  ASSERT_TRUE(stop());
  const std::string state = packet("T05thread:1;1f:0008008000000000;20:0401008000000000;");
  EXPECT_EQ(m.heard(), "-+" + state + state + answer("OK") + packet("QC1"));
  frame->pc = ram + 0x100;
  m.say("QStartNoAckMode"); // as LLDB begins
  *m.input += "+";
  m.say("qSupported:");
  m.say("c");
  ASSERT_TRUE(stop());
  EXPECT_NE(m.heard().find("$OK#9a$PacketSize"), std::string::npos);
  // Another GDB, which does not know of that.
  frame->pc = ram + 0x100;
  *m.input += "+";
  m.say("qSupported:");
  m.say("D");
  ASSERT_TRUE(stop());
  EXPECT_NE(m.heard().find("+$PacketSize"), std::string::npos);
}

TEST_F(GdbStub, TooLongPacketsAreNotUnderstood) {
  m.say("M80000000,800:" + std::string(4096, 'a'));
  m.say("c");
  ASSERT_TRUE(stop());
  EXPECT_EQ(m.heard(), answer("") + "+");
  EXPECT_EQ((*m.memory)[0], 0);
}

TEST_F(GdbStub, MonitorAndConsole) {
  m.say("qRcmd,68656c6c6f");
  m.say("qRcmd,00");
  m.say("c");
  ASSERT_TRUE(stop());
  EXPECT_EQ(m.heard(), "+" + packet("O68690a") + packet("OK") + answer("E01") + "+");
  stub->console("abc");
  EXPECT_EQ(m.heard(), packet("O616263"));
}

TEST_F(GdbStub, CtrlCAndConnecting) {
  *m.input += "hello";
  EXPECT_FALSE(stub->poll());
  *m.input += "\x03";
  EXPECT_TRUE(stub->poll());
  *m.input += "$?#3";
  EXPECT_FALSE(stub->poll());
  EXPECT_TRUE(stub->feed('f'));
  m.say("c");
  ASSERT_TRUE(stop({stop_kind::interrupt, gdb_signal::interrupt, 0}));
  EXPECT_EQ(m.heard(), answer("T02thread:1;1f:0008008000000000;20:0001008000000000;") + "+");
}

TEST_F(GdbStub, StaleBreakpointIsRunAgain) {
  m.word(ram + 0x500, 0xD503'201F); // what was a breakpoint is a nop again
  frame->pc = ram + 0x500;
  ASSERT_TRUE(stop());
  EXPECT_EQ(frame->pc, ram + 0x500);
  EXPECT_EQ(m.heard(), "");
}

TEST_F(GdbStub, GarbageDoesNoHarm) {
  u64 random = 7;
  auto dice = [&random](u32 n) noexcept {
    random = random * 6364136223846793005u + 1442695040888963407u;
    return static_cast<u32>(random >> 33) % n;
  };
  const std::string letters = "?gGpPmMXzZHTvqQcsDk0123456789abcdef,:;=-}*";
  for (int i = 0; i < 20'000; ++i) {
    std::string s;
    for (u32 n = dice(24); n != 0; --n)
      s += letters.at(dice(static_cast<u32>(letters.size())));
    if (s.empty() ||
        (s.at(0) != 'c' && s.at(0) != 's' && s.at(0) != 'C' && s.at(0) != 'S' && s.at(0) != 'D' && s.at(0) != 'k'))
      m.say(s);
  }
  m.say("D");
  ASSERT_TRUE(stop());
}

namespace {
/** Two CPUs, of which the second is called to stand still by a flag. */
struct RELOCO_SYNC RELOCO_UNSAFE("the stub lets one CPU at a time use it, and the test looks when all are gone")
    pair_machine : machine {
  mutable std::atomic<bool> stop_wanted{false};
  void stop_cpus() const noexcept { stop_wanted.store(true); }
};
} // namespace

TEST(GdbStubCpus, StopTogetherAndStepAlone) {
  pair_machine m;
  m.word(ram, 0xD420'0000);
  m.word(ram + 0x40, 0xD420'0000);
  const gdb_stub<gdb_arm64, pair_machine, 2> stub(m);
  m.say("qfThreadInfo");
  m.say("qsThreadInfo");
  m.say("Hg2");
  m.say("p20");
  m.say("P0=0500000000000000");
  m.say("T2");
  m.say("T3");
  m.say("qThreadExtraInfo,2");
  m.say("vCont;s:2;c"); // CPU 1 steps, while CPU 0 waits; then CPU 1 lets both go
  m.say("c");
  std::atomic<bool> done{false};
  with_threads([&](scoped_threads &threads) {
    threads.spawn([&]() noexcept {
      arm64_frame f;
      f.pc = ram + 0x1000;
      while (!m.stop_wanted.load())
        std::this_thread::yield();
      stub.park(1, f);
      EXPECT_EQ(f.x[0], 5u);
      EXPECT_EQ(f.pstate, gdb_arm64::single_step);
      f.pc += 4;
      EXPECT_FALSE(done.load());
      EXPECT_TRUE(stub.enter(1, f, {stop_kind::step, gdb_signal::trap, 0}));
    });
    arm64_frame f;
    f.pc = ram;
    EXPECT_TRUE(stub.enter(0, f, trap));
    done.store(true);
    EXPECT_EQ(f.pc, ram + 4);
  });
  EXPECT_EQ(m.heard(), answer("m1,2") + answer("l") + answer("OK") + answer("0010008000000000") + answer("OK") +
                           answer("OK") + answer("E01") + answer("4350552031") + "+" +
                           packet("T05thread:2;1f:0000000000000000;20:0410008000000000;") + "+");
}

TEST(GdbStubCpus, OneGoesOnAlone) {
  pair_machine m;
  m.word(ram, 0xD420'0000);
  const gdb_stub<gdb_arm64, pair_machine, 2> stub(m);
  m.say("vCont;c:3");
  m.say("vCont;c:2");
  m.say("c");
  std::atomic<bool> second_left{false};
  with_threads([&](scoped_threads &threads) {
    threads.spawn([&]() noexcept {
      arm64_frame f;
      f.pc = ram + 0x1000;
      while (!m.stop_wanted.load())
        std::this_thread::yield();
      stub.park(1, f);
      second_left.store(true);
      EXPECT_EQ(f.pstate, 0u); // not a step
      EXPECT_TRUE(stub.enter(1, f, {stop_kind::interrupt, gdb_signal::interrupt, 0}));
    });
    arm64_frame f;
    f.pc = ram;
    EXPECT_TRUE(stub.enter(0, f, trap));
    EXPECT_TRUE(second_left.load());
  });
  EXPECT_EQ(m.heard(), answer("E01") + "+" + packet("T02thread:2;1f:0000000000000000;20:0010008000000000;") + "+");
}

TEST(GdbStubCpus, BothMeetABreakpoint) {
  // One is reported after the other, and nobody hangs.
  for (int round = 0; round < 200; ++round) {
    pair_machine m;
    m.word(ram, 0xD420'0000);
    m.word(ram + 0x40, 0xD420'0000);
    const gdb_stub<gdb_arm64, pair_machine, 2> stub(m);
    m.say("c");
    m.say("c");
    with_threads([&](scoped_threads &threads) {
      threads.spawn([&]() noexcept {
        arm64_frame f;
        f.pc = ram + 0x40;
        EXPECT_TRUE(stub.enter(1, f, trap));
        EXPECT_EQ(f.pc, ram + 0x44);
      });
      arm64_frame f;
      f.pc = ram;
      EXPECT_TRUE(stub.enter(0, f, trap));
      EXPECT_EQ(f.pc, ram + 4);
    });
    EXPECT_EQ(*m.at, m.input->size());
  }
}

TEST(GdbArch, X86BreakpointsAreBehind) {
  machine m;
  const test_cell<gdb_stub<gdb_x86_64, machine>> stub(m);
  x86_64_frame f;
  (*m.memory)[0x10] = 0xCC;
  f.rip = ram + 0x11;
  m.say("Z0,80000020,1");
  m.say("p10");
  m.say("c");
  ASSERT_TRUE(stub->enter(0, f, trap));
  EXPECT_EQ(m.heard(), answer("OK") + answer("1100008000000000") + "+");
  EXPECT_EQ((*m.memory)[0x20], 0xCC);
  f.rip = ram + 0x21;
  m.say("s");
  ASSERT_TRUE(stub->enter(0, f, trap));
  EXPECT_EQ(f.rip, ram + 0x20);
  EXPECT_EQ(f.rflags, 0x100u);
}

namespace {
template <typename Word> u64 next_of(const machine &m, const riscv_frame<Word> &f) {
  const step_targets t =
      gdb_riscv<Word>::next(f, [&m](u64 at, reloco::span<u8> out) noexcept { return m.read_memory(at, out); });
  return t.count == 1 ? t.at[0] : 0;
}
} // namespace

TEST(GdbArch, RiscvNextInstruction) {
  machine m;
  riscv_frame<u64> f;
  f.pc = ram + 0x400;
  const auto next = [&m](const riscv_frame<u64> &at, u32 code) {
    m.word(ram + 0x400, code);
    return next_of(m, at) - at.pc;
  };
  // Encodings from the assembler.
  EXPECT_EQ(next(f, 0x0000'0013), 4u);        // nop
  EXPECT_EQ(next(f, 0x0001), 2u);             // c.nop
  EXPECT_EQ(next(f, 0x0640'006F), 100u);      // j +100
  EXPECT_EQ(next(f, 0xF9DF'F06F), u64(-100)); // j -100
  EXPECT_EQ(next(f, 0xA095), 100u);           // c.j +100
  EXPECT_EQ(next(f, 0xBF71), u64(-100));      // c.j -100
  f.x[10] = ram + 0x801;
  f.x[11] = 5;
  EXPECT_EQ(next(f, 0x0085'0067), 0x408u); // jr 8(a0): bit 0 is dropped
  EXPECT_EQ(next(f, 0x8502), 0x400u);      // c.jr a0
  EXPECT_EQ(next(f, 0x9502), 0x400u);      // c.jalr a0
  EXPECT_EQ(next(f, 0x06B5'0263), 4u);     // beq a0, a1, +100
  EXPECT_EQ(next(f, 0x06B5'1263), 100u);   // bne
  EXPECT_EQ(next(f, 0x06A5'C263), 100u);   // blt a1, a0
  EXPECT_EQ(next(f, 0x06B5'7263), 100u);   // bgeu a0, a1
  EXPECT_EQ(next(f, 0xD175), 2u);          // c.beqz a0, -28
  EXPECT_EQ(next(f, 0xF175), u64(-28));    // c.bnez a0, -28
  f.x[11] = ~u64{0};
  EXPECT_EQ(next(f, 0x06A5'C263), 100u);          // signed
  EXPECT_EQ(next(f, 0x06A5'E263), 4u);            // bltu a1, a0
  EXPECT_EQ(next(f, 0x1020'0073), u64(0) - f.pc); // sret: not known
  // A load-reserved to its store-conditional is one step, with a way out in the middle.
  m.word(ram + 0x400, 0x1005'272F); // lr.w a4, (a0)
  m.word(ram + 0x404, 0x00F7'1A63); // bne a4, a5, +20
  m.word(ram + 0x408, 0x18D5'27AF); // sc.w a5, a3, (a0)
  const step_targets t =
      gdb_riscv<u64>::next(f, [&m](u64 at, reloco::span<u8> out) noexcept { return m.read_memory(at, out); });
  ASSERT_EQ(t.count, 2u);
  EXPECT_EQ(t.at[0], ram + 0x418);
  EXPECT_EQ(t.at[1], ram + 0x40C);
}

TEST(GdbArch, RiscvStepsWithABreakpoint) {
  machine m;
  const test_cell<gdb_stub<gdb_riscv<u32>, machine>> stub(m);
  riscv_frame<u32> f;
  f.pc = ram + 0x400;
  m.word(ram + 0x400, 0x0000'9002); // c.ebreak, compiled in; behind it c.nop twice
  m.word(ram + 0x402, 0x0001'0001);
  m.say("vCont;s:1");
  ASSERT_TRUE(stub->enter(0, f, trap));
  EXPECT_EQ(f.pc, ram + 0x402);
  EXPECT_EQ(m.word(ram + 0x402), 0x9002'0001u);
  (void)m.heard();
  f.pc = ram + 0x404;
  m.say("c");
  ASSERT_TRUE(stub->enter(0, f, trap));
  EXPECT_EQ(m.heard(), packet("T05thread:1;02:00000000;20:04040080;") + "+");
  EXPECT_EQ(m.word(ram + 0x402), 0x0001'0001u);
  EXPECT_EQ(f.pc, ram + 0x404);
}

TEST(GdbArch, DebugRegisterValues) {
  EXPECT_TRUE(arm64::debug_point_fits({point_kind::write, 4, 0x1004}));
  EXPECT_FALSE(arm64::debug_point_fits({point_kind::write, 4, 0x1005}));
  EXPECT_FALSE(arm64::debug_point_fits({point_kind::write, 8, 0x1004}));
  EXPECT_EQ(arm64::debug_detail::watch_control({point_kind::write, 4, 0x1004}), (0xF0u << 5) | (2u << 3) | 7);
  EXPECT_TRUE(x86::debug_point_fits({point_kind::write, 4, 0x1004}));
  EXPECT_FALSE(x86::debug_point_fits({point_kind::write, 4, 0x1002}));
  EXPECT_FALSE(x86::debug_point_fits({point_kind::read, 4, 0x1000}));
  const u32 dr7 =
      x86::debug_control({point_kind::write, 4, 0x1000}, 1) | x86::debug_control({point_kind::execute, 1, 0x2000}, 0);
  EXPECT_EQ(dr7, 0x00D0'000Au);
  EXPECT_EQ(x86::debug_reason(2, dr7, {0x2000, 0x1000, 0, 0}).kind, stop_kind::watchpoint);
  EXPECT_EQ(x86::debug_reason(2, dr7, {0x2000, 0x1000, 0, 0}).address, 0x1000u);
  EXPECT_EQ(x86::debug_reason(1, dr7, {0x2000, 0x1000, 0, 0}).kind, stop_kind::hardware_breakpoint);
  EXPECT_EQ(x86::debug_reason(0x4000, dr7, {0x2000, 0x1000, 0, 0}).kind, stop_kind::step);
  EXPECT_EQ(gdb_arm64::decode(u64{0x3C} << 26, 0)->kind, stop_kind::breakpoint);
  EXPECT_EQ(gdb_arm64::decode(u64{0x25} << 26, 9)->address, 9u);
  EXPECT_FALSE(gdb_arm64::decode(u64{0x15} << 26, 0).has_value());
}
