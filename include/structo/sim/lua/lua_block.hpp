// SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
//
// SPDX-License-Identifier: BSD-2-Clause

#pragma once

/** @file lua_block.hpp
 * @brief USER-SPACE ONLY. `structo::sim::lua::lua_block<MaxRegs, MaxTimers>`: a hardware block whose register
 * file, access side effects, interrupt line and timed behaviour are described by a Lua 5.4 script. It sits on
 * top of the freestanding core (`reg_bank`, `irq_out`, `timer_queue`) and exposes the same `device` handle, so
 * a scripted block maps on a `bus` exactly like a hand-written C++ block.
 *
 * This header needs `<lua.h>`/`<lauxlib.h>` and is therefore NOT part of the freestanding header set (it lives
 * in `sim/lua/`, which the header-check globs deliberately skip). Kernel-mode code must not include it.
 *
 * Only the base, table, string, math and utf8 libraries are opened; scripts cannot reach the file system, the
 * OS or the debug library.
 *
 * Engines: a `lua_block` default-constructs a private `lua_engine` (one VM). When a simulation has several
 * scripted blocks, create ONE `lua_engine` and pass it to each block: they then share the VM and its loaded
 * libraries, while every script still gets a private global environment.
 * @code
 * structo::sim::lua::lua_engine engine;                    // one VM for the whole simulation
 * structo::sim::lua::lua_block<8, 4> uart(engine);         // engine must outlive every block using it
 * structo::sim::lua::lua_block<16, 4> dma(engine);
 * @endcode
 *
 * Script contract: the chunk returns one table.
 * @code
 * -- uart.lua. Every field is optional except regs[].offset.
 * return {
 *   strict = false,                       -- true: accesses to unmapped offsets fail with bad_access
 *   regs = {
 *     -- name: lets hooks say self:get("STATUS"); offset: byte offset in the window (4-aligned, < 0xffffff00);
 *     -- reset: value after reset; ro/w1c/w1s/lock: bit masks (see reg_def in reg_bank.hpp).
 *     { name = "STATUS", offset = 0x00, reset = 0x1, ro = 0xffffffff,
 *       -- on_read(self, value) -> value the guest sees (return nothing to keep `value`).
 *       on_read = function(self, value) return value end },
 *     { name = "CTRL", offset = 0x04, lock = 0xff00 },
 *     { name = "IRQ", offset = 0x08, w1c = 0xffffffff,
 *       -- on_write(self, old, new, raw) -> value to store (return nothing to store `new`).
 *       on_write = function(self, old, new, raw)
 *         if new == 0 then self:irq(false) end
 *         return new
 *       end },
 *     { name = "GO", offset = 0x0c,
 *       on_write = function(self, old, new, raw)
 *         -- after(ticks, fn[, period]) -> timer id; fn(self, now) runs when simulated time reaches it.
 *         self:after(100, function(s, now) s:set_bits("IRQ", 1); s:irq(true) end)
 *         return old                       -- a doorbell stores nothing
 *       end },
 *   },
 *   on_reset = function(self) end,         -- runs at the end of every reset
 * }
 * @endcode
 *
 * `self` methods (hardware-side: they bypass masks, locks and hooks): `get(reg)`, `set(reg, v)`,
 * `set_bits(reg, mask)`, `clear_bits(reg, mask)`, `irq(level)`, `pulse()`, `after(ticks, fn[, period])`,
 * `cancel(timer_id)`, `now()`. `reg` is a register name (string) or its byte offset (integer).
 *
 * @code
 * structo::sim::lua::lua_block<8, 4> blk;                 // up to 8 registers, 4 live script timers
 * if (!blk.try_load(source_text, "=uart.lua")) { ... blk.last_error() ... }
 * structo::sim::bus<4> fabric;
 * auto dev = blk.make_device(0x1000, "uart");             // 4 KiB window; blk must outlive the mapping
 * (void)fabric.try_map(0x4000'0000, dev.size(), dev);
 * (void)fabric.write(0x4000'0008, 4, 0);                  // runs the script's on_write
 * blk.advance(100);                                       // drives script timers
 * bool line = blk.irq().level();                          // the block's interrupt output
 * @endcode
 *
 * Script errors never propagate into the host: a failing hook is caught, counted (`error_count()`), its message
 * kept in `last_error()`, and the access continues with the unmodified value.
 */

#include <structo/sim/device.hpp>
#include <structo/sim/irq.hpp>
#include <structo/sim/reg_bank.hpp>
#include <structo/sim/timer_queue.hpp>

#include <reloco/array.hpp>
#include <reloco/cell.hpp>
#include <reloco/error.hpp>
#include <reloco/function_ref.hpp>
#include <reloco/inline_string.hpp>
#include <reloco/lifetime.hpp>
#include <reloco/mem.hpp>
#include <reloco/string_view.hpp>

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

#include <cstddef>
#include <cstdint>

namespace structo::sim::lua {

// The Lua C API is pointer based by nature; the glue below is confined to this header.

/**
 * @brief One Lua 5.4 VM that any number of `lua_block`s can share. Creating a VM per script is wasteful (each
 * costs tens of KiB and a library load); share one engine across all blocks of a simulation instead. The VM is
 * created lazily on first use and only the safe libraries are opened. Not thread-safe: blocks sharing an
 * engine must be driven from one thread. Must outlive every block attached to it.
 */
class RELOCO_OWNER lua_engine {
public:
  lua_engine() noexcept = default;

  /**
   * @brief Adopts a VM owned by someone else (e.g. `sol::state::lua_state()` under sol2). The engine never
   * closes it and opens no libraries: the host decides what scripts may see. The VM must outlive the engine and
   * every block on it, and must only be driven from one thread. Blocks keep their stack use balanced and hold
   * only registry references, so the host may keep using the VM between calls.
   */
  RELOCO_UNSAFE("foreign is null or a live VM that outlives the engine and every block on it, driven from one thread")
  explicit lua_engine(lua_State *foreign RELOCO_LIFETIMEBOUND) noexcept : L_(foreign), owned_(foreign == nullptr) {}

  ~lua_engine() {
    if (L_ != nullptr && owned_)
      RELOCO_UNSAFE("L_ is the VM this engine created; no block outlives the engine") { lua_close(L_); }
  }
  lua_engine(const lua_engine &) = delete;
  lua_engine &operator=(const lua_engine &) = delete;
  lua_engine(lua_engine &&) = delete;
  lua_engine &operator=(lua_engine &&) = delete;

  /** @brief The VM, created on first call; `nullptr` if allocation failed. */
  [[nodiscard]] lua_State *state() & noexcept RELOCO_LIFETIMEBOUND {
    RELOCO_UNSAFE("L_ is the live VM from the engine, which outlives this block; the stack layout is as commented") {
      if (L_ == nullptr) {
        L_ = luaL_newstate();
        if (L_ != nullptr) {
          open_lib("_G", luaopen_base);
          open_lib(LUA_TABLIBNAME, luaopen_table);
          open_lib(LUA_STRLIBNAME, luaopen_string);
          open_lib(LUA_MATHLIBNAME, luaopen_math);
          open_lib(LUA_UTF8LIBNAME, luaopen_utf8);
        }
      }
      return L_;
    }
  }

private:
  void open_lib(const char *name, lua_CFunction f) noexcept {
    RELOCO_UNSAFE("L_ is the live VM from the engine, which outlives this block; the stack layout is as commented") {
      luaL_requiref(L_, name, f, 1);
      lua_pop(L_, 1);
    }
  }

  lua_State *L_ = nullptr;
  bool owned_ = true;
};

template <std::size_t MaxRegs = 32, std::size_t MaxTimers = 8> class RELOCO_OWNER lua_block {
  static_assert(MaxRegs >= 1 && MaxRegs <= 64, "lua_block supports 1..64 registers");
  static_assert(MaxTimers >= 1, "lua_block needs at least one timer slot");

public:
  /** @brief Offsets at or above this are reserved for unused register slots; scripts must stay below. */
  static constexpr std::uint32_t reserved_offset_base = 0xffff'ff00u;

  /** @brief Block with a private engine. Prefer the shared-engine constructor when there are several blocks. */
  lua_block() noexcept : bank_(defs_) {
    init();
    L_ = own_.state();
  }

  /** @brief Block running on the shared @p engine, which must outlive it. Each block gets its own global
   * environment, so scripts cannot clobber each other's globals. */
  explicit lua_block(lua_engine &engine RELOCO_LIFETIMEBOUND RELOCO_LIFETIME_CAPTURE_BY_THIS) noexcept : bank_(defs_) {
    init();
    L_ = engine.state();
  }

  ~lua_block() { release_all(); }

  lua_block(const lua_block &) = delete;
  lua_block &operator=(const lua_block &) = delete;
  lua_block(lua_block &&) = delete;
  lua_block &operator=(lua_block &&) = delete;

  /**
   * @brief Runs @p source (a chunk returning the table described in the file comment) and builds the block.
   * @p chunk_name (literal; Lua convention `"=name"`) appears in error messages. Fails with
   * `unsupported_operation` (no Lua state), `invalid_state` (already loaded), `capacity_exceeded` (more
   * registers than `MaxRegs`) or `invalid_argument` (syntax/runtime error or malformed table; see
   * `last_error()`).
   */
  [[nodiscard]] reloco::result<void> try_load(reloco::string_view source,
                                              const char *RELOCO_STATIC_STR chunk_name = "=script") noexcept {
    RELOCO_UNSAFE("L_ is the live VM from the engine, which outlives this block; the stack layout is as commented") {
      if (L_ == nullptr)
        return reloco::unexpected(reloco::error::unsupported_operation);
      if (loaded_)
        return reloco::unexpected(reloco::error::invalid_state);
      release_all(); // a previous failed attempt may have left references behind
      if (luaL_loadbufferx(L_, source.data(), source.size(), chunk_name, "t") != LUA_OK)
        return fail_top();
      // Private _ENV: reads fall through to the shared globals, writes stay local to this block.
      lua_newtable(L_);
      lua_newtable(L_);
      lua_pushglobaltable(L_);
      lua_setfield(L_, -2, "__index");
      lua_setmetatable(L_, -2);
      (void)lua_setupvalue(L_, -2, 1);
      if (lua_pcall(L_, 0, 1, 0) != LUA_OK)
        return fail_top();
      if (!lua_istable(L_, -1)) {
        lua_pop(L_, 1);
        return fail("script must return a table");
      }
      const auto res = parse_definition();
      lua_pop(L_, 1);
      if (!res)
        return res;
      make_self();
      loaded_ = true;
      reset();
      return {};
    }
  }

  /** @brief The block as a mappable device with a @p window_size byte window. `*this` must outlive it. */
  [[nodiscard]] device make_device(std::uint64_t window_size,
                                   const char *RELOCO_STATIC_STR name = nullptr) const & noexcept RELOCO_LIFETIMEBOUND {
    return device(*this, window_size, name);
  }

  /** @brief The device interface: one access to the register page, through the script's hooks. */
  [[nodiscard]] bus_status access(std::uint64_t offset, txn &t) const noexcept {
    return bank_.access(offset, t, *this);
  }

  [[nodiscard]] const reg_bank<MaxRegs> &bank() const & noexcept RELOCO_LIFETIMEBOUND { return bank_; }
  [[nodiscard]] irq_out &irq() & noexcept RELOCO_LIFETIMEBOUND { return irq_; }
  [[nodiscard]] const irq_out &irq() const & noexcept RELOCO_LIFETIMEBOUND { return irq_; }
  [[nodiscard]] const timer_queue<MaxTimers> &timers() const & noexcept RELOCO_LIFETIMEBOUND { return timers_; }

  /** @brief Advances simulated time, running script timers that become due. Returns how many fired. */
  std::size_t advance(std::uint64_t ticks) const noexcept { return timers_.advance(ticks); }

  /** @brief Resets registers, cancels script timers, drops the interrupt line, then runs `on_reset`. */
  void reset() const noexcept {
    bank_.reset();
    run_reset();
  }

  [[nodiscard]] bool loaded() const noexcept { return loaded_; }
  [[nodiscard]] std::size_t register_count() const noexcept { return count_; }
  [[nodiscard]] unsigned error_count() const noexcept { return errors_.get(); }
  /** @brief A copy of the last error message (empty if none). */
  [[nodiscard]] reloco::inline_string<192> last_error() const noexcept {
    const auto text = last_error_.borrow();
    return *text;
  }

private:
  // One script timer: the callback the queue calls (it reaches the block through owner).
  struct RELOCO_POINTER timer_cb {
    reloco::optional<const lua_block &> owner{};
    reloco::cell<int> ref{LUA_NOREF};
    reloco::cell<bool> used{false};
    reloco::cell<bool> periodic{false};
    reloco::cell<timer_handle> handle{};

    void operator()(std::uint64_t now) const noexcept { owner->fire(*this, now); }
  };
  struct hook_refs {
    int on_read = LUA_NOREF;
    int on_write = LUA_NOREF;
  };

  void init() noexcept {
    for (std::size_t i = 0; i < MaxRegs; ++i)
      defs_[i].offset = reserved_offset_base + static_cast<std::uint32_t>((i & 0x3fu) * 4u);
    // The timer callbacks reach the block that owns them (a self-reference of a pinned object).
    reloco::optional<const lua_block &> self;
    RELOCO_UNSAFE("a pinned owner of its timer callbacks: copy and move deleted, and only its own timers_, driven "
                  "through this block, calls them") {
      self = reloco::unsafe_unbound(reloco::optional<const lua_block &>(*this));
    }
    for (std::size_t i = 0; i < MaxTimers; ++i)
      timer_cbs_[i].owner = self;
  }

  // Drops every registry reference this block holds, so a shared VM does not accumulate garbage.
  void release_all() noexcept {
    RELOCO_UNSAFE("L_ is the live VM from the engine, which outlives this block; the stack layout is as commented") {
      if (L_ == nullptr)
        return;
      for (std::size_t i = 0; i < MaxRegs; ++i) {
        release_ref(L_, hooks_[i].on_read);
        release_ref(L_, hooks_[i].on_write);
      }
      for (std::size_t i = 0; i < MaxTimers; ++i)
        release_timer(L_, timer_cbs_[i]);
      release_ref(L_, names_ref_);
      release_ref(L_, reset_ref_);
      release_ref(L_, self_ref_);
    }
  }

  void record_error(const char *msg) const noexcept {
    errors_.set(errors_.get() + 1);
    auto text = last_error_.borrow_mut();
    text->clear();
    RELOCO_UNSAFE("Lua's messages are NUL-terminated") {
      (void)text->try_assign(reloco::string_view(msg != nullptr ? msg : "unknown error"));
    }
  }

  reloco::result<void> fail(const char *msg) noexcept {
    record_error(msg);
    return reloco::unexpected(reloco::error::invalid_argument);
  }

  // Consumes the error object on top of the stack.
  reloco::result<void> fail_top() noexcept {
    RELOCO_UNSAFE("L_ is the live VM from the engine, which outlives this block; the stack layout is as commented") {
      record_error(lua_tostring(L_, -1));
      lua_pop(L_, 1);
      return reloco::unexpected(reloco::error::invalid_argument);
    }
  }

  static std::uint32_t to_u32(lua_Integer v) noexcept { return static_cast<std::uint32_t>(v & 0xffff'ffffLL); }
  // Lua integers are signed 64-bit; negative values clamp to 0 and the top bit is dropped on the way in/out.
  static std::uint64_t to_u64(lua_Integer v) noexcept {
    return static_cast<std::uint64_t>(v & 0x7fff'ffff'ffff'ffffLL);
  }
  static lua_Integer to_lua(std::uint64_t v) noexcept { return static_cast<lua_Integer>(v & 0x7fff'ffff'ffff'ffffULL); }

  // Optional integer field @p key of the table on top of the stack.
  [[nodiscard]] std::uint32_t field_u32(const char *key, std::uint32_t fallback) noexcept {
    RELOCO_UNSAFE("L_ is the live VM from the engine, which outlives this block; the stack layout is as commented") {
      lua_getfield(L_, -1, key);
      int isnum = 0;
      const lua_Integer v = lua_tointegerx(L_, -1, &isnum);
      lua_pop(L_, 1);
      return isnum != 0 ? to_u32(v) : fallback;
    }
  }

  // Stores the function field @p key of the table on top of the stack in the registry; returns its reference.
  [[nodiscard]] int field_fn_ref(const char *key) noexcept {
    RELOCO_UNSAFE("L_ is the live VM from the engine, which outlives this block; the stack layout is as commented") {
      lua_getfield(L_, -1, key);
      if (lua_isfunction(L_, -1))
        return luaL_ref(L_, LUA_REGISTRYINDEX);
      lua_pop(L_, 1);
      return LUA_NOREF;
    }
  }

  static void release_ref(lua_State *L, int &ref) noexcept {
    RELOCO_UNSAFE("L_ is the live VM from the engine, which outlives this block; the stack layout is as commented") {
      if (ref != LUA_NOREF)
        luaL_unref(L, LUA_REGISTRYINDEX, ref);
      ref = LUA_NOREF;
    }
  }
  static void release_ref(lua_State *L, const reloco::cell<int> &ref) noexcept {
    int r = ref.get();
    release_ref(L, r);
    ref.set(r);
  }

  // Stack on entry and exit: [definition]. On failure nothing extra is left behind.
  reloco::result<void> parse_definition() noexcept {
    RELOCO_UNSAFE("L_ is the live VM from the engine, which outlives this block; the stack layout is as commented") {
      lua_getfield(L_, -1, "strict");
      bank_.set_strict(lua_toboolean(L_, -1) != 0);
      lua_pop(L_, 1);

      lua_newtable(L_); // [def, names]: register name -> index
      lua_getfield(L_, -2, "regs");
      if (!lua_istable(L_, -1)) {
        lua_pop(L_, 2);
        return fail("'regs' must be a table");
      }
      const auto n = static_cast<std::size_t>(to_u64(luaL_len(L_, -1)));
      if (n > MaxRegs) {
        lua_pop(L_, 2);
        record_error("too many registers for this lua_block capacity");
        return reloco::unexpected(reloco::error::capacity_exceeded);
      }
      for (std::size_t i = 0; i < n; ++i) {
        lua_rawgeti(L_, -1, to_lua(i + 1)); // [def, names, regs, entry]
        if (!lua_istable(L_, -1)) {
          lua_pop(L_, 3);
          return fail("each regs[] entry must be a table");
        }
        lua_getfield(L_, -1, "offset");
        int isnum = 0;
        const lua_Integer off = lua_tointegerx(L_, -1, &isnum);
        lua_pop(L_, 1);
        if (isnum == 0 || off < 0 || off >= to_lua(reserved_offset_base) || (off & 3) != 0) {
          lua_pop(L_, 3);
          return fail("regs[].offset must be a 4-aligned integer below 0xffffff00");
        }
        reg_def d;
        d.offset = to_u32(off);
        d.reset_value = field_u32("reset", 0);
        d.ro_mask = field_u32("ro", 0);
        d.w1c_mask = field_u32("w1c", 0);
        d.w1s_mask = field_u32("w1s", 0);
        d.lock_mask = field_u32("lock", 0);
        hooks_[i].on_read = field_fn_ref("on_read");
        hooks_[i].on_write = field_fn_ref("on_write");
        d.hook_read = hooks_[i].on_read != LUA_NOREF;
        d.hook_write = hooks_[i].on_write != LUA_NOREF;
        defs_[i] = d;
        lua_getfield(L_, -1, "name"); // [def, names, regs, entry, name]
        if (lua_type(L_, -1) == LUA_TSTRING) {
          lua_pushinteger(L_, to_lua(i));
          lua_rawset(L_, -5); // names[name] = i; pops name and index
        } else {
          lua_pop(L_, 1);
        }
        lua_pop(L_, 1); // entry
      }
      lua_pop(L_, 1); // regs
      count_ = n;
      if (!bank_.valid()) {
        lua_pop(L_, 1);
        return fail("duplicate register offsets");
      }
      names_ref_ = luaL_ref(L_, LUA_REGISTRYINDEX); // pops names
      reset_ref_ = field_fn_ref("on_reset");
      return {};
    }
  }

  // Creates the `self` table handed to every hook; its methods close over `this`.
  void make_self() noexcept {
    RELOCO_UNSAFE("L_ is the live VM from the engine, which outlives this block; the stack layout is as commented") {
      static constexpr luaL_Reg methods[] = {
          {"get", &l_get}, {"set", &l_set},     {"set_bits", &l_set_bits}, {"clear_bits", &l_clear_bits},
          {"irq", &l_irq}, {"pulse", &l_pulse}, {"after", &l_after},       {"cancel", &l_cancel},
          {"now", &l_now}, {nullptr, nullptr}};
      lua_newtable(L_);
      lua_pushlightuserdata(L_, this);
      luaL_setfuncs(L_, methods, 1);
      self_ref_ = luaL_ref(L_, LUA_REGISTRYINDEX);
    }
  }

  // Calls the function below @p nargs arguments on the stack; on success leaves @p nres results.
  [[nodiscard]] bool call(int nargs, int nres) const noexcept {
    RELOCO_UNSAFE("L_ is the live VM from the engine, which outlives this block; the stack layout is as commented") {
      if (lua_pcall(L_, nargs, nres, 0) == LUA_OK)
        return true;
      record_error(lua_tostring(L_, -1));
      lua_pop(L_, 1);
      return false;
    }
  }

  void push_self() const noexcept {
    RELOCO_UNSAFE("L_ is the live VM from the engine, which outlives this block; the stack layout is as commented") {
      lua_rawgeti(L_, LUA_REGISTRYINDEX, self_ref_);
    }
  }

  // Pops the call result; returns it if it is an integer, else @p fallback.
  [[nodiscard]] std::uint32_t pop_u32_or(std::uint32_t fallback) const noexcept {
    RELOCO_UNSAFE("L_ is the live VM from the engine, which outlives this block; the stack layout is as commented") {
      int isnum = 0;
      const lua_Integer v = lua_tointegerx(L_, -1, &isnum);
      lua_pop(L_, 1);
      return isnum != 0 ? to_u32(v) : fallback;
    }
  }

  template <std::size_t> friend class sim::reg_bank; // the bank calls on_read/on_write

  std::uint32_t on_read(std::size_t index, std::uint32_t value) const noexcept {
    RELOCO_UNSAFE("L_ is the live VM from the engine, which outlives this block; the stack layout is as commented") {
      lua_rawgeti(L_, LUA_REGISTRYINDEX, hooks_[index].on_read);
      push_self();
      lua_pushinteger(L_, to_lua(value));
      return call(2, 1) ? pop_u32_or(value) : value;
    }
  }

  std::uint32_t on_write(std::size_t index, std::uint32_t old_value, std::uint32_t new_value,
                         std::uint32_t raw) const noexcept {
    RELOCO_UNSAFE("L_ is the live VM from the engine, which outlives this block; the stack layout is as commented") {
      lua_rawgeti(L_, LUA_REGISTRYINDEX, hooks_[index].on_write);
      push_self();
      lua_pushinteger(L_, to_lua(old_value));
      lua_pushinteger(L_, to_lua(new_value));
      lua_pushinteger(L_, to_lua(raw));
      return call(4, 1) ? pop_u32_or(new_value) : new_value;
    }
  }

  void run_reset() const noexcept {
    RELOCO_UNSAFE("L_ is the live VM from the engine, which outlives this block; the stack layout is as commented") {
      // Hardware reset cancels pending timers and drops the interrupt line before the script observes it.
      timers_.reset();
      for (std::size_t i = 0; i < MaxTimers; ++i)
        release_timer(L_, timer_cbs_[i]);
      irq_.set(false);
      if (!loaded_ || reset_ref_ == LUA_NOREF)
        return;
      lua_rawgeti(L_, LUA_REGISTRYINDEX, reset_ref_);
      push_self();
      (void)call(1, 0);
    }
  }

  // Static, given the state: releasing one slot borrows only it, not the whole block it is part of.
  static void release_timer(lua_State *L, const timer_cb &cb) noexcept {
    if (L != nullptr)
      release_ref(L, cb.ref);
    cb.used.set(false);
    cb.periodic.set(false);
  }

  // Runs the script callback of timer @p cb, due at @p now.
  void fire(const timer_cb &cb, std::uint64_t now) const noexcept {
    RELOCO_UNSAFE("L_ is the live VM from the engine, which outlives this block; the stack layout is as commented") {
      const int ref = cb.ref.get();
      const bool periodic = cb.periodic.get();
      lua_rawgeti(L_, LUA_REGISTRYINDEX, ref);
      push_self();
      lua_pushinteger(L_, to_lua(now));
      (void)call(2, 0);
      // The callback may have cancelled (and even re-used) this slot; only retire a one-shot we still own.
      if (!periodic && cb.used.get() && cb.ref.get() == ref)
        release_timer(L_, cb);
    }
  }

  // ---- Lua-side methods of `self` ----

  // The block is shared (`&self`) while a script runs: hooks and timers reach it through const references.
  static const lua_block &self_of(lua_State *L RELOCO_LIFETIMEBOUND) noexcept {
    RELOCO_UNSAFE("Lua calls this as a method of the self table built by make_self, so upvalue 1 is this block and the "
                  "stack holds its arguments") {
      return *static_cast<const lua_block *>(lua_touserdata(L, lua_upvalueindex(1)));
    }
  }

  // Resolves a register name (string) or byte offset (integer) at stack index @p arg to a register index.
  std::size_t reg_arg(lua_State *L, int arg) const noexcept {
    RELOCO_UNSAFE("L_ is the live VM from the engine, which outlives this block; the stack layout is as commented") {
      if (lua_type(L, arg) == LUA_TSTRING) {
        lua_rawgeti(L, LUA_REGISTRYINDEX, names_ref_);
        lua_pushvalue(L, arg);
        lua_rawget(L, -2);
        int isnum = 0;
        const lua_Integer v = lua_tointegerx(L, -1, &isnum);
        lua_pop(L, 2);
        if (isnum != 0)
          return static_cast<std::size_t>(to_u64(v));
      } else if (lua_isinteger(L, arg) != 0) {
        const lua_Integer off = lua_tointeger(L, arg);
        if (off >= 0 && off <= to_lua(UINT32_MAX)) {
          const auto idx = bank_.try_find(to_u32(off));
          if (idx && *idx < count_)
            return *idx;
        }
      }
      luaL_argerror(L, arg, "unknown register");
      return 0;
    }
  }

  static int l_get(lua_State *L) noexcept {
    RELOCO_UNSAFE("Lua calls this as a method of the self table built by make_self, so upvalue 1 is this block and the "
                  "stack holds its arguments") {
      const lua_block &b = self_of(L);
      lua_pushinteger(L, to_lua(b.bank_.value(b.reg_arg(L, 2))));
      return 1;
    }
  }
  static int l_set(lua_State *L) noexcept {
    RELOCO_UNSAFE("Lua calls this as a method of the self table built by make_self, so upvalue 1 is this block and the "
                  "stack holds its arguments") {
      const lua_block &b = self_of(L);
      b.bank_.set_value(b.reg_arg(L, 2), to_u32(luaL_checkinteger(L, 3)));
      return 0;
    }
  }
  static int l_set_bits(lua_State *L) noexcept {
    RELOCO_UNSAFE("Lua calls this as a method of the self table built by make_self, so upvalue 1 is this block and the "
                  "stack holds its arguments") {
      const lua_block &b = self_of(L);
      b.bank_.set_bits(b.reg_arg(L, 2), to_u32(luaL_checkinteger(L, 3)));
      return 0;
    }
  }
  static int l_clear_bits(lua_State *L) noexcept {
    RELOCO_UNSAFE("Lua calls this as a method of the self table built by make_self, so upvalue 1 is this block and the "
                  "stack holds its arguments") {
      const lua_block &b = self_of(L);
      b.bank_.clear_bits(b.reg_arg(L, 2), to_u32(luaL_checkinteger(L, 3)));
      return 0;
    }
  }
  static int l_irq(lua_State *L) noexcept {
    RELOCO_UNSAFE("Lua calls this as a method of the self table built by make_self, so upvalue 1 is this block and the "
                  "stack holds its arguments") {
      self_of(L).irq_.set(lua_toboolean(L, 2) != 0);
      return 0;
    }
  }
  static int l_pulse(lua_State *L) noexcept {
    RELOCO_UNSAFE("Lua calls this as a method of the self table built by make_self, so upvalue 1 is this block and the "
                  "stack holds its arguments") {
      self_of(L).irq_.pulse();
      return 0;
    }
  }
  static int l_now(lua_State *L) noexcept {
    RELOCO_UNSAFE("Lua calls this as a method of the self table built by make_self, so upvalue 1 is this block and the "
                  "stack holds its arguments") {
      lua_pushinteger(L, to_lua(self_of(L).timers_.now()));
      return 1;
    }
  }
  static int l_after(lua_State *L) noexcept {
    RELOCO_UNSAFE("Lua calls this as a method of the self table built by make_self, so upvalue 1 is this block and the "
                  "stack holds its arguments") {
      const lua_block &b = self_of(L);
      const lua_Integer ticks = luaL_checkinteger(L, 2);
      luaL_checktype(L, 3, LUA_TFUNCTION);
      const lua_Integer period = luaL_optinteger(L, 4, 0);
      if (ticks < 0 || period < 0)
        return luaL_error(L, "ticks and period must be >= 0");
      std::size_t slot = MaxTimers;
      for (std::size_t i = 0; i < MaxTimers; ++i) {
        if (!b.timer_cbs_[i].used.get()) {
          slot = i;
          break;
        }
      }
      if (slot == MaxTimers)
        return luaL_error(L, "no free timer slot");
      const timer_cb &cb = b.timer_cbs_[slot];
      const auto h = b.timers_.try_schedule(to_u64(ticks), timer_fn(cb), to_u64(period));
      if (!h)
        return luaL_error(L, "timer queue full");
      lua_pushvalue(L, 3);
      cb.ref.set(luaL_ref(L, LUA_REGISTRYINDEX));
      cb.periodic.set(period != 0);
      cb.used.set(true);
      cb.handle.set(*h);
      lua_pushinteger(L, to_lua(slot));
      return 1;
    }
  }
  static int l_cancel(lua_State *L) noexcept {
    RELOCO_UNSAFE("Lua calls this as a method of the self table built by make_self, so upvalue 1 is this block and the "
                  "stack holds its arguments") {
      const lua_block &b = self_of(L);
      const lua_Integer slot = luaL_checkinteger(L, 2);
      if (slot < 0 || static_cast<std::size_t>(to_u64(slot)) >= MaxTimers ||
          !b.timer_cbs_[static_cast<std::size_t>(to_u64(slot))].used.get()) {
        lua_pushboolean(L, 0);
        return 1;
      }
      const timer_cb &cb = b.timer_cbs_[static_cast<std::size_t>(to_u64(slot))];
      const bool ok = static_cast<bool>(b.timers_.cancel(cb.handle.get()));
      release_timer(b.L_, cb);
      lua_pushboolean(L, ok ? 1 : 0);
      return 1;
    }
  }

  lua_engine own_{}; // only touched by the default constructor
  reloco::array<reg_def, MaxRegs> defs_{};
  reg_bank<MaxRegs> bank_;
  irq_out irq_{};
  timer_queue<MaxTimers> timers_{};
  reloco::array<hook_refs, MaxRegs> hooks_{};
  reloco::array<timer_cb, MaxTimers> timer_cbs_{};
  reloco::ref_cell<reloco::inline_string<192>> last_error_{};
  lua_State *L_ = nullptr;
  int names_ref_ = LUA_NOREF;
  int reset_ref_ = LUA_NOREF;
  int self_ref_ = LUA_NOREF;
  std::size_t count_ = 0;
  reloco::cell<unsigned> errors_{0};
  bool loaded_ = false;
};

} // namespace structo::sim::lua
