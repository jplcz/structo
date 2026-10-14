# Hardware block simulator framework (`structo/sim/`)

A small, **freestanding** framework for building fake hardware: register-file blocks, a security-tagged bus
fabric, interrupt lines and simulated time. Use it to back pseudo-drivers running in QEMU, to unit-test drivers
without silicon, or to model access-control hardware (TrustZone-style controllers are just bus *filters*).

The core (`include/structo/sim/*.hpp`) uses no allocation, no exceptions, no `std::` containers and is checked by
`reloco-tidy`, so it is usable in kernel mode. The **Lua layer** (`include/structo/sim/lua/`) is user-space only
and is never part of the freestanding header set.

| Header | Provides |
|---|---|
| `sim_types.hpp` | `security_state`, `bus_status`, `txn`, `valid_access_size()`, `size_mask()` |
| `device.hpp` | `device_ops` (raw function-pointer table), `device` (non-owning handle) |
| `reg_bank.hpp` | `reg_def`, `reg_bank<N>`, `make_device(reg_bank&, ...)` |
| `bus.hpp` | `bus<MaxMaps, MaxFilters>`, filters, fault hook, `make_device(bus&, ...)` (nesting) |
| `irq.hpp` | `irq_out` interrupt/event line |
| `timer_queue.hpp` | `timer_queue<N>` deterministic simulated time |
| `lua/lua_block.hpp` | `lua_block<MaxRegs, MaxTimers>`: a block described by a Lua script (user space) |

Conventions follow `docs/coding-guide.md`: callbacks are **raw function pointers** with a `void *ctx`; fallible
operations are `try_*` returning `reloco::result`; indexed accessors are checked (trap on bad index) with a
`try_` twin; handles (`device`, `bus`, `reg_bank`, `timer_queue`) are `RELOCO_POINTER` views whose referents must
outlive them.

## Transactions

`txn` is one 1/2/4/8-byte access: `address`, `data` (result for reads, value for writes), `size`, `write`,
`state` (`security_state`: secure / non_secure / realm / root) and a free-form `master` id. `bus_status` is
`ok`, `decode_error` (nothing mapped / straddles a window end), `denied` (a filter refused) or `bad_access`
(illegal size, misalignment, or the device rejected it).

## Register blocks: `reg_bank<N>`

```cpp
#include <structo/sim/bus.hpp>

namespace sim = structo::sim;

struct blk {
  sim::irq_out irq;                 // the block's interrupt output
  sim::reg_bank<4> *regs = nullptr;
};

enum : std::size_t { STATUS, CTRL, IRQ_STATUS, DOORBELL, NREGS };

// on_read: index = which register, value = stored value; return what the guest sees.
static std::uint32_t on_read(void *ctx, std::size_t index, std::uint32_t value) noexcept { return value; }

// on_write: old = stored value, new_value = after masks/locks, raw = the lane the guest wrote;
// return the value to store. A doorbell stores nothing, so it returns `old`.
static std::uint32_t on_write(void *ctx, std::size_t index, std::uint32_t old, std::uint32_t new_value,
                              std::uint32_t raw) noexcept {
  auto *b = static_cast<blk *>(ctx);
  if (index == IRQ_STATUS && new_value == 0)
    b->irq.set(false); // all pending cleared: drop the line
  return index == DOORBELL ? old : new_value;
}

// Fields: offset, reset_value, ro_mask, w1c_mask, w1s_mask, lock_mask, on_read, on_write (nullptr = none).
static constexpr reloco::array<sim::reg_def, NREGS> defs{{
    {0x00, 0x1, 0xffff'ffff, 0, 0, 0, &on_read, nullptr},  // STATUS: all bits read-only
    {0x04, 0x0, 0, 0, 0, 0xff00, nullptr, nullptr},         // CTRL: RW, bits 15:8 freeze on lock()
    {0x08, 0x0, 0, 0xffff'ffff, 0, 0, nullptr, &on_write},  // IRQ_STATUS: write 1 to clear
    {0x0c, 0x0, 0, 0, 0, 0, nullptr, &on_write},            // DOORBELL
}};

blk b;
sim::reg_bank<NREGS> regs(defs);   // defs must outlive the bank; offsets unique and 4-aligned (valid())
b.regs = &regs;
regs.set_context(&b);              // passed to every hook
regs.set_strict(false);            // true: unmapped offsets return bad_access instead of RAZ/WI
sim::device dev = sim::make_device(regs, 0x1000, "demo"); // 4 KiB window; regs must outlive dev
```

Access rules: sub-word accesses merge into a 32-bit lane (other lanes behave as a no-op write: unchanged for
RW, 0 for W1C/W1S bits); an 8-byte access is split in two words; unaligned accesses fail with `bad_access`.
Mask order per write: `ro` bits ignored, `w1c` clears written-1 bits, `w1s` sets them, `lock_mask` bits keep their
old value after `lock()` (sticky until `reset()`), then `on_write` may override the result.

Hardware-side accessors bypass masks, locks and hooks (the block's own logic uses them): `value(i)` /
`try_value(i)`, `set_value(i, v)`, `set_bits(i, m)`, `clear_bits(i, m)`, `try_find(offset)`.
`reset()` restores reset values, drops the lock and runs the optional `set_reset_hook`.

## Fabric: `bus<MaxMaps, MaxFilters>`

```cpp
// A filter decides per transaction; return false to fail it with bus_status::denied.
// ctx: filter state; t: the transaction (absolute address); mapping: index returned by try_map().
static bool secure_only(void *ctx, const sim::txn &t, std::size_t mapping) noexcept {
  return mapping != *static_cast<std::size_t *>(ctx) || t.state == sim::security_state::secure;
}
// Fault hook: runs for every transaction that does not end in bus_status::ok.
static void on_fault(void *ctx, const sim::txn &t, sim::bus_status st) noexcept { ++*static_cast<int *>(ctx); }

sim::bus<8, 4> fabric;                                  // up to 8 mappings and 4 filters
auto slot = fabric.try_map(0x4000'0000, dev.size(), dev); // fails: overlap, wrap, capacity
std::size_t guarded = *slot;
(void)fabric.try_add_filter(&secure_only, &guarded);
int faults = 0;
fabric.set_fault_hook(&on_fault, &faults);

(void)fabric.write(0x4000'0004, 4, 0x1234, sim::security_state::secure);    // ok
auto r = fabric.read(0x4000'0004, 4, sim::security_state::non_secure);      // r.status == denied
```

Filters run in registration order before the device sees the access, which is where access-controller models
(memory/peripheral protection controllers, firewalls, tracers) plug in. A bus is itself mappable:
`sim::make_device(child_bus, window, name)` lets fabrics nest; the child decodes **relative** to its window.
`access(txn*)` is the general entry; `read()`/`write()` are conveniences; `try_decode(addr)` resolves a mapping.

## Interrupts: `irq_out`

```cpp
// sink: called with the new level only when the line changes; ctx: what was passed to connect().
static void on_irq(void *ctx, bool level) noexcept { *static_cast<bool *>(ctx) = level; }
bool gic_pin = false;
sim::irq_out line;
line.connect(&on_irq, &gic_pin);
line.set(true);  // sink(true)
line.set(true);  // no change, no call
line.pulse();    // forced low, then rising + falling edge; ends low
```

`level()` and `changes()` (count of level changes) help in tests; `disconnect()` removes the sink.

## Time: `timer_queue<N>`

```cpp
// fn: called when the timer fires; ctx: what was passed to try_schedule(); now: simulated time of the event.
static void done(void *ctx, std::uint64_t now) noexcept { ++*static_cast<int *>(ctx); }

sim::timer_queue<8> timers;                               // up to 8 pending timers
int fired = 0;
auto h = timers.try_schedule(100, &done, &fired);         // one-shot, 100 ticks from now
auto p = timers.try_schedule(10, &done, &fired, 10);      // first at +10, then every 10 ticks
timers.advance(25);                                       // periodic timer fires at 10 and 20
(void)timers.cancel(*p);                                  // generation-checked: stale handles fail
timers.advance(100);                                      // the one-shot fires at 100
```

A tick is whatever you decide (a CPU cycle, a microsecond). Callbacks run in deadline order (ties: scheduling
order) with `now()` equal to their deadline and may schedule or cancel timers. Also `step()` (jump to the next
deadline), `try_next_deadline()`, `pending()`, `pending_count()`, `reset()`.

## Integrating with a pseudo-driver / hypervisor

A `device` is a `{ops, ctx, size, name}` triple, so a VM-exit MMIO handler only needs
`fabric.access(&t)` with the trapped address and size; wire `irq_out::connect` to your interrupt-injection
routine and call `timers.advance()` from your tick source (host clock divided down, or instruction count). Hand
written blocks implement `device_ops` directly (`access(ctx, offset, txn*)` plus optional `reset(ctx)`), see the
example in `device.hpp`.

## Lua-scripted blocks (user space only)

`sim/lua/lua_block.hpp` builds a block from a Lua 5.4 script. It needs `liblua5.4-dev` (CMake option is automatic
via `pkg-config lua5.4`) and must not be included from kernel code. Only the base, table, string, math and utf8
libraries are opened.

```lua
-- timer_block.lua (examples/sim/): CTRL = delay, writing START raises STATUS bit 0 and the IRQ after CTRL ticks.
---@type sim.BlockDef
return {
  strict = false,                       -- true: unmapped offsets fail with bad_access
  regs = {
    -- name: for self:get("CTRL"); offset: 4-aligned, below 0xffffff00; reset/ro/w1c/w1s/lock: bit masks.
    { name = "CTRL", offset = 0x00 },
    { name = "STATUS", offset = 0x04, w1c = 0xffffffff,
      -- on_write(self, old, new, raw) -> value to store (return nothing to store `new`).
      on_write = function(self, old, new, raw)
        if new == 0 then self:irq(false) end
        return new
      end },
    { name = "START", offset = 0x08,
      on_write = function(self, old, new, raw)
        -- after(ticks, fn[, period]) -> timer id; fn(self, now) runs when simulated time reaches it.
        self:after(self:get("CTRL"), function(s, now) s:set_bits("STATUS", 1); s:irq(true) end)
        return old
      end },
  },
  on_reset = function(self) end,        -- runs at the end of every reset; timers and the IRQ line are already cleared
}
```

`self` methods (hardware-side, bypass masks/locks/hooks): `get(reg)`, `set(reg, v)`, `set_bits(reg, m)`,
`clear_bits(reg, m)`, `irq(level)`, `pulse()`, `after(ticks, fn[, period])`, `cancel(id)`, `now()`; `reg` is a
name or a byte offset. Hooks: `on_read(self, value)`, `on_write(self, old, new, raw)`, `on_reset(self)`.

```cpp
structo::sim::lua::lua_block<8, 4> blk;         // up to 8 registers, 4 live script timers
if (!blk.try_load(source_text, "=uart.lua"))    // chunk name appears in error messages
  report(blk.last_error());                     // syntax error, malformed table, capacity_exceeded, ...
structo::sim::bus<4> fabric;
auto dev = blk.make_device(0x1000, "uart");     // blk must outlive the mapping (it is non-movable)
(void)fabric.try_map(0x4000'0000, dev.size(), dev);
blk.advance(100);                               // drives script timers
bool line = blk.irq().level();                  // interrupt output; also blk.timers(), blk.bank()
```

**Sharing the VM.** One Lua VM per script is wasteful, so create a single `lua_engine` and hand it to every
block; the default `lua_block()` constructor makes a private engine for the one-block case. Blocks sharing an engine
share the loaded libraries but each script runs in its own global environment (reads fall through to the shared
base globals, writes stay local), and a block releases all its VM references when destroyed. The engine must
outlive its blocks and, like the blocks, is not thread-safe.

```cpp
structo::sim::lua::lua_engine engine;                // one VM for the whole simulation
structo::sim::lua::lua_block<8, 4> uart(engine);     // engine must outlive every block using it
structo::sim::lua::lua_block<16, 4> dma(engine);
(void)uart.try_load(uart_src, "=uart.lua");          // each script has a private global environment
(void)dma.try_load(dma_src, "=dma.lua");
```

**Foreign VMs (sol2 etc.).** If the host already owns a Lua state, adopt it instead: `lua_engine` never closes
an adopted state and opens no libraries (the host controls what scripts can see). The state must outlive the
engine and its blocks.

```cpp
sol::state lua;                                       // host-owned VM
lua.open_libraries(sol::lib::base, sol::lib::math);   // the host chooses the exposed libraries
structo::sim::lua::lua_engine engine(lua.lua_state()); // adopt; not closed by the engine
structo::sim::lua::lua_block<8, 4> uart(engine);
```

A failing hook never propagates: the error is counted (`error_count()`), kept in `last_error()` and the access
continues with the unmodified value.

### VS Code integration

| File | Purpose |
|---|---|
| `tools/sim/lua/sim.d.lua` | lua-language-server type stubs (`sim.BlockDef`, `sim.RegDef`, `sim.Self`): completion, hover, diagnostics. **Keep in sync with `lua_block.hpp`.** |
| `.luarc.json` | Lua 5.4, loads the stubs, flags `io`/`os`/`debug`/`package` as unavailable (scripts cannot use them) |
| `tools/sim/vscode/sim.code-snippets` | prefixes `simblock`, `simreg`, `simread`, `simwrite`, `simafter`, `simirq` |
| `tools/sim/vscode/tasks.json` | build the runner, run the current script with its `.cmds`, run the sim tests |
| `tools/sim/vscode/launch.json` | debug the runner under gdb (current file + `.cmds`, or interactive), debug the Lua tests |
| `tools/sim/vscode/{extensions,settings}.json` | recommends `sumneko.lua`, `ms-vscode.cpptools`, `ms-vscode.cmake-tools` |

`.vscode/` is git-ignored, so the tracked copies live in `tools/sim/vscode/`; install them with
`mkdir -p .vscode && cp tools/sim/vscode/* .vscode/`.

The runner (`tools/sim_lua_run.cpp`, target `jplcz_structo_sim_lua_run`) maps the script at `0x4000'0000` and reads
commands from stdin: `r <off> [size] [s|ns]`, `w <off> <val> [size] [s|ns]`, `t <ticks>`, `reset`, `dump`, `irq`,
`quit`. Try it:

```sh
ninja -C build jplcz_structo_sim_lua_run
build/jplcz_structo_sim_lua_run examples/sim/timer_block.lua < examples/sim/timer_block.cmds
```

## Tooling and checks

Everything under `include/structo/sim/*.hpp` passes the C++17/20/23 header checks, `reloco-tidy` (run
`tools/clang-tidy-reloco` from reloco, e.g. `--checks='-*,reloco-*'`), and the no-std-types check. Tests:
`tests/test_sim.cpp` (core, in `jplcz_structo_tests`) and `tests/test_sim_lua.cpp` (`jplcz_structo_sim_lua_tests`,
built only when Lua 5.4 is found).
