---@type sim.BlockDef
return {
  regs = {
    { name = "CTRL", offset = 0x00 },
    { name = "STATUS", offset = 0x04, w1c = 0xffffffff,
      on_write = function(self, old, new, raw)
        if new == 0 then self:irq(false) end
        return new
      end },
    { name = "START", offset = 0x08,
      on_write = function(self, old, new, raw)
        self:after(self:get("CTRL"), function(s, now)
          s:set_bits("STATUS", 1)
          s:irq(true)
        end)
        return old
      end },
  },
}
