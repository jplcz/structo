// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#include "test_cell.hpp"

#include <gtest/gtest.h>
#include <structo/sim/bus.hpp>
#include <structo/sim/lua/lua_block.hpp>

using namespace structo::sim;
namespace lua = structo::sim::lua;
using lua::lua_block;

namespace {

constexpr const char *kScript = R"lua(
return {
  regs = {
    { name = "STATUS", offset = 0x00, reset = 0x1, ro = 0xffffffff,
      on_read = function(self, v) return v | 0x100 end },
    { name = "CTRL", offset = 0x04, lock = 0xff00 },
    { name = "IRQ", offset = 0x08, w1c = 0xffffffff,
      on_write = function(self, old, new, raw)
        if new == 0 then self:irq(false) end
        return new
      end },
    { name = "GO", offset = 0x0c,
      on_write = function(self, old, new, raw)
        self.id = self:after(100, function(s, now) s:set_bits("IRQ", 1); s:irq(true) end)
        return old
      end },
  },
  on_reset = function(self) self:set("CTRL", 0xabcd) end,
}
)lua";

class LuaBlockTest : public ::testing::Test {
protected:
  lua_block<8, 4> blk_;
  bus<4> fabric_;

  void SetUp() override {
    ASSERT_TRUE(blk_.try_load(kScript, "=test.lua").has_value());
    const device dev = blk_.make_device(0x1000, "scripted");
    ASSERT_TRUE(fabric_.try_map(0x1000, dev.size(), dev).has_value());
  }
  std::uint64_t rd(std::uint64_t off) {
    const auto r = fabric_.read(0x1000 + off, 4);
    EXPECT_EQ(r.status, bus_status::ok);
    return r.value;
  }
};

} // namespace

TEST_F(LuaBlockTest, LoadsRegisterTable) {
  EXPECT_TRUE(blk_.loaded());
  EXPECT_EQ(blk_.register_count(), 4u);
  EXPECT_EQ(blk_.error_count(), 0u);
}

TEST_F(LuaBlockTest, ReadHookTransformsValue) {
  EXPECT_EQ(rd(0x00), 0x101u);
  EXPECT_EQ(blk_.bank().value(0), 0x1u); // stored value is untouched
}

TEST_F(LuaBlockTest, MasksStillApplyAndOnResetRuns) {
  EXPECT_EQ(rd(0x04), 0xabcdu); // on_reset ran at load
  EXPECT_EQ(fabric_.write(0x1004, 4, 0x1234'5678), bus_status::ok);
  EXPECT_EQ(rd(0x04), 0x1234'5678u);
  blk_.bank().lock();
  EXPECT_EQ(fabric_.write(0x1004, 4, 0xffff'ffff), bus_status::ok);
  EXPECT_EQ(rd(0x04), 0xffff'56ffu); // bits 15:8 frozen at 0x56, the rest took the write
}

TEST_F(LuaBlockTest, DoorbellSchedulesTimerThatRaisesIrq) {
  EXPECT_EQ(fabric_.write(0x100c, 4, 1), bus_status::ok);
  EXPECT_FALSE(blk_.irq().level());
  EXPECT_EQ(blk_.advance(99), 0u);
  EXPECT_EQ(blk_.advance(1), 1u);
  EXPECT_TRUE(blk_.irq().level());
  EXPECT_EQ(rd(0x08), 1u);
  EXPECT_EQ(fabric_.write(0x1008, 4, 0xffff'ffff), bus_status::ok); // w1c: clears; new == 0 -> line drops
  EXPECT_EQ(rd(0x08), 0u);
  EXPECT_FALSE(blk_.irq().level());
}

TEST_F(LuaBlockTest, ResetCancelsTimersAndDropsLine) {
  EXPECT_EQ(fabric_.write(0x100c, 4, 1), bus_status::ok);
  blk_.reset();
  EXPECT_EQ(blk_.advance(1000), 0u);
  EXPECT_FALSE(blk_.irq().level());
  EXPECT_EQ(rd(0x04), 0xabcdu);
}

TEST(LuaBlockErrors, SyntaxErrorIsReported) {
  lua_block<4, 2> b;
  const auto r = b.try_load("return {", "=bad.lua");
  EXPECT_FALSE(r.has_value());
  EXPECT_EQ(b.error_count(), 1u);
  EXPECT_FALSE(b.last_error().empty());
  EXPECT_FALSE(b.loaded());
}

TEST(LuaBlockErrors, RejectsMalformedDefinitions) {
  {
    lua_block<4, 2> b;
    EXPECT_FALSE(b.try_load("return 5").has_value());
  }
  {
    lua_block<4, 2> b;
    EXPECT_FALSE(b.try_load("return { regs = { { offset = 2 } } }").has_value()); // misaligned
  }
  {
    lua_block<4, 2> b;
    EXPECT_FALSE(b.try_load("return { regs = { { offset = 0 }, { offset = 0 } } }").has_value()); // duplicate
  }
  {
    lua_block<1, 2> b;
    const auto r = b.try_load("return { regs = { { offset = 0 }, { offset = 4 } } }");
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error(), reloco::error::capacity_exceeded);
  }
}

TEST(LuaBlockErrors, FailingHookIsContained) {
  lua_block<2, 2> b;
  ASSERT_TRUE(b.try_load("return { regs = { { offset = 0, on_read = function() error('boom') end } } }").has_value());
  const device dev = b.make_device(0x10);
  bus<2> fabric;
  ASSERT_TRUE(fabric.try_map(0, dev.size(), dev).has_value());
  b.bank().set_value(0, 7);
  const auto r = fabric.read(0, 4);
  EXPECT_EQ(r.status, bus_status::ok);
  EXPECT_EQ(r.value, 7u); // unmodified value
  EXPECT_EQ(b.error_count(), 1u);
}

TEST(LuaBlockErrors, ScriptCannotReachOs) {
  lua_block<2, 2> b;
  EXPECT_TRUE(b.try_load("return { regs = { { offset = 0 } }, io = (io == nil) and (os == nil) }").has_value());
  lua_block<2, 2> c;
  EXPECT_FALSE(c.try_load("os.exit(1)").has_value());
}

TEST(LuaBlockTimers, PeriodicAndCancel) {
  lua_block<2, 2> b;
  ASSERT_TRUE(b.try_load(R"lua(
    return { regs = { { name = "N", offset = 0,
      on_write = function(self, old, new, raw)
        if new == 1 then
          id = self:after(10, function(s, now) s:set("N", s:get("N") + 1) end, 10)
        else
          self:cancel(id)
        end
        return old
      end } } }
  )lua").has_value());
  const device dev = b.make_device(0x10);
  bus<2> fabric;
  ASSERT_TRUE(fabric.try_map(0, dev.size(), dev).has_value());
  ASSERT_EQ(fabric.write(0, 4, 1), bus_status::ok);
  EXPECT_EQ(b.advance(35), 3u);
  EXPECT_EQ(b.bank().value(0), 3u);
  ASSERT_EQ(fabric.write(0, 4, 0), bus_status::ok);
  EXPECT_EQ(b.advance(100), 0u);
  EXPECT_EQ(b.bank().value(0), 3u);
}

TEST(LuaEngine, SharedEngineIsolatesGlobalsBetweenBlocks) {
  const test_cell<lua::lua_engine> engine{};
  lua_block<2, 2> a(*engine);
  lua_block<2, 2> b(*engine);
  // Each script keeps state in a global of the same name; they must not see each other's value.
  constexpr const char *kCounter = R"lua(
    counter = 0
    return { regs = { { name = "N", offset = 0,
      on_write = function(self, old, new, raw) counter = counter + new; return counter end } } }
  )lua";
  ASSERT_TRUE(a.try_load(kCounter, "=a").has_value());
  ASSERT_TRUE(b.try_load(kCounter, "=b").has_value());
  const device da = a.make_device(0x10);
  const device db = b.make_device(0x10);
  bus<2> fabric;
  ASSERT_TRUE(fabric.try_map(0x000, da.size(), da).has_value());
  ASSERT_TRUE(fabric.try_map(0x100, db.size(), db).has_value());
  ASSERT_EQ(fabric.write(0x000, 4, 5), bus_status::ok);
  ASSERT_EQ(fabric.write(0x000, 4, 5), bus_status::ok);
  ASSERT_EQ(fabric.write(0x100, 4, 1), bus_status::ok);
  EXPECT_EQ(a.bank().value(0), 10u);
  EXPECT_EQ(b.bank().value(0), 1u);
}

TEST(LuaEngine, BlockDestructionDoesNotDisturbPeersOrLeakRefs) {
  const test_cell<lua::lua_engine> engine{};
  lua_block<2, 2> keep(*engine);
  ASSERT_TRUE(keep.try_load("return { regs = { { name = 'X', offset = 0, on_read = function(s, v) return v + 1 end } } }")
                  .has_value());
  for (int i = 0; i < 50; ++i) {
    lua_block<2, 2> tmp(*engine);
    ASSERT_TRUE(tmp.try_load("return { regs = { { offset = 0, on_write = function(s, o, n) return n end } } }")
                    .has_value());
  }
  const device dev = keep.make_device(0x10);
  bus<1> fabric;
  ASSERT_TRUE(fabric.try_map(0, dev.size(), dev).has_value());
  keep.bank().set_value(0, 41);
  EXPECT_EQ(fabric.read(0, 4).value, 42u);
  EXPECT_EQ(keep.error_count(), 0u);
}

TEST(LuaEngine, AdoptsForeignState) {
  RELOCO_UNSAFE("foreign is a live interpreter, closed once at the end of the test") {
    lua_State *foreign = luaL_newstate();
    ASSERT_NE(foreign, nullptr);
    luaL_openlibs(foreign);
    {
      structo::sim::lua::lua_engine engine(foreign);
      EXPECT_EQ(engine.state(), foreign);
      structo::sim::lua::lua_block<4, 2> blk(engine);
      EXPECT_TRUE(blk.try_load("return { regs = { { offset = 0, reset = 5 } } }", "=t"));
    }
    EXPECT_EQ(lua_gettop(foreign), 0); // engine/blocks left the host stack balanced and the VM alive
    lua_close(foreign);
  }
}
