---@meta
-- Type stubs for structo::sim::lua::lua_block scripts (lua-language-server / sumneko.lua).
-- Keep in sync with include/structo/sim/lua/lua_block.hpp.

---Handed to every hook. Hardware-side methods: they bypass masks, locks and hooks.
---`reg` is a register name (string) or its byte offset (integer).
---@class sim.Self
local Self = {}

---Current register value.
---@param reg string|integer
---@return integer
function Self:get(reg) end

---Stores a value unconditionally.
---@param reg string|integer
---@param value integer
function Self:set(reg, value) end

---Sets the bits of `mask` (e.g. raise an interrupt status bit).
---@param reg string|integer
---@param mask integer
function Self:set_bits(reg, mask) end

---Clears the bits of `mask`.
---@param reg string|integer
---@param mask integer
function Self:clear_bits(reg, mask) end

---Drives the block's interrupt output line (the sink is notified on level changes only).
---@param level boolean
function Self:irq(level) end

---Rising then falling edge; ends low.
function Self:pulse() end

---Schedules `fn` after `ticks` simulated ticks; `period` > 0 re-arms it every `period` ticks.
---@param ticks integer
---@param fn fun(self: sim.Self, now: integer)
---@param period? integer
---@return integer timer_id valid until the timer fires (one-shot) or is cancelled
function Self:after(ticks, fn, period) end

---Cancels a pending timer.
---@param timer_id integer
---@return boolean cancelled
function Self:cancel(timer_id) end

---Current simulated time in ticks.
---@return integer
function Self:now() end

---@class sim.RegDef
---@field name? string Lets hooks say `self:get("NAME")`.
---@field offset integer Byte offset in the window; 4-aligned and below 0xffffff00.
---@field reset? integer Value after reset (default 0).
---@field ro? integer Bits software cannot change.
---@field w1c? integer Bits cleared by writing 1.
---@field w1s? integer Bits set by writing 1.
---@field lock? integer Bits frozen once the bank is locked until reset.
---Value the guest sees; return nothing to keep `value`.
---@field on_read? fun(self: sim.Self, value: integer): integer?
---Value to store; return nothing to store `new`. `raw` is the lane the guest wrote.
---@field on_write? fun(self: sim.Self, old: integer, new: integer, raw: integer): integer?

---@class sim.BlockDef
---@field strict? boolean Accesses to unmapped offsets fail with bad_access.
---@field regs sim.RegDef[]
---Runs at the end of every reset.
---@field on_reset? fun(self: sim.Self)
