// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include <gtest/gtest.h>

#include "bootldr_test_reactor.hpp"
#include "test_cell.hpp"
#include <structo/bootldr/shell.hpp>
#include <structo/bootldr/shell_commands.hpp>
#include <structo/bootldr/text_editor.hpp>

#include <reloco/array.hpp>
#include <reloco/inline_string.hpp>

#include <reloco/lifetime.hpp>

#include <atomic>

// Test fixtures index raw buffers freely; bounds are checked by the assertions.

using namespace structo;
using namespace structo::bootldr;

namespace {

struct fake_uart {
  reloco::array<std::uint8_t, 1024> rxbuf{};
  std::size_t rx_head = 0, rx_tail = 0;
  reloco::inline_string<2048> tx;

  bool rx_empty() const { return rx_head == rx_tail; }
  void type(reloco::string_view s) {
    for (std::size_t i = 0; i < s.size(); ++i)
      rxbuf[rx_tail++] = static_cast<std::uint8_t>(s[i]);
  }
};

} // namespace

template <> struct structo::hw::uart_traits<fake_uart> {
  static reloco::result<void> configure(fake_uart &, const hw::uart_config &) noexcept { return {}; }
  static reloco::result<bool> tx_ready(fake_uart &) noexcept { return true; }
  static reloco::result<bool> rx_ready(fake_uart &b) noexcept { return !b.rx_empty(); }
  static reloco::result<void> try_put_byte(fake_uart &b, std::uint8_t v) noexcept {
    (void)b.tx.try_push_back(static_cast<char>(v));
    return {};
  }
  static reloco::result<std::uint8_t> try_get_byte(fake_uart &b) noexcept {
    if (b.rx_empty())
      return reloco::unexpected(reloco::error::try_again);
    return b.rxbuf[b.rx_head++];
  }
};

namespace {

// "sum a b": parses two numbers and prints the total.
reloco::local_task<void> cmd_sum(command_call &call) noexcept {
  if (call.argc() != 3)
    co_await reloco::unexpected(reloco::error::invalid_argument);
  auto a = parse_number(call.arg(1));
  auto b = parse_number(call.arg(2));
  if (!a || !b)
    co_await reloco::unexpected(reloco::error::invalid_argument);
  (void)call.print("{}\n", *a + *b);
}

// "slow": suspends on the reactor before printing, showing commands are coroutines.
reloco::local_task<void> cmd_slow(command_call &call) noexcept {
  for (int i = 0; i < 3; ++i)
    co_await reloco::io::schedule(call.sh().io());
  (void)call.write("done\n");
}

reloco::local_task<void> cmd_ctx(command_call &call) noexcept {
  RELOCO_UNSAFE("the context is the int the command was added with") {
    ++*static_cast<int *>(call.ctx());
    co_return;
  }
}

class Shell : public ::testing::Test {
protected:
  const test_cell<fake_uart> dev{};
  const test_cell<bootldr_test::loop> io{};
  const test_cell<shell> sh{io->r, hw::uart_ref(*dev)};
  const test_cell<shell_command> sum{"sum", "sum <a> <b>: add two numbers", cmd_sum};
  const test_cell<shell_command> slow{"slow", "wait a few rounds", cmd_slow};

  void SetUp() override {
    ASSERT_TRUE(sh->add(*sum).has_value());
    ASSERT_TRUE(sh->add(*slow).has_value());
    ASSERT_TRUE(sh->start().has_value());
  }

  void run(unsigned rounds = 80) const {
    for (unsigned i = 0; i < rounds; ++i)
      (void)io->r.poll();
  }
  bool out_has(reloco::string_view s) const { return dev->tx.contains(s); }
};

} // namespace

TEST_F(Shell, PrintsPromptAndRunsCommand) {
  run(2);
  EXPECT_TRUE(out_has("> "));
  dev->type("sum 0x10 5\r");
  run();
  EXPECT_TRUE(out_has("sum 0x10 5\r\n")); // echo
  EXPECT_TRUE(out_has("21\r\n"));
}

TEST_F(Shell, EmptyLinesAndStatementsAreIgnored) {
  dev->type("\r   \r;;\rsum 1 2;\r");
  run();
  EXPECT_TRUE(out_has("3\r\n"));
}

TEST_F(Shell, HelpListsRegisteredCommands) {
  dev->type("help\r");
  run();
  EXPECT_TRUE(out_has("help  help [command]: list the commands or show one"));
  EXPECT_TRUE(out_has("sum  sum <a> <b>: add two numbers"));
  EXPECT_TRUE(out_has("slow  wait a few rounds"));
}

TEST_F(Shell, ReportsUnknownCommandSyntaxErrorAndCommandFailure) {
  dev->type("bogus 1\r");
  run();
  EXPECT_TRUE(out_has("unknown command: bogus\r\n"));
  dev->type("sum \"x\r");
  run();
  EXPECT_TRUE(out_has("syntax error\r\n"));
  dev->type("sum 1\r");
  run();
  EXPECT_TRUE(out_has("error: "));
}

TEST_F(Shell, EditingKeys) {
  dev->type("sumx");
  dev->rxbuf[dev->rx_tail++] = 0x7f; // DEL
  dev->type(" 1 2\r");
  run();
  EXPECT_TRUE(out_has("\b \b"));
  EXPECT_TRUE(out_has("3\r\n"));

  dev->type("garbage");
  dev->rxbuf[dev->rx_tail++] = 0x15; // Ctrl-U
  dev->type("sum 2 2\r");
  run();
  EXPECT_TRUE(out_has("4\r\n"));

  dev->type("sum 9 9");
  dev->rxbuf[dev->rx_tail++] = 0x03; // Ctrl-C drops the line
  dev->type("sum 1 1\r");
  run();
  EXPECT_TRUE(out_has("^C\r\n"));
  EXPECT_TRUE(out_has("2\r\n"));
  EXPECT_FALSE(out_has("18\r\n"));
}

TEST_F(Shell, CrLfIsOneLineEnd) {
  dev->type("sum 1 1\r\nsum 2 2\n");
  run();
  EXPECT_TRUE(out_has("2\r\n"));
  EXPECT_TRUE(out_has("4\r\n"));
  EXPECT_FALSE(out_has("error"));
}

TEST_F(Shell, CommandsAreCoroutinesAndOtherTasksKeepRunning) {
  int ticks = 0;
  struct ticker {
    static reloco::local_task<void> run(const reactor &s, int &n) {
      for (;;) {
        ++n;
        co_await reloco::io::schedule(s);
      }
    }
  };
  task_handle<> tick(io->r); // ends the ticker with the test
  ASSERT_TRUE(tick.spawn(ticker::run(io->r, ticks)).has_value());
  dev->type("slow\r");
  run();
  EXPECT_TRUE(out_has("done\r\n"));
  EXPECT_GT(ticks, 10);
}

TEST_F(Shell, LineLengthIsBounded) {
  for (std::size_t i = 0; i < shell::line_capacity + 10; ++i)
    dev->type("a");
  dev->type("\r");
  run(shell::line_capacity * 2 + 100);
  EXPECT_TRUE(out_has("\a")); // bell once the line buffer is full
  EXPECT_TRUE(out_has("unknown command: "));
}

TEST_F(Shell, RegistrationRules) {
  int hits = 0;
  shell_command dup{"sum", "dup", cmd_ctx, &hits};
  EXPECT_EQ(sh->add(dup).error(), reloco::error::already_exists);
  EXPECT_EQ(sh->add(*sum).error(), reloco::error::invalid_state);
  shell_command empty{"", "x", cmd_ctx};
  EXPECT_EQ(sh->add(empty).error(), reloco::error::invalid_argument);
  shell_command blank{"two words", "x", cmd_ctx};
  EXPECT_EQ(sh->add(blank).error(), reloco::error::invalid_argument);

  shell_command c{"hit", "count calls", cmd_ctx, &hits};
  ASSERT_TRUE(sh->add(c).has_value());
  dev->type("hit\rhit\r");
  run();
  EXPECT_EQ(hits, 2);

  sh->remove(c); // unregistered: unknown again
  dev->type("hit\r");
  run();
  EXPECT_EQ(hits, 2);
  EXPECT_TRUE(out_has("unknown command: hit"));
}

TEST_F(Shell, CommandUnregistersWhenDestroyed) {
  {
    shell_command tmp{"tmp", "temporary", cmd_ctx};
    ASSERT_TRUE(sh->add(tmp).has_value());
    EXPECT_TRUE(sh->find("tmp").has_value());
  }
  EXPECT_FALSE(sh->find("tmp").has_value());
}

TEST_F(Shell, VariablesAreExpandedIntoArguments) {
  ASSERT_TRUE(sh->context().set("a", "16").has_value());
  dev->type("sum $a ${a}\r");
  run();
  EXPECT_TRUE(out_has("32\r\n"));

  dev->type("set big \"x y\"\r");
  dev->type("echo2 $big\r"); // unknown command is reported with the expanded name only for argv[0]
  run();
  const auto big = sh->context().get("big");
  ASSERT_TRUE(big.has_value());
  EXPECT_EQ(*big, "x y");

  dev->type("set big\r");
  run();
  EXPECT_TRUE(out_has("x y\r\n"));
  dev->type("set\r");
  run();
  EXPECT_TRUE(out_has("a=16\r\n"));

  // Single quotes and backslashes suppress expansion; unknown variables are empty.
  dev->type("bogus '$a' \\$a $nope\r");
  run();
  EXPECT_TRUE(out_has("unknown command: bogus\r\n"));
  dev->type("$a\r");
  run();
  EXPECT_TRUE(out_has("unknown command: 16\r\n"));

  dev->type("unset a\r");
  run();
  EXPECT_FALSE(sh->context().get("a").has_value());
  EXPECT_EQ(sh->context().unset("a").error(), reloco::error::not_found);
  EXPECT_EQ(sh->context().set("1bad", "x").error(), reloco::error::invalid_argument);
}

TEST_F(Shell, ExpressionsAreEvaluatedInArguments) {
  ASSERT_TRUE(sh->context().set("base", "0x10").has_value());
  dev->type("sum $((base * 2 + 1)) $(( (1 << 4) | 3 ))\r"); // 33 + 19
  run();
  EXPECT_TRUE(out_has("52\r\n"));
  dev->type("sum $((7 / 0)) 1\r");
  run();
  EXPECT_TRUE(out_has("error: "));
  dev->type("sum '$((1+1))' 1\r"); // single quotes: literal
  run();
  EXPECT_TRUE(out_has("error: "));
}

TEST_F(Shell, FunctionsRunWithPositionalParameters) {
  dev->type("function addv 'sum $1 $2'\r");
  dev->type("function cnt 'sum $# 0; sum $0 0'\r"); // $0 is not a number: second statement fails
  dev->type("addv 3 4\r");
  run();
  EXPECT_TRUE(out_has("7\r\n"));
  dev->type("cnt a b c\r");
  run();
  EXPECT_TRUE(out_has("3\r\n"));
  EXPECT_TRUE(out_has("error: "));
  dev->type("function sum 'x'\r"); // would hide a command
  run();
  EXPECT_FALSE(sh->context().function_body("sum").has_value());
  dev->type("unfunction addv\r");
  run();
  EXPECT_FALSE(sh->context().function_body("addv").has_value());
}

TEST_F(Shell, FunctionsHaveTheirOwnDynamicScope) {
  ASSERT_TRUE(sh->context().set("x", "1").has_value());
  dev->type("function g 'sum $x 0'\r");
  dev->type("function f 'set x 2; set y 5; sum $x $x; g; set -g z 7'\r");
  dev->type("f\r");
  run(200);
  EXPECT_TRUE(out_has("4\r\n")); // f sees its own x
  EXPECT_TRUE(out_has("2\r\n")); // g, called by f, sees f's x (dynamic scope)
  const auto x = sh->context().get("x");
  ASSERT_TRUE(x.has_value());
  EXPECT_EQ(*x, "1");                              // the caller's x is untouched
  EXPECT_FALSE(sh->context().get("y").has_value()); // locals vanish on return
  EXPECT_TRUE(sh->context().get("z").has_value());  // set -g is global
  dev->type("g\r");
  run();
  EXPECT_TRUE(out_has("1\r\n"));
}

TEST_F(Shell, FunctionRecursionIsBounded) {
  dev->type("function again again\r");
  dev->type("again\r");
  run(500);
  EXPECT_TRUE(out_has("error: "));
  dev->type("sum 1 1\r"); // the shell is still alive and the scope chain unwound
  run();
  EXPECT_TRUE(out_has("2\r\n"));
  EXPECT_EQ(sh->context().positional_count(), 0u);
}

TEST_F(Shell, NativeAndBuiltinFunctionsInExpressions) {
  ASSERT_TRUE(sh->context()
                  .add_function(
                      "twice",
                      +[](void *, reloco::span<const std::uint64_t> a) noexcept -> reloco::result<std::uint64_t> {
                        return a.size() == 1 ? reloco::result<std::uint64_t>(a[0] * 2)
                                             : reloco::unexpected(reloco::error::invalid_argument);
                      })
                  .has_value());
  dev->type("sum $((twice(4) + min(3, 9))) 0\r");
  run();
  EXPECT_TRUE(out_has("11\r\n"));
  dev->type("sum $((align_up(0x1001, 0x1000))) 0\r");
  run();
  EXPECT_TRUE(out_has("8192\r\n"));
  dev->type("sum $((nope(1))) 0\r");
  run();
  EXPECT_TRUE(out_has("error: "));
}

TEST(Expression, Evaluates) {
  auto none = [](reloco::string_view) noexcept -> reloco::result<reloco::string_view> {
    return reloco::unexpected(reloco::error::not_found);
  };
  auto eval = [&](reloco::string_view e) { return evaluate_expression(e, none); };
  auto val = [&](reloco::string_view e) { // value, or ~0 for an error
    const auto r = evaluate_expression(e, none);
    return r ? *r : ~std::uint64_t{0};
  };
  EXPECT_EQ(val("1 + 2 * 3"), 7u);
  EXPECT_EQ(val("(1 + 2) * 3"), 9u);
  EXPECT_EQ(val("-1 + 2"), 1u);
  EXPECT_EQ(val("~0 & 0xff"), 0xffu);
  EXPECT_EQ(val("10 % 4 ^ 1"), 3u);
  EXPECT_EQ(val("1 << 70"), 0u);
  EXPECT_EQ(val("unset + 5"), 5u);
  EXPECT_EQ(eval("1 +").error(), reloco::error::invalid_argument);
  EXPECT_EQ(eval("(1").error(), reloco::error::invalid_argument);
  EXPECT_EQ(eval("1 2").error(), reloco::error::invalid_argument);
  EXPECT_EQ(eval("1 % 0").error(), reloco::error::invalid_argument);
}

TEST_F(Shell, ExecuteRunsALineWithoutTheConsole) {
  sh->stop(); // no interactive loop
  const reloco::string_view line = "sum 40 2";
  auto t = shell::execute(*sh, line);
  ASSERT_TRUE(reloco::io::spawn(io->r, std::move(t)).has_value());
  run(5);
  EXPECT_TRUE(out_has("42\r\n"));
}

namespace {

std::atomic<int> g_resets{0};
std::atomic<std::uint64_t> g_go{0};

class ShellCmds : public ::testing::Test {
protected:
  generic_commands_hooks hooks = make_hooks();
  const test_cell<generic_commands> cmds{hooks}; // before the shell it is lent to
  const test_cell<fake_uart> dev{};
  const test_cell<bootldr_test::loop> io{};
  const test_cell<shell> sh{io->r, hw::uart_ref(*dev)};
  alignas(8) const test_cell<reloco::array<std::uint8_t, 128>> mem{};
  alignas(8) const test_cell<reloco::array<std::uint8_t, 128>> mem2{};

  static void count_reset() noexcept { ++g_resets; }
  static void record_go(std::uint64_t a) noexcept { g_go = a; }
  static generic_commands_hooks make_hooks() {
    generic_commands_hooks h;
    h.reset = reloco::function_ref<void()>(reloco::nontype<&count_reset>);
    h.go = reloco::function_ref<void(std::uint64_t)>(reloco::nontype<&record_go>);
    return h;
  }

  void SetUp() override {
    g_resets = 0;
    g_go = 0;
    ASSERT_TRUE(cmds->add_all(*sh).has_value());
    ASSERT_TRUE(sh->start().has_value());
  }

  static std::uint64_t addr(const void *p) { return reinterpret_cast<std::uintptr_t>(p); }

  // Types "<fmt>\r" with the arguments substituted and runs the reactor.
  template <typename... A> void cmd(microfmt::string_view fmt, const A &...a) const {
    const auto line = microfmt::format<128>(fmt, a...);
    dev->type(line.view());
    dev->type("\r");
    for (int i = 0; i < 600; ++i) {
      io->advance_ms(1);
      (void)io->r.poll();
    }
  }
  bool out_has(reloco::string_view s) const { return dev->tx.contains(s); }
};

} // namespace

TEST_F(ShellCmds, EchoUptimeSleep) {
  cmd("echo hello \"big world\"");
  EXPECT_TRUE(out_has("hello big world\r\n"));
  io->advance_ms(5000);
  cmd("uptime");
  EXPECT_TRUE(out_has(" ms\r\n"));
  cmd("sleep 20");
  EXPECT_FALSE(out_has("error"));
}

TEST_F(ShellCmds, Crc32OfMemory) {
  RELOCO_UNSAFE("the addresses are of the test's own buffers") {
    std::memcpy(mem->data(), "123456789", 9);
    cmd("crc32 {} 9 sum", addr(mem->data()));
    EXPECT_TRUE(out_has("0xcbf43926\r\n"));
    EXPECT_EQ(sh->context().get("sum").value(), "0xcbf43926");
  }
}

TEST_F(ShellCmds, FindListsMatches) {
  (*mem)[3] = 0x7e;
  (*mem)[40] = 0x7e;
  cmd("find {} 64 0x7e", addr(mem->data()));
  const auto line_a = microfmt::format<32>("{:#x}\r\n", addr(mem->data()) + 3);
  EXPECT_TRUE(out_has(line_a.view()));
  const auto line_b = microfmt::format<32>("{:#x}\r\n", addr(mem->data()) + 40);
  EXPECT_TRUE(out_has(line_b.view()));
  const auto line_c = microfmt::format<32>("{:#x}\r\n", addr(mem->data()) + 4);
  EXPECT_FALSE(out_has(line_c.view()));
}

TEST_F(ShellCmds, MtestPassesOnGoodMemory) {
  cmd("mtest {} 128", addr(mem->data()));
  EXPECT_TRUE(out_has("ok\r\n"));
  EXPECT_FALSE(out_has("error"));
}

TEST_F(ShellCmds, EnvListsVariables) {
  cmd("set colour blue");
  cmd("env");
  EXPECT_TRUE(out_has("colour=blue\r\n"));
  cmd("env colour");
  EXPECT_TRUE(out_has("blue\r\n"));
}

TEST_F(ShellCmds, IfPicksABranch) {
  cmd("if 3 < 4 'echo yes' 'echo no'");
  EXPECT_TRUE(out_has("yes\r\n"));
  EXPECT_FALSE(out_has("no\r\n"));
  cmd("if abc == abd 'echo same' 'echo differ'");
  EXPECT_TRUE(out_has("differ\r\n"));
  cmd("if 1 == 2 'set z 1'");
  EXPECT_FALSE(sh->context().get("z").has_value());
  cmd("if abc < abd 'echo x'");
  EXPECT_TRUE(out_has("error"));
}

TEST_F(ShellCmds, RepeatRunsWithCounter) {
  cmd("repeat 3 'echo n$i'");
  EXPECT_TRUE(out_has("n0\r\n"));
  EXPECT_TRUE(out_has("n1\r\n"));
  EXPECT_TRUE(out_has("n2\r\n"));
  EXPECT_FALSE(out_has("n3"));
}

TEST_F(ShellCmds, SourceRunsAScriptFromMemory) {
  const reloco::string_view script = "set a 5\r\necho first; echo $a\n\n# comment\nfunction two 'echo $1 $1'\ntwo x";
  for (std::size_t i = 0; i < script.size(); ++i)
    (*mem)[i] = static_cast<std::uint8_t>(script[i]);
  (*mem)[script.size()] = 0; // NUL-terminated: no length needed
  cmd("source {}", addr(mem->data()));
  EXPECT_TRUE(out_has("first\r\n"));
  EXPECT_TRUE(out_has("5\r\n"));
  EXPECT_TRUE(out_has("x x\r\n"));

  const reloco::string_view bad = "echo ok\nnope\necho never";
  for (std::size_t i = 0; i < bad.size(); ++i)
    (*mem2)[i] = static_cast<std::uint8_t>(bad[i]);
  cmd("source {} {}", addr(mem2->data()), bad.size()); // stops at the unknown command
  EXPECT_TRUE(out_has("ok\r\n"));
  EXPECT_TRUE(out_has("unknown command: nope\r\n"));
  EXPECT_FALSE(out_has("never"));
}

TEST_F(ShellCmds, ExecuteScriptWithoutTheConsole) {
  sh->stop();
  const reloco::string_view script = "set k 3\necho $((k * 2)); echo done";
  ASSERT_TRUE(reloco::io::spawn(io->r, shell::execute_script(*sh, script)).has_value());
  for (int i = 0; i < 50; ++i)
    (void)io->r.poll();
  EXPECT_TRUE(out_has("6\r\n"));
  EXPECT_TRUE(out_has("done\r\n"));
}

TEST_F(ShellCmds, ExpressionFunctions) {
  (*mem)[0] = 0x01;
  (*mem)[1] = 0x02;
  cmd("echo $((peek8({})))", addr(mem->data()));
  EXPECT_TRUE(out_has("1\r\n"));
  cmd("echo $((peek16({}) == 0))", addr(mem->data())); // '==' is not supported: syntax error
  EXPECT_TRUE(out_has("error: "));
  cmd("echo $((peek16({}) & 0xff00))", addr(mem->data()));
  EXPECT_TRUE(out_has("512\r\n")); // little-endian host: 0x0201 & 0xff00
  cmd("echo $((bit(3) | mask(2)))");
  EXPECT_TRUE(out_has("11\r\n"));
  cmd("echo $((bit(64)))");
  EXPECT_TRUE(out_has("0\r\n"));
  EXPECT_TRUE(sh->context().evaluate("peek8(1, 2)").error() == reloco::error::invalid_argument);
}

TEST_F(ShellCmds, MemoryWriteDumpFillCopy) {
  RELOCO_UNSAFE("the addresses are of the test's own buffers") {
    cmd("mw {} 0x04030201", addr(mem->data()));
    EXPECT_EQ((*mem)[0], 1);
    EXPECT_EQ((*mem)[3], 4);
    cmd("mw {} 0xaa 1", addr(mem->data() + 8));
    EXPECT_EQ((*mem)[8], 0xaa);
    cmd("mw {} 0x1122334455667788 8", addr(mem->data() + 16));
    EXPECT_EQ((*mem)[16], 0x88);
    EXPECT_EQ((*mem)[23], 0x11);

    cmd("fill {} 8 0x5a", addr(mem->data() + 32));
    for (std::size_t i = 32; i < 40; ++i)
      EXPECT_EQ((*mem)[i], 0x5a);
    EXPECT_EQ((*mem)[40], 0);

    cmd("md {} 16", addr(mem->data()));
    EXPECT_TRUE(out_has("01 02 03 04"));

    cmd("cp {} {} 24", addr(mem2->data()), addr(mem->data()));
    for (std::size_t i = 0; i < 24; ++i)
      EXPECT_EQ((*mem2)[i], (*mem)[i]);
    // Overlapping copy towards higher addresses must behave like memmove.
    cmd("cp {} {} 8", addr(mem->data() + 2), addr(mem->data()));
    EXPECT_EQ((*mem)[2], 1);
    EXPECT_EQ((*mem)[5], 4);
  }
}

TEST_F(ShellCmds, CompareReportsDifference) {
  cmd("cmp {} {} 32", addr(mem->data()), addr(mem2->data()));
  EXPECT_TRUE(out_has("equal (32 bytes)"));
  (*mem2)[9] = 0x77;
  cmd("cmp {} {} 32", addr(mem->data()), addr(mem2->data()));
  EXPECT_TRUE(out_has("differ at offset 0x9"));
  EXPECT_TRUE(out_has("error: invalid_state"));
}

TEST_F(ShellCmds, UsageErrorsAndErrorNames) {
  cmd("md");
  EXPECT_TRUE(out_has("usage: md <addr>"));
  EXPECT_TRUE(out_has("error: invalid_argument"));
  cmd("mw {} 1 3", addr(mem->data()));
  EXPECT_TRUE(out_has("usage: mw"));
  cmd("fill {} 4 300", addr(mem->data()));
  EXPECT_TRUE(out_has("usage: fill"));
}

TEST_F(ShellCmds, HooksAndHelp) {
  cmd("go 0x80000");
  EXPECT_EQ(g_go, 0x80000u);
  cmd("reset");
  EXPECT_EQ(g_resets, 1);
  cmd("help md");
  EXPECT_TRUE(out_has("md <addr> [len=64]: hex dump memory"));
  cmd("help nothere");
  EXPECT_TRUE(out_has("error: not_found"));
}

TEST(ShellCmdsRegistration, HookCommandsAreOptional) {
  const test_cell<generic_commands> cmds{};
  fake_uart dev;
  bootldr_test::loop io;
  const test_cell<shell> sh{io.r, hw::uart_ref(dev)};
  ASSERT_TRUE(cmds->add_all(*sh).has_value());
  EXPECT_TRUE(sh->find("md").has_value());
  EXPECT_FALSE(sh->find("go").has_value());
  EXPECT_FALSE(sh->find("reset").has_value());
  EXPECT_EQ(cmds->add_all(*sh).error(), reloco::error::invalid_state);
}

namespace {

struct edit_result {
  bool done = false;
  bool saved = false;
  reloco::error err{};
};

reloco::local_task<void> run_editor(const reactor &s, fake_uart &dev, reloco::string &buf, edit_result &out) {
  auto r = co_await edit_text(s, hw::uart_ref(dev), buf);
  out.done = true;
  if (r)
    out.saved = *r;
  else
    out.err = r.error();
}

} // namespace

TEST(EditText, SaveKeepsEditsAndCancelRestores) {
  fake_uart dev;
  bootldr_test::loop io;
  reloco::string buf(reloco::default_allocator());
  ASSERT_TRUE(buf.try_assign("boot\n").has_value());
  edit_result res;
  ASSERT_TRUE(reloco::io::spawn(io.r, run_editor(io.r, dev, buf, res)).has_value());
  for (int i = 0; i < 3; ++i)
    (void)io.r.poll();
  dev.type("\x1b[Bgo\x13"); // down, type "go", Ctrl-S
  for (int i = 0; i < 20; ++i)
    (void)io.r.poll();
  ASSERT_TRUE(res.done);
  EXPECT_TRUE(res.saved);
  EXPECT_EQ(buf.view(), "boot\ngo");
  EXPECT_TRUE(dev.tx.contains("Ln 1"));

  // Cancel: the first Ctrl-X asks for confirmation, the second discards.
  fake_uart dev2;
  edit_result res2;
  ASSERT_TRUE(reloco::io::spawn(io.r, run_editor(io.r, dev2, buf, res2)).has_value());
  for (int i = 0; i < 3; ++i)
    (void)io.r.poll();
  dev2.type("zzz\x18");
  for (int i = 0; i < 20; ++i)
    (void)io.r.poll();
  EXPECT_FALSE(res2.done);
  EXPECT_TRUE(dev2.tx.contains("unsaved changes"));
  dev2.type("\x18");
  for (int i = 0; i < 20; ++i)
    (void)io.r.poll();
  ASSERT_TRUE(res2.done);
  EXPECT_FALSE(res2.saved);
  EXPECT_EQ(buf.view(), "boot\ngo");
}
